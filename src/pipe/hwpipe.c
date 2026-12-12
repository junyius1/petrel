/*
 * hwpipe.c — 全硬件视频管线（P3）。详见 hwpipe.h 头注与
 * HARDWARE_COMPATIBILITY.md §14（实证数据与坑位）。
 *
 * 单线程契约：所有函数由 petrel-pipe 主循环串行调用，无锁。
 * MPP/RGA 上下文长驻（不在热路径 create/destroy，规避 R6 退出 abort）。
 *
 * 流水线（1 深，天然背压）：
 *   feed(mjpg) 每次：
 *     a) 若上一帧已解码待输出（held_valid）→ RGA NV16->NV12 + 画框
 *        + 编码出包（本帧 mjpg 尚未消费，先产出上一帧）；
 *     b) 阻塞解码本次 mjpg → dec_out_buf 轮转槽（held）。
 *   稳态吞吐 = min(采集, 解码+转换+编码)；编码侧若慢则 decode 阻塞，
 *   由 V4L2 侧自然丢帧（DQBUF 前先看 hwpipe 忙不忙——见 main.c 集成）。
 */
#include "hwpipe.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <rockchip/rk_type.h>
#include <rockchip/mpp_err.h>
#include <rockchip/rk_mpi.h>
#include <rockchip/rk_mpi_cmd.h>
#include <rockchip/mpp_task.h>
#include <rockchip/mpp_meta.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_buffer.h>
#include <rockchip/rk_venc_cmd.h>
#include <rockchip/rk_venc_rc.h>
#include <rockchip/rk_venc_cfg.h>
#include <rga/RgaApi.h>

#define DECFMT MPP_FMT_YUV422SP   /* MPP MJPEG 硬解输出 = NV16 */

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static MPP_RET set32(MppEncCfg c, const char *k, RK_S32 v) {
    MPP_RET r = mpp_enc_cfg_set_s32(c, k, v);
    if (r != MPP_OK)
        fprintf(stderr, "[hwpipe] cfg %s=%d fail 0x%x\n", k, v, (unsigned)r);
    return r;
}

struct hwpipe {
    int w, h;
    uint32_t color;

    /* ---- MPP MJPEG 解码器 ----
     * MPP 1.4.0 的 buffer 池 mpp_buffer_get 每帧新分配、归还后不复用
     * （实测 VmSize ~1MB/帧 线性增长，长跑 OOM）。改用**固定 buffer**：
     * 输入 1 个常驻；输出 NV16 帧延迟一帧消费（held），故 2 个轮转。 */
    MppCtx dec_ctx;
    MppApi *mpi_dec;
    MppBufferGroup dec_grp;
    MppFrame dec_frame_desc;     /* 输出帧描述（复用，每帧换 buffer） */
    MppBuffer dec_in_buf;        /* 常驻输入（MJPG，每帧覆写） */
    MppBuffer dec_out_buf[2];    /* 输出 NV16 轮转（held = 已解码待输出） */
    int dec_out_idx;             /* 下一次解码使用的 out 槽 */
    int held_out_idx;            /* 当前 held（待 feed a 步消费）的 out 槽 */
    int held_valid;              /* 上一帧已解码、待 feed a 步消费 */
    double held_dec_ms;          /* 该帧解码耗时（跨 feed 结算） */
    uint8_t *slot;               /* 最新 MJPG 槽（DQBUF 后 DMA 即回收，必须拷贝） */
    size_t slot_sz;

    /* ---- RGA ---- */
    bo_t nv12_bo;                /* w x h NV12：画框目标 + 编码源（E1 import） */
    int nv12_fd;
    bo_t down_bo;                /* 640x480 NV12：request_frame 降采样目标 */
    int down_fd;
    /* 画框用固定 RGBA 条（横 2048x8 / 竖 8x2048，覆盖 1024x768 全尺寸）。
     * 本板 c_RkRgaFree 每次泄漏 1 个 fd（rga_fdleak 实测 +1/次），per-strip
     * alloc/free 长跑必 EMFILE。固定池零 alloc/free，blit 时 src rect 裁尺寸。 */
    bo_t strip_h; int strip_h_fd;
    bo_t strip_v; int strip_v_fd;
    int  strip_ready;

    /* ---- 检测框 ---- */
    hwpipe_box_t boxes[HWPIPE_MAX_BOXES];
    int nboxes;
    uint64_t draw_ok, draw_fail;   /* P8.1：画框 blit 成功/失败计数（防静默） */

    /* ---- MPP H.264 编码器 ---- */
    MppCtx enc_ctx;
    MppApi *mpi_enc;
    MppBufferGroup enc_grp;
    MppBuffer enc_buf;           /* E1：import nv12_fd（整程复用） */
    MppFrame enc_frame;
    int enc_hdr_done;
    MppBuffer enc_pkt_buf[3];    /* 编码包输出 buffer 轮转（池不复用，固定 3 个） */
    int enc_pkt_idx;
    uint8_t enc_hdr[256];        /* SPS/PPS（enc_get_hdr 时缓存，recorder 用） */
    size_t enc_hdr_sz;

    /* ---- 回调/统计 ---- */
    hwpipe_packet_cb cb;
    void *user;
    uint64_t frames_dec, frames_enc;
    double sum_dec_ms, sum_rga_ms, sum_enc_ms;
    int green_ok;
    int have_latest;             /* down_bo 持有最近一帧未画框的 640x480 NV12 */
    uint64_t feed_consec_fail;   /* P8：连续 feed 失败（成功产出清零） */
    uint64_t last_encode_ms;     /* P8：最近编码出包时刻（monotonic ms） */

    /* ---- P8.6 每帧左上角时间戳水印（RGA 硬件 blit，2026-12-09 用户要求） ----
     * 每帧写入时刻（CLOCK_REALTIME，微秒精度）渲染进固定 RGBA 缓冲，
     * RGA blit 到 NV12 左上角。固定缓冲零 alloc/free（同 strip 池，规避
     * 本板 c_RkRgaFree 泄漏 fd）。5x7 点阵字体 x2 放大，白字。 */
    bo_t ts_bo; int ts_fd;
    uint32_t *ts_buf;
    int ts_ready;
    uint64_t ts_draw_ok, ts_draw_fail;

