/*
 * rga_drawbox_poc.c — RGA 硬件画框 + MPP 硬件编码 概念验证（Petrel P3 前置实验）
 *
 * 验证目标（用户指定的两个关键问题）：
 *   T1: RGA color fill 能否在 NV12 上画出矩形（读回虚拟地址逐像素校验）
 *   T2: RGA 分配的 DMA 缓冲 fd 能否经 mpp_buffer_import 零拷贝送入 MPP 硬件编码器
 *
 * 流程: 分配 NV12(DRM GEM) -> CPU 写灰底 -> RGA 4 段 fill 组成空心红框
 *       -> 读回校验 + 导出 PPM
 *       -> mpp_buffer_import(EXT_DMA, rga_fd) 零拷贝 -> MPP H.264 编码
 *       -> 输出 Annex-B 裸流（由 shell 侧 ffmpeg 封装为 MP4 并抽帧验证）
 *
 * 关键实现细节（v2 修复）：
 *   1. 打包 NV12 的实际内存布局：Y 平面行距 = W（字节），UV 平面紧随其后
 *      偏移 W*H，UV 行距同样 = W。librga 的 bo.pitch 对打包格式给的是
 *      W*1.5（总宽），不能当 Y 行距用；bo.size = W*H*1.5。
 *   2. 缓存一致性：RGA 缓冲的 mmap 可能是可缓存页。CPU 写底/读回校验前后
 *      各做一次 __clear_cache（clean+invalidate）。若映射为 WC/非缓存则无副作用。
 *   3. MPP 1.0.x 配置键名：prep:width / prep:height / prep:hor_stride /
 *      prep:ver_stride / prep:format / rc:mode / rc:fps_in_num|denom /
 *      rc:fps_out_num|denom / rc:gop / rc:qp_*（本版本无 enc.* 前缀键）。
 *
 * 在设备本地编译（Ubuntu 18.04 包，头文件位于 /usr/include/rga 与 /usr/include/rockchip）:
 *   gcc -O2 -o rga_drawbox_poc rga_drawbox_poc.c \
 *     -I/usr/include/rga -I/usr/include/rockchip -lrga -lrockchip_mpp
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>

#include "RgaApi.h"
#include "rk_mpi.h"
#include "rk_mpi_cmd.h"
#include "rk_venc_cmd.h"
#include "rk_venc_rc.h"
#include "rk_venc_cfg.h"

#define W 1024
#define H 768
#define BOX_X 200
#define BOX_Y 150
#define BOX_W 400
#define BOX_H 300
#define BOX_T 6

#define CHECK_RGA(call, what) do { \
    int _r = (call); \
    if (_r != 0) { fprintf(stderr, "RGA FAIL: %s (ret=%d)\n", what, _r); exit(1); } \
    printf("  [ok] " what "\n"); \
} while (0)

#define CHECK_MPP(call, what) do { \
    MPP_RET _r = (call); \
    if (_r != MPP_OK) { fprintf(stderr, "MPP FAIL: %s (ret=0x%x)\n", what, (unsigned)_r); exit(1); } \
    printf("  [ok] " what "\n"); \
} while (0)

/* 单键设置：失败只告警不退出（个别可选键在不同 MPP 分叉上可能缺失），
 * 关键性由最终的 MPP_ENC_SET_CFG 把关。 */
#define SET_S32(cfg, key, val) do { \
    MPP_RET _r = mpp_enc_cfg_set_s32((cfg), (key), (val)); \
    if (_r != MPP_OK) fprintf(stderr, "  [warn] cfg %s=%d 失败(0x%x)，继续\n", (key), (val), (unsigned)_r); \
} while (0)

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* 按真实布局导出 PPM：Y 行距 W，UV 偏移 W*H */
static void dump_ppm(const char *path, const uint8_t *y, const uint8_t *uv, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return; }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) {
            int yv = y[j * w + i] * 255 / 219;
            int v  = uv[(j >> 1) * w + (i & ~1)] - 128;
            int u  = uv[(j >> 1) * w + (i & ~1) + 1] - 128;
            int r = yv + (int)(1.402 * v);
            int g = yv - (int)(0.344136 * u + 0.714136 * v);
            int b = yv + (int)(1.772 * u);
            if (r < 0) r = 0; if (r > 255) r = 255;
            if (g < 0) g = 0; if (g > 255) g = 255;
            if (b < 0) b = 0; if (b > 255) b = 255;
            fputc(r, f); fputc(g, f); fputc(b, f);
        }
    }
    fclose(f);
    printf("  [ok] 导出首帧 PPM %s\n", path);
}