    /* P9.6a：主线程 feed 段 / UDS 服务线程共享互斥锁。
     * lock_inited = 1 仅当 pthread_mutex_init 成功（init 失败路径 goto fail
     * 时 uninit 不得 destroy 未初始化锁——虽然 calloc 全零在 glibc 上恰好
     * 等同初始态，仍按 POSIX 字面语义加守卫，避免 UB 争议）。 */
    pthread_mutex_t lock;
    int lock_inited;
};

/* ---------- 解码 ---------- */

/* 阻塞解码 slot 中最新 MJPG（固定 buffer 轮转，见 struct 注释）。
 * 输出写入 dec_out_buf[dec_out_idx]，成功后翻转到另一槽并标记 held_valid，
 * 由下一次 feed 的 a 步消费（RGA csc 同步读完后才可覆写）。 */
static int dec_run(hwpipe_t *p) {
    MppPacket packet = NULL;
    MppTask in_task = NULL, out_task = NULL;
    double t0 = now_ms();

    if (!p->slot_sz || !p->dec_in_buf) return -1;
    MppBuffer in_buf = p->dec_in_buf;
    MppBuffer out_buf = p->dec_out_buf[p->dec_out_idx];
    memcpy(mpp_buffer_get_ptr(in_buf), p->slot, p->slot_sz);

    if (mpp_packet_init_with_buffer(&packet, in_buf) != MPP_OK) return -1;
    mpp_packet_set_pos(packet, mpp_buffer_get_ptr(in_buf));
    mpp_packet_set_length(packet, p->slot_sz);
    mpp_packet_set_eos(packet);

    mpp_frame_set_buf_size(p->dec_frame_desc, (size_t)p->w * p->h * 2);
    mpp_frame_set_buffer(p->dec_frame_desc, out_buf);

    if (p->mpi_dec->poll(p->dec_ctx, MPP_PORT_INPUT, MPP_POLL_BLOCK) != MPP_OK) goto fail;
    if (p->mpi_dec->dequeue(p->dec_ctx, MPP_PORT_INPUT, &in_task) != MPP_OK) goto fail;
    mpp_task_meta_set_packet(in_task, KEY_INPUT_PACKET, packet);
    mpp_task_meta_set_frame(in_task, KEY_OUTPUT_FRAME, p->dec_frame_desc);
    if (p->mpi_dec->enqueue(p->dec_ctx, MPP_PORT_INPUT, in_task) != MPP_OK) goto fail;
    in_task = NULL;
    if (p->mpi_dec->poll(p->dec_ctx, MPP_PORT_OUTPUT, MPP_POLL_BLOCK) != MPP_OK) goto fail;
    if (p->mpi_dec->dequeue(p->dec_ctx, MPP_PORT_OUTPUT, &out_task) != MPP_OK) goto fail;
    MppFrame out = NULL;
    if (mpp_task_meta_get_frame(out_task, KEY_OUTPUT_FRAME, &out) != MPP_OK) goto fail;
    if (out && mpp_frame_get_errinfo(out)) {
        fprintf(stderr, "[hwpipe] dec errinfo=%u\n", mpp_frame_get_errinfo(out));
        p->mpi_dec->enqueue(p->dec_ctx, MPP_PORT_OUTPUT, out_task);
        out_task = NULL;
        goto fail;
    }
    p->mpi_dec->enqueue(p->dec_ctx, MPP_PORT_OUTPUT, out_task);
    out_task = NULL;

    mpp_packet_deinit(&packet);
    p->held_out_idx = p->dec_out_idx;   /* 本帧输出 = held */
    p->dec_out_idx = 1 - p->dec_out_idx;
    p->held_valid = 1;
    p->held_dec_ms = now_ms() - t0;
    p->frames_dec++;
    return 0;
fail:
    if (in_task) p->mpi_dec->enqueue(p->dec_ctx, MPP_PORT_INPUT, in_task);
    if (out_task) p->mpi_dec->enqueue(p->dec_ctx, MPP_PORT_OUTPUT, out_task);
    mpp_packet_deinit(&packet);
    return -1;
}

/* ---------- RGA ---------- */

/* 固定 RGBA 条池：横 2048x8 / 竖 8x2048。border 厚 T 固定，ew/eh 变化只
 * 体现在 src rect 裁切（纯色缩放无损）。避免 per-strip alloc/free（本板
 * c_RkRgaFree 泄漏 fd，rga_fdleak 实测）。 */
#define STRIP_H_W 2048
#define STRIP_H_H 8
#define STRIP_V_W 8
#define STRIP_V_H 2048

static int rga_strip_pool_init(hwpipe_t *p) {
    if (c_RkRgaGetAllocBuffer(&p->strip_h, STRIP_H_W, STRIP_H_H, 32) != 0) return -1;
    c_RkRgaGetMmap(&p->strip_h);
    c_RkRgaGetBufferFd(&p->strip_h, &p->strip_h_fd);
    if (c_RkRgaGetAllocBuffer(&p->strip_v, STRIP_V_W, STRIP_V_H, 32) != 0) return -1;
    c_RkRgaGetMmap(&p->strip_v);
    c_RkRgaGetBufferFd(&p->strip_v, &p->strip_v_fd);
    if (!p->strip_h.ptr || !p->strip_v.ptr || p->strip_h_fd < 0 || p->strip_v_fd < 0)
        return -1;
    uint32_t *ph = (uint32_t *)p->strip_h.ptr;
    for (int i = 0; i < STRIP_H_W * STRIP_H_H; i++) ph[i] = p->color;
    uint32_t *pv = (uint32_t *)p->strip_v.ptr;
    for (int i = 0; i < STRIP_V_W * STRIP_V_H; i++) pv[i] = p->color;
    __clear_cache(p->strip_h.ptr, (char *)p->strip_h.ptr + p->strip_h.size);
    __clear_cache(p->strip_v.ptr, (char *)p->strip_v.ptr + p->strip_v.size);
    p->strip_ready = 1;
    return 0;
}

/* ---------- P8.6 时间戳水印 ----------
 * 5x7 点阵字体（0-9 . :），每点 1 bit（**bit0=行首（最左列）**，与 (1u<<col) mask 配套）；P8.6r1 修正：首版按高位=行首编写、mask 采 bit4..0，每字只剩左半残影且 ':'/'-' 整体隐形（2026-12-09 用户反馈）。x2 放大后单字 10x14，
 * 字距 12px，白字 0xFFFFFFFF，背景透明（alpha=0 不覆盖画面）。
 * "2026-12-09 12:05:03.123456" = 26 字符 -> 26*12 = 312px 宽，两行（日期
 * 上、时间+微秒下）放 320x36 RGBA 缓冲（x2 放大后 12px 字高 x2 行 + 边距）。
 * 缓冲固定 320x40 RGBA（w 需 4 对齐=320，h 40）。 */
#define TS_FONT_W 5
#define TS_FONT_H 7
static const uint8_t ts_font[14][7] = {
    {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, /* 0 */
    {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, /* 1 */
    {0x0E,0x11,0x10,0x0C,0x04,0x01,0x1F}, /* 2 */
    {0x0E,0x11,0x10,0x1C,0x10,0x11,0x0E}, /* 3 */
    {0x08,0x0C,0x0A,0x11,0x1F,0x08,0x08}, /* 4 */
    {0x1F,0x01,0x1C,0x10,0x10,0x11,0x0E}, /* 5 */
    {0x0E,0x01,0x01,0x1C,0x11,0x11,0x0E}, /* 6 */
    {0x1F,0x10,0x08,0x04,0x02,0x02,0x02}, /* 7 */
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, /* 8 */
    {0x0E,0x11,0x11,0x1E,0x10,0x10,0x0E}, /* 9 */
    {0x00,0x00,0x00,0x00,0x0C,0x0C,0x00}, /* . */
    {0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}, /* : */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, /* 空格占位 */
    {0x00,0x00,0x00,0x1E,0x00,0x00,0x00}, /* - 横 */
};
#define TS_CHAR_COUNT 14
#define TS_SCALE 2
#define TS_CHAR_PITCH 12   /* 5*2 + 2 字距 */
#define TS_LINE_H 16       /* 7*2 + 2 行距 */
#define TS_BUF_W 320       /* 26 字符*12=312, 取 4 对齐 320 */
#define TS_BUF_H 40        /* 2 行*16 + 边距, 4 对齐 */

static void ts_render_char(uint32_t *dst, int dst_w, int x, int y, int ch, uint32_t color) {
    const uint8_t *g = NULL;
    int gi = ch - '0';
    if (ch >= '0' && ch <= '9') g = ts_font[gi];
    else if (ch == '.') g = ts_font[10];
    else if (ch == ':') g = ts_font[11];
    else if (ch == ' ') return;
    else if (ch == '-') g = ts_font[13];
    else return;
    for (int row = 0; row < TS_FONT_H; row++) {
        for (int col = 0; col < TS_FONT_W; col++) {
            if (g[row] & (1u << col)) {   /* bit0 = 行首（最左列） */
                for (int sy = 0; sy < TS_SCALE; sy++)
                    for (int sx = 0; sx < TS_SCALE; sx++) {
                        int px = x + col * TS_SCALE + sx;
                        int py = y + row * TS_SCALE + sy;
                        if (px >= 0 && px < dst_w && py >= 0)
                            dst[py * dst_w + px] = color;
                    }
            }
        }
    }
}

/* 渲染时间戳文本（写入时刻，微秒）。buf 清零后逐字符写。返回 0 成功。 */
static int ts_render(hwpipe_t *p, const char *txt) {
    if (!p->ts_buf) return -1;
    uint32_t *dst = p->ts_buf;
    for (int i = 0; i < TS_BUF_W * TS_BUF_H; i++) dst[i] = 0;  /* 透明 */
    const uint32_t white = 0xFFFFFFFFu;
    int li = 0, col = 0;   /* 行 / 当行字符数 */
    for (int i = 0; txt[i] && i < 64; i++) {
        if (txt[i] == '\n') { li++; col = 0; continue; }
        int x = 2 + col * TS_CHAR_PITCH;
        if (x + 12 > TS_BUF_W || li > 1) break;
        int y = 2 + li * TS_LINE_H;
        ts_render_char(dst, TS_BUF_W, x, y, txt[i], white);
        col++;
    }
    __clear_cache(p->ts_bo.ptr, (char *)p->ts_bo.ptr + p->ts_bo.size);
    return 0;
}

static int ts_draw(hwpipe_t *p) {
    if (!p->ts_ready) return -1;
    rga_info_t si = {0}, di = {0};
    si.fd = p->ts_fd; si.virAddr = p->ts_bo.ptr; si.mmuFlag = 1;
    si.format = RK_FORMAT_RGBA_8888;
    rga_set_rect(&si.rect, 0, 0, TS_BUF_W, TS_BUF_H, TS_BUF_W, TS_BUF_H, RK_FORMAT_RGBA_8888);
    di.fd = p->nv12_fd; di.virAddr = p->nv12_bo.ptr; di.mmuFlag = 1;
    di.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&di.rect, 0, 0, TS_BUF_W, TS_BUF_H, p->w, p->h, RK_FORMAT_YCbCr_420_SP);
    return c_RkRgaBlit(&si, &di, NULL) == 0 ? 0 : -1;
}

static int rga_draw_strip(hwpipe_t *p, int ox, int oy, int ew, int eh) {
    if (!p->strip_ready) return -1;
    /* 横向条 (ew>=eh) 用 strip_h；纵向条用 strip_v。src rect 裁出 ew*eh。 */
    int horiz = (ew >= eh);
    const bo_t *sbo = horiz ? &p->strip_h : &p->strip_v;
    int sfd = horiz ? p->strip_h_fd : p->strip_v_fd;
    int sw = horiz ? STRIP_H_W : STRIP_V_W;
    int sh = horiz ? STRIP_H_H : STRIP_V_H;
    /* P8.1: RGA 对齐要求——dst NV12 需 x/y/w/h 全偶数；src RGBA8888 需
     * w/h 为 4 的倍数（x=y=0 已对齐）。检测框尺寸任意（19/6/459/21…），
     * 原样喂入使 blit 100% 失败（长稳 25 万+ 次 rga blit fail，框从未真正
     * 画到录像上；P3 probe 验证用的是对齐尺寸固定框，故漏检）。
     * dst：位置/尺寸向下取偶（偏 <=1px 不可见；rga_draw_box 已预裁剪到
     * 画面内，p->w/h 为偶数，故不越界）。
     * src：尺寸向上补 4（纯色条，多画的 0-3px 与内容同色，无副作用；
     * 上限检查防超 strip 容量 2048x8 / 8x2048，正常框不可能触及）。 */
    int dx = ox & ~1, dy = oy & ~1;
    int dw = ew & ~1, dh = eh & ~1;
    if (dw < 2 || dh < 2) return -1;
    if (dx + dw > p->w || dy + dh > p->h) return -1;
    int sws = (ew + 3) & ~3, shs = (eh + 3) & ~3;
    if (sws > sw || shs > sh) return -1;
    rga_info_t si = {0}, di = {0};
    si.fd = sfd; si.virAddr = sbo->ptr; si.mmuFlag = 1;
    si.format = RK_FORMAT_RGBA_8888;
    rga_set_rect(&si.rect, 0, 0, sws, shs, sw, sh, RK_FORMAT_RGBA_8888);
    di.fd = p->nv12_fd; di.virAddr = p->nv12_bo.ptr; di.mmuFlag = 1;
    di.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&di.rect, dx, dy, dw, dh, p->w, p->h, RK_FORMAT_YCbCr_420_SP);
    return c_RkRgaBlit(&si, &di, NULL) == 0 ? 0 : -1;
}