int main(int argc, char **argv) {
    int nframes = argc > 1 ? atoi(argv[1]) : 300;
    const char *out_264 = argc > 2 ? argv[2] : "/tmp/_rga_box.264";
    const char *out_ppm = argc > 3 ? argv[3] : "/tmp/_rga_box.ppm";
    setvbuf(stdout, NULL, _IONBF, 0);  /* 异常退出也不丢日志 */

    printf("=== T1: RGA color fill 画框（NV12, %dx%d）===\n", W, H);
    CHECK_RGA(c_RkRgaInit(), "c_RkRgaInit");

    bo_t bo = {0};
    /* librga 2.x: 第 4 个参数是每像素总位数；NV12 = 8(Y)+8/2(UV) = 12 bit/px */
    CHECK_RGA(c_RkRgaGetAllocBuffer(&bo, W, H, 12), "c_RkRgaGetAllocBuffer(NV12, bpp=12)");
    CHECK_RGA(c_RkRgaGetMmap(&bo), "c_RkRgaGetMmap");
    int fd;
    CHECK_RGA(c_RkRgaGetBufferFd(&bo, &fd), "c_RkRgaGetBufferFd");
    size_t ysize = (size_t)W * H;
    printf("  [info] buffer: size=%zu (expect %zu) bo.pitch=%zu(打包总宽,非Y行距) fd=%d\n",
           bo.size, ysize * 3 / 2, bo.pitch, fd);
    if (bo.size < ysize * 3 / 2) {
        fprintf(stderr, "RGA FAIL: 缓冲大小异常（size=%zu < %zu）\n", bo.size, ysize * 3 / 2);
        return 1;
    }

    uint8_t *y  = (uint8_t *)bo.ptr;
    uint8_t *uv = y + ysize;   /* 真实布局：UV 紧随 Y 平面（偏移 W*H） */

    /* 底色: 灰 (Y=128, V=U=128) */
    for (int i = 0; i < W * H; i++) y[i] = 128;
    for (int i = 0; i < W * H / 2; i++) uv[i] = 128;
    __clear_cache(bo.ptr, (char *)bo.ptr + bo.size);  /* CPU 写底 -> 刷到物理内存供 RGA/VPU 读 */

    /* 红色框: NV12 UV 平面存 (V,U)；0xAARRGGBB 红色交 RGA 硬件做 RGB->YUV 转换 */
    int x0 = BOX_X, y0 = BOX_Y, x1 = BOX_X + BOX_W - 1, y1 = BOX_Y + BOX_H - 1;

    rga_info_t base = {0};
    base.fd = fd;
    base.virAddr = bo.ptr;
    base.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&base.rect, 0, 0, W, H, W, H, RK_FORMAT_YCbCr_420_SP);
    base.bufferSize = (int)bo.size;
    base.blend = 0;

    /* 4 段 fill 组成空心框 */
    rga_rect_t segs[4];
    rga_set_rect(&segs[0], x0,            y0,        BOX_W, BOX_T, W, H, RK_FORMAT_YCbCr_420_SP);               /* 上 */
    rga_set_rect(&segs[1], x0,            y1 - BOX_T + 1, BOX_W, BOX_T, W, H, RK_FORMAT_YCbCr_420_SP);          /* 下 */
    rga_set_rect(&segs[2], x0,            y0 + BOX_T, BOX_T, BOX_H - 2 * BOX_T, W, H, RK_FORMAT_YCbCr_420_SP);  /* 左 */
    rga_set_rect(&segs[3], x1 - BOX_T + 1, y0 + BOX_T, BOX_T, BOX_H - 2 * BOX_T, W, H, RK_FORMAT_YCbCr_420_SP); /* 右 */

    double t_fill0 = now_ms();
    for (int s = 0; s < 4; s++) {
        rga_info_t fill = base;
        fill.rect = segs[s];
        fill.color = 0xFFFF0000;   /* 0xAARRGGBB 红色 */
        int r = c_RkRgaColorFill(&fill);
        if (r != 0) { fprintf(stderr, "RGA FAIL: colorFill seg%d (ret=%d)\n", s, r); return 1; }
    }
    double fill_ms = now_ms() - t_fill0;
    printf("  [ok] 4 段 c_RkRgaColorFill 完成（合计 %.2f ms，平均每段 %.2f ms）\n", fill_ms, fill_ms / 4);

    __clear_cache(bo.ptr, (char *)bo.ptr + bo.size);  /* 失效 CPU 缓存，读 RGA 硬件写入的物理内存 */

    /* ---- 读回校验（按真实布局：Y 行距 W，UV 偏移 W*H） ---- */
    int ok = 1, bad_top = 0, bad_left = 0;
    uint8_t sV = 0, sU = 0, sY = 0;
    for (int i = 0; i < BOX_W; i += 37) {
        uint8_t got = y[(y0 + BOX_T / 2) * W + x0 + i];
        /* 红色硬件转换后 Y≈76-96, 不要求精确值；只要求与灰底 128 明显不同 */
        if (got == 128) { if (bad_top < 3) printf("  [FAIL] 上边像素(%d,%d): Y=0x%02X 仍为灰底\n", x0 + i, y0 + BOX_T / 2, got); bad_top++; ok = 0; }
        else if (!sY) { sY = got; sV = uv[(y0 + BOX_T / 2) * W + x0]; sU = uv[(y0 + BOX_T / 2) * W + x0 + 1]; }
    }
    for (int j = 0; j < BOX_H; j += 31) {
        uint8_t got = y[(y0 + j) * W + x0 + BOX_T / 2];
        if (got == 128) { if (bad_left < 3) printf("  [FAIL] 左边像素(%d,%d): Y=0x%02X 仍为灰底\n", x0, y0 + j, got); bad_left++; ok = 0; }
    }
    /* 红框 UV 判据：Cr(V) 显著 > 128，Cb(U) 显著 < 128（红色 = 高 Cr 低 Cb） */
    if (sV && (sV < 200 || sU > 120)) {
        printf("  [FAIL] 框区 UV: V=0x%02X U=0x%02X（红色应为 V>200 且 U<120）\n", sV, sU);
        ok = 0;
    }
    int cy = y[(y0 + BOX_H / 2) * W + (x0 + BOX_W / 2)];
    if (cy != 128) { printf("  [FAIL] 框心像素 Y=0x%02X expect 0x80（空心框应保持底色）\n", cy); ok = 0; }
    if (y[5 * W + 5] != 128) { printf("  [FAIL] 框外像素被改动\n"); ok = 0; }
    if (ok) printf("  [ok] T1 校验通过：框边 Y=0x%02X V=0x%02X U=0x%02X（红色特征），框心保持灰底，框外未受影响\n", sY, sV, sU);
    else    printf("  [!!] T1 存在失败项（上边 bad=%d 左边 bad=%d），继续编码实验\n", bad_top, bad_left);

    dump_ppm(out_ppm, y, uv, W, H);
    c_RkRgaUnmap(&bo);   /* 释放 CPU 映射（含库内 cache 维护），保留 fd 供 MPP 零拷贝导入 */

    printf("\n=== T2: MPP 零拷贝导入（RGA buffer fd）+ 硬件 H.264 编码 ===\n");
    MppCtx ctx; MppApi *mpi;
    CHECK_MPP(mpp_create(&ctx, &mpi), "mpp_create");
    CHECK_MPP(mpp_init(ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC), "mpp_init(H264)");

    MppEncCfg cfg;
    CHECK_MPP(mpp_enc_cfg_init(&cfg), "mpp_enc_cfg_init");
    /* MPP 1.0.x 键名（本设备 librockchip_mpp.so.1, 2020 构建） */
    SET_S32(cfg, "prep:width", W);
    SET_S32(cfg, "prep:height", H);
    SET_S32(cfg, "prep:hor_stride", W);
    SET_S32(cfg, "prep:ver_stride", H);
    SET_S32(cfg, "prep:format", MPP_FMT_YUV420SP);
    SET_S32(cfg, "rc:mode", MPP_ENC_RC_MODE_FIXQP);
    SET_S32(cfg, "rc:fps_in_num", 30);
    SET_S32(cfg, "rc:fps_in_denom", 1);
    SET_S32(cfg, "rc:fps_out_num", 30);
    SET_S32(cfg, "rc:fps_out_denom", 1);
    SET_S32(cfg, "rc:gop", 1);   /* 每帧 IDR，便于抽帧验证 */
    SET_S32(cfg, "rc:qp_init", 26);
    SET_S32(cfg, "rc:qp_max", 26);
    SET_S32(cfg, "rc:qp_min", 26);
    SET_S32(cfg, "rc:qp_max_i", 26);
    SET_S32(cfg, "rc:qp_min_i", 26);
    SET_S32(cfg, "rc:qp_ip", 0);
    SET_S32(cfg, "rc:fqp_min_i", 26);
    SET_S32(cfg, "rc:fqp_max_i", 26);
    SET_S32(cfg, "rc:fqp_min_p", 26);
    SET_S32(cfg, "rc:fqp_max_p", 26);
    CHECK_MPP(mpi->control(ctx, MPP_ENC_SET_CFG, cfg), "MPP_ENC_SET_CFG");
    mpp_enc_cfg_deinit(cfg);

    /* 零拷贝导入 RGA 的 DRM buffer（关键验证点）：只给 fd，不给 ptr */
    MppBuffer buf = NULL;
    MppBufferInfo info;
    memset(&info, 0, sizeof(info));
    info.type = MPP_BUFFER_TYPE_EXT_DMA;
    info.fd = fd;
    info.size = bo.size;
    CHECK_MPP(mpp_buffer_import(&buf, &info), "mpp_buffer_import(EXT_DMA, rga_fd)");
    printf("  [info] 导入后 buffer ptr=%p fd=%d size=%zu（与 RGA 分配同一物理缓冲，无整帧拷贝）\n",
           (void *)mpp_buffer_get_ptr(buf), mpp_buffer_get_fd(buf), mpp_buffer_get_size(buf));

    MppFrame frame = NULL;
    CHECK_MPP(mpp_frame_init(&frame), "mpp_frame_init");
    mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
    mpp_frame_set_width(frame, W);
    mpp_frame_set_height(frame, H);
    mpp_frame_set_hor_stride(frame, W);
    mpp_frame_set_ver_stride(frame, H);
    mpp_frame_set_pts(frame, 0);
    mpp_frame_set_buffer(frame, buf);

    uint8_t *pkt_mem = malloc(8 * 1024 * 1024);
    MppPacket pkt = NULL;
    CHECK_MPP(mpp_packet_init(&pkt, pkt_mem, 8 * 1024 * 1024), "mpp_packet_init");

    FILE *f264 = fopen(out_264, "wb");
    if (!f264) { perror(out_264); return 1; }

    double t0 = now_ms();
    int n = 0, hdr_done = 0, fail = 0, out_frames = 0;
    for (n = 0; n < nframes; n++) {
        mpp_frame_set_pts(frame, n);
        MPP_RET r = mpi->encode(ctx, frame, &pkt);
        if (r != MPP_OK) {
            printf("  [fail] frame %d: encode ret=0x%x\n", n, (unsigned)r);
            fail = 1;
            break;
        }
        int info_change = mpp_frame_get_info_change(frame);
        if (info_change && !hdr_done) {
            MppPacket h = NULL;
            CHECK_MPP(mpi->control(ctx, MPP_ENC_GET_HDR_SYNC, &h), "GET_HDR_SYNC");
            size_t hlen = mpp_packet_get_length(h);
            fwrite(mpp_packet_get_data(h), 1, hlen, f264);
            printf("  [ok] 首帧 info_change，写入 SPS/PPS hdr (%zu B)\n", hlen);
            mpp_packet_deinit(&h);
            hdr_done = 1;
        }
        size_t plen = mpp_packet_get_length(pkt);
        if (plen > 0) {
            fwrite(mpp_packet_get_data(pkt), 1, plen, f264);
            out_frames++;
        }
    }
    double enc_ms = now_ms() - t0;
    fclose(f264);

    if (!fail && hdr_done) {
        printf("  [ok] 编码完成：输入 nframes=%d, 输出码流帧=%d, 耗时 %.1f ms (≈%.1f fps)，输出 %s\n",
               nframes, out_frames, enc_ms, nframes * 1000.0 / enc_ms, out_264);
        printf("  [info] 输入路径：RGA DRM buffer(fd) -> MPP 编码器，无 CPU 整帧拷贝\n");
    }

    mpp_packet_deinit(&pkt);
    free(pkt_mem);
    mpp_frame_deinit(&frame);
    mpp_buffer_put(buf);
    mpp_destroy(ctx);
    c_RkRgaFree(&bo);
    c_RkRgaDeInit();

    printf("\n=== 实验结束（%s）===\n", fail ? "编码阶段失败" : "完成");
    return (ok && !fail) ? 0 : 2;
}