static int rga_draw_box(hwpipe_t *p, int x, int y, int bw, int bh) {
    const int T = 6;                       /* 边框厚度（hwpipe_probe 同款） */
    int rc = 0;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x + bw > p->w) bw = p->w - x;
    if (y + bh > p->h) bh = p->h - y;
    /* 比边框还薄的退化框：跳过（中性，不计 draw_fail——那是 RGA 真失败） */
    if (bw < 2 * T || bh < 2 * T) return 0;
    rc |= rga_draw_strip(p, x, y, bw, T);
    rc |= rga_draw_strip(p, x, y + bh - T, bw, T);
    rc |= rga_draw_strip(p, x, y, T, bh);
    rc |= rga_draw_strip(p, x + bw - T, y, T, bh);
    return rc;
}

static int rga_csc_nv16_to_nv12(hwpipe_t *p, int src_fd) {
    rga_info_t src = {0}, dst = {0};
    src.fd = src_fd; src.mmuFlag = 1; src.format = RK_FORMAT_YCbCr_422_SP;
    rga_set_rect(&src.rect, 0, 0, p->w, p->h, p->w, p->h, RK_FORMAT_YCbCr_422_SP);
    dst.fd = p->nv12_fd; dst.virAddr = p->nv12_bo.ptr; dst.mmuFlag = 1;
    dst.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&dst.rect, 0, 0, p->w, p->h, p->w, p->h, RK_FORMAT_YCbCr_420_SP);
    return c_RkRgaBlit(&src, &dst, NULL) == 0 ? 0 : -1;
}

/* w x h NV12 -> 640x480 NV12（RGA 缩放 blit，request_frame 用） */
static int rga_downscale_nv12(hwpipe_t *p) {
    rga_info_t src = {0}, dst = {0};
    src.fd = p->nv12_fd; src.virAddr = p->nv12_bo.ptr; src.mmuFlag = 1;
    src.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&src.rect, 0, 0, p->w, p->h, p->w, p->h, RK_FORMAT_YCbCr_420_SP);
    dst.fd = p->down_fd; dst.virAddr = p->down_bo.ptr; dst.mmuFlag = 1;
    dst.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&dst.rect, 0, 0, 640, 480, 640, 480, RK_FORMAT_YCbCr_420_SP);
    return c_RkRgaBlit(&src, &dst, NULL) == 0 ? 0 : -1;
}

/* ---------- 编码 ---------- */

static int enc_get_hdr(hwpipe_t *p) {
    MppBuffer pb = NULL;
    if (mpp_buffer_get(p->enc_grp, &pb, (size_t)p->w * p->h / 2 + 65536) != MPP_OK)
        return -1;
    MppPacket hd = NULL;
    mpp_packet_init_with_buffer(&hd, pb);
    mpp_packet_set_length(hd, 0);
    MPP_RET ret = p->mpi_enc->control(p->enc_ctx, MPP_ENC_GET_HDR_SYNC, hd);
    if (ret == MPP_OK && hd) {
        void *ptr = mpp_packet_get_pos(hd);
        size_t l = mpp_packet_get_length(hd);
        if (ptr && l) {
            if (l <= sizeof p->enc_hdr) {        /* 缓存 SPS/PPS（录像 start 补写用） */
                memcpy(p->enc_hdr, ptr, l);
                p->enc_hdr_sz = l;
            }
            if (p->cb) p->cb(ptr, l, p->user);   /* 可能录像未开始而被丢弃 */
        }
    }
    mpp_packet_deinit(&hd);
    mpp_buffer_put(pb);
    return 0;
}

/* 一次 put_frame + 恰好一次 get_packet（§14 成熟模式；勿 while(!eos) 循环）。
 * P9.6a：编码包**直接 memcpy 到调用方 buffer**（pkt/pkt_n 出参），不再走
 * p->cb——原 cb 是 recorder_feed（write 到 ffmpeg pipe，EAGAIN 时 usleep
 * 重试）；UDS 线程化后 feed 的 RGA/csc/编码段全程持 hwpipe 锁（与 UDS
 * 拉帧互斥），锁内跑 recorder feed 会让 UDS 拉帧被 ffmpeg 拖住。改为
 * 锁内取包、锁外 feed（on_packet，持 recorder 自身锁）。 */
static int enc_one(hwpipe_t *p, uint8_t *pkt, size_t pkt_sz, int *pkt_n) {
    if (!p->enc_hdr_done) {
        if (enc_get_hdr(p) != 0) return -1;
        p->enc_hdr_done = 1;
    }
    mpp_frame_set_pts(p->enc_frame, p->frames_enc);
    mpp_frame_set_eos(p->enc_frame, 0);
    MPP_RET ret = p->mpi_enc->encode_put_frame(p->enc_ctx, p->enc_frame);
    if (ret) { fprintf(stderr, "[hwpipe] enc put_frame 0x%x\n", (unsigned)ret); return -1; }
    MppBuffer pb = p->enc_pkt_buf[p->enc_pkt_idx];
    p->enc_pkt_idx = (p->enc_pkt_idx + 1) % 3;
    MppPacket packet = NULL;
    mpp_packet_init_with_buffer(&packet, pb);
    mpp_packet_set_length(packet, 0);
    ret = p->mpi_enc->encode_get_packet(p->enc_ctx, &packet);   /* &packet！ */
    if (ret) {
        fprintf(stderr, "[hwpipe] enc get_packet 0x%x\n", (unsigned)ret);
        mpp_packet_deinit(&packet);
        return -1;
    }
    if (packet) {
        void *ptr = mpp_packet_get_pos(packet);
        size_t l = mpp_packet_get_length(packet);
        if (ptr && l) {
            if (pkt && pkt_n && l <= pkt_sz) {
                memcpy(pkt, ptr, l);
                *pkt_n = (int)l;
            } else {
                /* buffer 过小：记告警丢包（2MB 上限，正常远小于） */
                fprintf(stderr, "[hwpipe] pkt too large (%zu > %zu), dropped\n",
                        l, pkt ? pkt_sz : 0);
            }
        }
        mpp_packet_deinit(&packet);
    }
    /* pb 是固定轮转 buffer，不归池（MPP 1.4.0 池归还后不复用，见 struct 注释） */
    p->frames_enc++;
    p->last_encode_ms = (uint64_t)now_ms();   /* P8：编码健康锚点 */
    return 0;
}

/* ---------- 初始化 ---------- */

hwpipe_t *hwpipe_init(int w, int h, uint32_t box_color, int bitrate_kbps,
                      int fps, uint64_t *selfcheck_yuv) {
    hwpipe_t *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->w = w; p->h = h; p->color = box_color;
    /* MJPG 帧字节数无上限保证（依赖压缩比），w*h 只是常见下界。
     * slot_sz = max(2*w*h, 1MiB)：MJPG 拷贝槽 + 解码输入 buffer 尺寸。提前算好，
     * 解码器固定 buffer 分配要用。 */
    p->slot_sz = (size_t)w * h * 2;
    if (p->slot_sz < (size_t)1024 * 1024) p->slot_sz = (size_t)1024 * 1024;

    /* RGA 库初始化（probe 同款：先 c_RkRgaInit 再分配 buffer） */
    if (c_RkRgaInit() != 0) {
        fprintf(stderr, "[hwpipe] c_RkRgaInit FAIL\n");
        goto fail;
    }

    /* RGA 缓冲（顺序对齐 hwpipe_live_probe.c：RGA 分配+绿色自检先于一切
     * MPP。本机 MPP 1.4.0 上 MppFrame/allocator 初始化先于 RGA 自检会破坏
     * 堆、自检读回全 0 甚至 free(): invalid pointer（diag3 实测）。） */
    if (c_RkRgaGetAllocBuffer(&p->nv12_bo, w, h, 12) != 0 ||
        c_RkRgaGetAllocBuffer(&p->down_bo, 640, 480, 12) != 0)
        goto fail;
    c_RkRgaGetMmap(&p->nv12_bo);
    c_RkRgaGetBufferFd(&p->nv12_bo, &p->nv12_fd);
    c_RkRgaGetMmap(&p->down_bo);
    c_RkRgaGetBufferFd(&p->down_bo, &p->down_fd);
    if (p->nv12_fd < 0 || p->down_fd < 0 || !p->nv12_bo.ptr || !p->down_bo.ptr)
        goto fail;
    if (rga_strip_pool_init(p) != 0)
        goto fail;

    /* P8.6 时间戳水印缓冲（固定池，同 strip 防 fd 泄漏） */
    if (c_RkRgaGetAllocBuffer(&p->ts_bo, TS_BUF_W, TS_BUF_H, 32) != 0)
        goto fail;
    c_RkRgaGetMmap(&p->ts_bo);
    c_RkRgaGetBufferFd(&p->ts_bo, &p->ts_fd);
    if (!p->ts_bo.ptr || p->ts_fd < 0)
        goto fail;
    p->ts_buf = (uint32_t *)p->ts_bo.ptr;
    p->ts_ready = 1;

    /* 绿色自检（D5 风险兜底）——画 64x8 绿条 -> 读回像素断言
     * Y≈150/U≈44/V≈21（NV12 chroma 行宽 w/2、UV 交错）。
     * 注意：必须在 MPP 编码器 import nv12_fd 之前做（import 后读回全 0）。 */
    {
        const int sx = 10, sy = 10, sw = 64, sh = 8;
        if (rga_draw_strip(p, sx, sy, sw, sh) != 0) goto fail;
        __clear_cache(p->nv12_bo.ptr, (char *)p->nv12_bo.ptr + p->nv12_bo.size);
        uint8_t *y = (uint8_t *)p->nv12_bo.ptr;
        uint8_t *uv = y + w * h;
        int cx = (sx + sw / 2) / 2, cy = (sy + sh / 2) / 2;
        int k = (cy * (w / 2) + cx) * 2;
        uint8_t yv = y[(sy + sh / 2) * w + (sx + sw / 2)];
        uint8_t uu = uv[k], vv = uv[k + 1];
        p->green_ok = (abs((int)yv - 150) <= 12 && abs((int)uu - 44) <= 16 &&
                       abs((int)vv - 21) <= 16);
        if (selfcheck_yuv)
            *selfcheck_yuv = ((uint64_t)yv << 16) | ((uint64_t)uu << 8) | vv;
        if (!p->green_ok)
            fprintf(stderr, "[hwpipe] GREEN SELFCHK MISMATCH Y=%d U=%d V=%d\n",
                    yv, uu, vv);
    }

    /* 绿色自检后：初始化 MPP 解码器（顺序对齐 hwpipe_live_probe.c：
     * RGA 分配+自检先于一切 MPP；MPP 1.4.0 上 MppFrame/allocator 先于
     * 自检会破坏堆、自检读回全 0 / free(): invalid pointer——diag3 实测） */
    if (mpp_create(&p->dec_ctx, &p->mpi_dec) != MPP_OK) goto fail;
    if (mpp_init(p->dec_ctx, MPP_CTX_DEC, MPP_VIDEO_CodingMJPEG) != MPP_OK) goto fail;
    MppFrameFormat decfmt = DECFMT;
    if (p->mpi_dec->control(p->dec_ctx, MPP_DEC_SET_OUTPUT_FORMAT, &decfmt) != MPP_OK)
        goto fail;
    if (mpp_buffer_group_get_internal(&p->dec_grp, MPP_BUFFER_TYPE_DRM) != MPP_OK)
        goto fail;
    /* 解码器 frame desc */
    if (mpp_frame_init(&p->dec_frame_desc) != MPP_OK) goto fail;
    mpp_frame_set_width(p->dec_frame_desc, w);
    mpp_frame_set_height(p->dec_frame_desc, h);
    mpp_frame_set_hor_stride(p->dec_frame_desc, w);
    mpp_frame_set_ver_stride(p->dec_frame_desc, h);
    mpp_frame_set_fmt(p->dec_frame_desc, DECFMT);

    /* 固定 MPP buffer（池不复用，见 struct 注释）。NV16 = w*h*2 字节。 */
    if (mpp_buffer_get(p->dec_grp, &p->dec_in_buf, p->slot_sz) != MPP_OK)
        goto fail;
    for (int i = 0; i < 2; i++)
        if (mpp_buffer_get(p->dec_grp, &p->dec_out_buf[i], (size_t)w * h * 2) != MPP_OK)
            goto fail;

    /* 编码器 */
    if (mpp_create(&p->enc_ctx, &p->mpi_enc) != MPP_OK) goto fail;
    MppPollType timeout = MPP_POLL_BLOCK;
    p->mpi_enc->control(p->enc_ctx, MPP_SET_OUTPUT_TIMEOUT, &timeout);   /* init 前 */
    if (mpp_init(p->enc_ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC) != MPP_OK) goto fail;
    MppEncCfg cfg;
    mpp_enc_cfg_init(&cfg);
    set32(cfg, "codec:type", MPP_VIDEO_CodingAVC);
    set32(cfg, "prep:width", w); set32(cfg, "prep:height", h);
    set32(cfg, "prep:hor_stride", w); set32(cfg, "prep:ver_stride", h);
    set32(cfg, "prep:format", MPP_FMT_YUV420SP);
    set32(cfg, "rc:mode", MPP_ENC_RC_MODE_CBR);
    set32(cfg, "rc:fps_in_num", fps); set32(cfg, "rc:fps_in_denorm", 1);
    set32(cfg, "rc:fps_out_num", fps); set32(cfg, "rc:fps_out_denorm", 1);
    set32(cfg, "rc:bps_target", bitrate_kbps * 1000);
    set32(cfg, "rc:bps_max", bitrate_kbps * 1000 + 500000);
    set32(cfg, "rc:bps_min", bitrate_kbps * 1000 - 500000);
    set32(cfg, "rc:gop", fps);
    set32(cfg, "h264:profile", 100);
    set32(cfg, "h264:level", 40);
    set32(cfg, "h264:cabac_en", 1);
    set32(cfg, "h264:trans8x8", 1);
    if (p->mpi_enc->control(p->enc_ctx, MPP_ENC_SET_CFG, cfg) != MPP_OK) goto fail;
    if (mpp_buffer_group_get_internal(&p->enc_grp,
            MPP_BUFFER_TYPE_DRM | MPP_BUFFER_FLAGS_CACHABLE) != MPP_OK)
        goto fail;
    /* E1 零拷贝：RGA NV12 fd 直进编码器（整程复用同一 import） */
    MppBufferInfo info;
    memset(&info, 0, sizeof info);
    info.type = MPP_BUFFER_TYPE_EXT_DMA;
    info.fd = p->nv12_fd;
    info.size = p->nv12_bo.size;
    if (mpp_buffer_import(&p->enc_buf, &info) != MPP_OK || !p->enc_buf) goto fail;
    if (mpp_frame_init(&p->enc_frame) != MPP_OK) goto fail;
    mpp_frame_set_fmt(p->enc_frame, MPP_FMT_YUV420SP);
    mpp_frame_set_width(p->enc_frame, w);
    mpp_frame_set_height(p->enc_frame, h);
    mpp_frame_set_hor_stride(p->enc_frame, w);
    mpp_frame_set_ver_stride(p->enc_frame, h);
    mpp_frame_set_buffer(p->enc_frame, p->enc_buf);

    /* 编码器输出包固定 buffer（池不复用，轮转 3 个；每包 ≤ w*h/2 + 余量） */
    for (int i = 0; i < 3; i++)
        if (mpp_buffer_get(p->enc_grp, &p->enc_pkt_buf[i],
                           (size_t)w * h / 2 + 65536) != MPP_OK)
            goto fail;

    p->slot = malloc(p->slot_sz);
    if (!p->slot) goto fail;

    /* P9.6a：feed 产出段 / UDS 服务线程共享锁。必须在 return 前初始化
     * （曾误放 return 之后成死代码，mutex 未初始化 -> uninit destroy
     * 未初始化锁行为未定义）。lock_inited 仅在 init 成功后置位。 */
    if (pthread_mutex_init(&p->lock, NULL) == 0)
        p->lock_inited = 1;
    else
        goto fail;

    return p;

fail:
    fprintf(stderr, "[hwpipe] init failed\n");
    hwpipe_uninit(p);
    return NULL;
}

void hwpipe_uninit(hwpipe_t *p) {
    if (!p) return;
    if (p->dec_in_buf) mpp_buffer_put(p->dec_in_buf);
    for (int i = 0; i < 2; i++)
        if (p->dec_out_buf[i]) mpp_buffer_put(p->dec_out_buf[i]);
    if (p->dec_frame_desc) mpp_frame_deinit(&p->dec_frame_desc);
    if (p->dec_grp) mpp_buffer_group_put(p->dec_grp);
    if (p->dec_ctx) mpp_destroy(p->dec_ctx);
    if (p->enc_frame) mpp_frame_deinit(&p->enc_frame);
    if (p->enc_buf) mpp_buffer_put(p->enc_buf);
    for (int i = 0; i < 3; i++)
        if (p->enc_pkt_buf[i]) mpp_buffer_put(p->enc_pkt_buf[i]);
    if (p->enc_grp) mpp_buffer_group_put(p->enc_grp);
    if (p->enc_ctx) mpp_destroy(p->enc_ctx);
    if (p->nv12_bo.ptr) c_RkRgaUnmap(&p->nv12_bo);
    if (p->nv12_bo.fd >= 0) c_RkRgaFree(&p->nv12_bo);
    if (p->down_bo.ptr) c_RkRgaUnmap(&p->down_bo);
    if (p->down_bo.fd >= 0) c_RkRgaFree(&p->down_bo);
    if (p->strip_h.ptr) c_RkRgaUnmap(&p->strip_h);
    if (p->strip_h.fd >= 0) c_RkRgaFree(&p->strip_h);
    if (p->strip_v.ptr) c_RkRgaUnmap(&p->strip_v);
    if (p->strip_v.fd >= 0) c_RkRgaFree(&p->strip_v);
    if (p->ts_bo.ptr) c_RkRgaUnmap(&p->ts_bo);
    if (p->ts_fd >= 0) c_RkRgaFree(&p->ts_bo);
    c_RkRgaDeInit();
    if (p->lock_inited)
        pthread_mutex_destroy(&p->lock);
    free(p->slot);
    free(p);
}

/* ---------- 主入口 ---------- */

/* P9.6a：编码包传递槽（feed 锁内 enc_one 拷出，锁外喂 recorder）。
 * 静态复用避免每帧 2MB 栈分配；hwpipe_feed 仅主线程调用，无竞争。
 * 2MB >> 640x480 单 I 帧 H.264 包上限（实测 <30KB）。 */
static uint8_t g_enc_pkt[2 * 1024 * 1024];

/* P9.6a：锁外 recorder feed 入口。on_packet（main.c）持 recorder 自身
 * 锁；与 UDS 服务线程的 START/STOP_REC 并发安全（见 recorder.c 锁）。 */
static void on_packet(hwpipe_t *p, const uint8_t *data, size_t len) {
    if (p->cb) p->cb(data, len, p->user);
}

int hwpipe_feed(hwpipe_t *p, const uint8_t *mjpg, size_t mjpg_sz) {
    if (!p || !mjpg || mjpg_sz == 0) return -1;
    if (mjpg_sz > p->slot_sz) mjpg_sz = p->slot_sz;

    /* 1) 上一帧已解码 -> 降采样(未画框) + 转换 + 画框 + 编码（先产出，再消费本帧） */
    int produced = 0;
    size_t pkt_sz = 0;
    if (p->held_valid) {
        int src_fd = mpp_buffer_get_fd(p->dec_out_buf[p->held_out_idx]);
        /* P9.6a：产出段（RGA csc/降采样/时间戳/画框/编码取包）全程持锁——
         * nv12_bo、down_bo、boxes[] 均被 UDS 服务线程并发访问。
         * recorder feed 移到锁**外**（原 cb 在锁内，ffmpeg 慢的 usleep
         * 重试会阻塞 UDS 拉帧）。 */
        pthread_mutex_lock(&p->lock);
        if (rga_csc_nv16_to_nv12(p, src_fd) == 0) {
            /* request_frame 数据源：此刻 NV12 尚未画框。降采样缓存到 down_bo
             * （640x480 纯缩放 ~0.3ms，不占 RGA 关键路径）。 */
            if (rga_downscale_nv12(p) == 0)
                p->have_latest = 1;
            /* P8.6：每帧左上角时间戳（写入时刻，CLOCK_REALTIME 微秒）。
             * 此刻 = RGA csc 刚把本帧 NV16 转成 NV12、尚未画框；
             * 时间戳在降采样之后画 -> detector 的 clean 帧（down_bo）
             * 不含水印。格式: "YYYY-MM-DD\nHH:MM:SS.ffffff" 两行。 */
            if (p->ts_ready) {
                struct timespec tw;
                clock_gettime(CLOCK_REALTIME, &tw);
                struct tm tmv;
                localtime_r(&tw.tv_sec, &tmv);
                char ts_txt[64];
                snprintf(ts_txt, sizeof ts_txt,
                         "%04d-%02d-%02d\n%02d:%02d:%02d.%06lld",
                         tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                         tmv.tm_hour, tmv.tm_min, tmv.tm_sec,
                         (long long)tw.tv_nsec / 1000);
                if (ts_render(p, ts_txt) == 0 && ts_draw(p) == 0)
                    p->ts_draw_ok++;
                else
                    p->ts_draw_fail++;
            }
            double t1 = now_ms();
            uint64_t nowm = (uint64_t)t1;
            for (int i = 0; i < p->nboxes; i++) {
                if (p->boxes[i].expire_ms != 0 && nowm >= p->boxes[i].expire_ms)
                    continue;
                if (rga_draw_box(p, p->boxes[i].x, p->boxes[i].y,
                                 p->boxes[i].w, p->boxes[i].h) == 0)
                    p->draw_ok++;
                else
                    p->draw_fail++;
            }
            __clear_cache(p->nv12_bo.ptr, (char *)p->nv12_bo.ptr + p->nv12_bo.size);
            double t2 = now_ms();
            int pkt_n = 0;
            if (enc_one(p, g_enc_pkt, sizeof g_enc_pkt, &pkt_n) == 0) {
                produced = 1;
                pkt_sz = (size_t)pkt_n;
            }
            p->sum_rga_ms += t2 - t1;
            p->sum_enc_ms += now_ms() - t2;
            p->sum_dec_ms += p->held_dec_ms;
        }
        pthread_mutex_unlock(&p->lock);
        /* P9.6a：编码包在 hwpipe 锁**外**喂 recorder（on_packet 持
         * recorder 自身锁）。 */
        if (produced && pkt_sz > 0)
            on_packet(p, g_enc_pkt, pkt_sz);
        p->held_valid = 0;          /* 本帧已消费（RGA 同步读完，held 槽可覆写） */
    }

    /* 2) 解码本帧（阻塞） */
    memcpy(p->slot, mjpg, mjpg_sz);
    if (dec_run(p) != 0) {
        if (!produced) p->feed_consec_fail++;
        return produced ? 0 : -1;
    }
    if (produced)
        p->feed_consec_fail = 0;      /* 有产出 = 管线健康 */
    return produced ? 1 : 0;
}

void hwpipe_set_boxes(hwpipe_t *p, const hwpipe_box_t *boxes, int n, uint64_t ttl_ms) {
    if (!p) return;
    uint64_t nowm = (uint64_t)now_ms();
    if (n < 0) n = 0;
    if (n > HWPIPE_MAX_BOXES) n = HWPIPE_MAX_BOXES;
    for (int i = 0; i < n; i++) {
        p->boxes[i] = boxes[i];
        p->boxes[i].expire_ms = ttl_ms > 0 ? nowm + (uint64_t)ttl_ms : 0;
    }
    p->nboxes = n;
}

int hwpipe_n_boxes(const hwpipe_t *p) { return p ? p->nboxes : 0; }

/* 当前仍在 TTL 内、会被实际绘制的框数（stats 用；hwpipe_n_boxes 是设置数） */
int hwpipe_active_boxes(const hwpipe_t *p) {
    if (!p) return 0;
    uint64_t nowm = (uint64_t)now_ms();
    int n = 0;
    for (int i = 0; i < p->nboxes; i++)
        if (p->boxes[i].expire_ms == 0 || nowm < p->boxes[i].expire_ms)
            n++;
    return n;
}

void hwpipe_set_packet_cb(hwpipe_t *p, hwpipe_packet_cb cb, void *user) {
    if (!p) return;
    p->cb = cb;
    p->user = user;
}

/* request_frame 数据源：最近一帧**未画框**的 640x480 NV12（feed 里画框前
 * 已降采样缓存到 down_bo）。detector 要干净输入，不能拿烧过框的录像帧。 */
size_t hwpipe_enc_hdr(const hwpipe_t *p, uint8_t *dst, size_t dst_sz) {
    if (!p) return 0;
    if (p->enc_hdr_sz == 0) return 0;
    if (dst_sz < p->enc_hdr_sz) return 0;
    memcpy(dst, p->enc_hdr, p->enc_hdr_sz);
    return p->enc_hdr_sz;
}

void hwpipe_lock(hwpipe_t *p) {
    if (p && p->lock_inited) pthread_mutex_lock(&p->lock);
}
void hwpipe_unlock(hwpipe_t *p) {
    if (p && p->lock_inited) pthread_mutex_unlock(&p->lock);
}

int hwpipe_latest_nv12(const hwpipe_t *p, uint8_t *dst, size_t dst_sz) {
    if (!p || !dst) return -1;
    if (!p->have_latest) return -1;
    if (dst_sz < (size_t)640 * 480 * 3 / 2) return -1;
    __clear_cache(p->down_bo.ptr, (char *)p->down_bo.ptr + p->down_bo.size);
    memcpy(dst, p->down_bo.ptr, 640 * 480 * 3 / 2);
    return 0;
}

/* V1.1 RTSP（Probe-3/P9.6）：最近一帧**绘框后**的 640x480 NV12（nv12_bo
 * 编码前状态：检测框 + 时间戳水印已烧入）。与 request_frame 的 down_bo
 * 互补：RTSP 流要的是与录像同源的"带框"画面。
 * 竞态说明：pipe 单线程 poll 模型（feed 与 UDS 处理同线程、RGA/MPP 均
 * 同步调用），memcpy 时 nv12_bo 不会被并发写入。要求采集分辨率恰为
 * 640x480（V1.1 定案）；首帧编码前（frames_enc==0）拒绝。 */
int hwpipe_latest_overlay_nv12(const hwpipe_t *p, uint8_t *dst, size_t dst_sz) {
    if (!p || !dst) return -1;
    if (p->w != 640 || p->h != 480) return -1;
    if (p->frames_enc == 0) return -1;
    if (dst_sz < (size_t)640 * 480 * 3 / 2) return -1;
    __clear_cache(p->nv12_bo.ptr, (char *)p->nv12_bo.ptr + p->nv12_bo.size);
    memcpy(dst, p->nv12_bo.ptr, 640 * 480 * 3 / 2);
    return 0;
}

int hwpipe_width(const hwpipe_t *p) { return p ? p->w : 0; }
int hwpipe_height(const hwpipe_t *p) { return p ? p->h : 0; }

uint64_t hwpipe_frames_encoded(const hwpipe_t *p) { return p ? p->frames_enc : 0; }

uint64_t hwpipe_feed_consec_fail(const hwpipe_t *p) { return p ? p->feed_consec_fail : 0; }
uint64_t hwpipe_last_encode_ms(const hwpipe_t *p) { return p ? p->last_encode_ms : 0; }

uint64_t hwpipe_draw_ok(const hwpipe_t *p) { return p ? p->draw_ok : 0; }
uint64_t hwpipe_draw_fail(const hwpipe_t *p) { return p ? p->draw_fail : 0; }

uint64_t hwpipe_ts_draw_ok(const hwpipe_t *p) { return p ? p->ts_draw_ok : 0; }
uint64_t hwpipe_ts_draw_fail(const hwpipe_t *p) { return p ? p->ts_draw_fail : 0; }


void hwpipe_stage_ms(const hwpipe_t *p, double *dec, double *rga, double *enc) {
    if (!p) return;
    uint64_t n = p->frames_enc ? p->frames_enc : 1;
    if (dec) *dec = p->sum_dec_ms / n;
    if (rga) *rga = p->sum_rga_ms / n;
    if (enc) *enc = p->sum_enc_ms / n;
}
