/* ============================================================================
 * probe1.c — V1.1 RTSP 模块 Phase-1 验证探针（docs/RTSP_DESIGN.md §5 Phase 1）
 *
 * 目的：在真实设备上最小化验证"RGA 合成 640×960 NV12 → MPP H.264 硬编
 *（EXT_DMA fd import，E1 生产模式）"组合链路成立：
 *   1. RGA 分配 640×480 NV12 src×2 + 640×960 NV12 dst
 *   2. [关键顺序] RGA blit 自检先于一切 MPP（hwpipe.c 已验证铁律：MPP 1.4.0
 *      上 MppFrame/allocator init 先于 RGA 自检会破坏堆 → segfault/free 坏指针）
 *   3. src 填测试图案 → RGA 双 blit 1:1 合成进 dst 上下半区
 *   4. MPP H.264 编码器（High/100 CBR 2Mbps 15fps GOP30，与生产 hwpipe 同配）
 *      import dst 的 DRM prime fd（MPP_BUFFER_TYPE_EXT_DMA，整程一次）
 *   5. 编码 N 帧 → .h264 码流；每帧图案渐变（避免静态零码流）
 *   6. 输出统计：blit 耗时、编码耗时、fd 计数（泄漏检查）、码流大小
 *
 * 通过判据（任一不满足 = 停，回查）：
 *   - RGA 回读验证上下两半 Y 值正确
 *   - mpp_buffer_import(fd) 成功
 *   - 全部帧编码无 get_packet 错误，出码流非空
 *   - fd 数前后差 < 5（无 fd 泄漏）
 *   - blit 中位耗时 < 2ms，编码中位耗时 < 15ms（15fps 预算 66ms/帧内）
 *   - 码流可被 ffmpeg 解码
 *
 * 编译（设备端）：
 *   gcc -Wall -O2 probe1.c -o probe1 \
 *     -I/usr/include/rga -I/usr/include/rockchip \
 *     -L/usr/lib/aarch64-linux-gnu -lrockchip_mpp -lrga -lpthread -lm
 *
 * 用法： ./probe1 [out.h264] [frames]     默认 /tmp/probe1.h264 / 300
 * ==========================================================================*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>

#include <rga/RgaApi.h>
#include <rockchip/mpp_err.h>
#include <rockchip/rk_mpi.h>
#include <rockchip/rk_mpi_cmd.h>
#include <rockchip/mpp_task.h>
#include <rockchip/mpp_meta.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_buffer.h>

#define OUT_W 640
#define OUT_H 960
#define SRC_W 640
#define SRC_H 480
#define FPS   15
#define KBPS  2000
#define GOP   30

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static MPP_RET set32(MppEncCfg c, const char *k, RK_S32 v) {
    MPP_RET r = mpp_enc_cfg_set_s32(c, k, v);
    if (r != MPP_OK)
        fprintf(stderr, "[probe1] cfg %s=%d fail 0x%x\n", k, v, (unsigned)r);
    return r;
}

static int fd_count(void) {
    int n = 0;
    DIR *d = opendir("/proc/self/fd");
    if (!d) return -1;
    struct dirent *e;
    while ((e = readdir(d)))
        if (e->d_name[0] != '.') n++;
    closedir(d);
    return n;
}

/* NV12 填充：Y=y0，UV=128/128。
 * 平面布局：Y = w*h 字节；UV(NV12 交错) = w*h/2 字节 = w*h/4 个 2 字节对。
 * 总尺寸 = w*h*1.5，恰好等于 buffer size（640x480->460800）。
 * （旧版 UV 循环写成 w*h 字节 -> 越界 153600 -> segfault，已修。） */
static void fill_nv12(uint8_t *base, int w, int h, uint8_t y0) {
    uint8_t *y = base;
    uint8_t *uv = base + (size_t)w * h;
    size_t ysz = (size_t)w * h;
    size_t uv_pairs = (size_t)w * h / 4;   /* w*h/2 字节 = w*h/4 对 */
    memset(y, y0, ysz);
    for (size_t i = 0; i < uv_pairs; i++) { uv[2*i] = 128; uv[2*i+1] = 128; }
    __clear_cache((char*)y, (char*)(y + ysz + uv_pairs * 2));
}

/* 7 竖彩条（Y/U/V 七列互不相同，BT.601 限幅 Y 16-235 / CbCr 16-240）。
 * 2026-12-11：旧灰填充（UV 恒 128）只能验证亮度通路；彩条每列 Y/U/V
 * 全不同 -> 色度通路首次被验证（MPP/RGA 若 UV 平面 stride/偏移错，
 * 灰条测不出，彩条必花/偏色）。Cb/Cr 中性点是 128（不是 16），
 * 故各色实际色调见首帧截图留档，此处不标具体色名。
 * shift：左起条索引偏移（顶 0 / 底 3，上下半区同位置颜色不同，一眼可辨）。
 * yoff：时间 Y 脉冲（16..39），防 H.264 判静态；Y 封顶 240。 */
static const struct { uint8_t y, u, v; } bars7[7] = {
    {235,  16,  16},  /* 0 */
    {212, 111,  94},  /* 1 */
    {195,  73,  96},  /* 2 */
    {145,  54, 145},  /* 3 */
    {195,  16, 233},  /* 4 */
    { 82, 171,  16},  /* 5 */
    { 54, 240,  90},  /* 6 */
};
static void fill_nv12_bars(uint8_t *base, int w, int h, int shift, int yoff) {
    uint8_t *y = base;
    uint8_t *uv = base + (size_t)w * h;
    int barw = w / 7;
    for (int row = 0; row < h; row++) {
        uint8_t *yr = y + (size_t)row * w;
        for (int x = 0; x < w; x++) {
            int bi = x / barw; if (bi > 6) bi = 6;
            int idx = (bi + shift) % 7;
            int yy = bars7[idx].y + yoff;
            yr[x] = (uint8_t)(yy > 240 ? 240 : yy);
        }
    }
    for (int row = 0; row < h / 2; row++) {
        uint8_t *ur = uv + (size_t)row * w;      /* UV 行步长 = w 字节 */
        for (int x = 0; x < w / 2; x++) {
            int bi = (2 * x) / barw; if (bi > 6) bi = 6;
            int idx = (bi + shift) % 7;
            ur[2 * x]     = bars7[idx].u;
            ur[2 * x + 1] = bars7[idx].v;
        }
    }
    __clear_cache((char*)y, (char*)(y + (size_t)w * h * 3 / 2));
}

/* 编码上下文（与生产 hwpipe E1 模式对齐：EXT_DMA import + 固定 3 槽出包） */
struct enc {
    MppCtx ctx; MppApi *mpi;
    MppBufferGroup grp;
    MppBuffer in_buf;       /* import dst fd，整程复用 */
    MppFrame frame;
    MppBuffer pkt[3]; int pkt_idx;
    int hdr_done;
    uint64_t n;
};

static int enc_init(struct enc *e, int fd, size_t fd_size) {
    if (mpp_create(&e->ctx, &e->mpi) != MPP_OK) return -1;
    MppPollType tmo = MPP_POLL_BLOCK;
    e->mpi->control(e->ctx, MPP_SET_OUTPUT_TIMEOUT, &tmo);
    if (mpp_init(e->ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC) != MPP_OK) return -1;
    MppEncCfg cfg; mpp_enc_cfg_init(&cfg);
    set32(cfg, "codec:type", MPP_VIDEO_CodingAVC);
    set32(cfg, "prep:width", OUT_W); set32(cfg, "prep:height", OUT_H);
    set32(cfg, "prep:hor_stride", OUT_W); set32(cfg, "prep:ver_stride", OUT_H);
    set32(cfg, "prep:format", MPP_FMT_YUV420SP);
    set32(cfg, "rc:mode", MPP_ENC_RC_MODE_CBR);
    set32(cfg, "rc:fps_in_num", FPS); set32(cfg, "rc:fps_in_denorm", 1);
    set32(cfg, "rc:fps_out_num", FPS); set32(cfg, "rc:fps_out_denorm", 1);
    set32(cfg, "rc:bps_target", KBPS * 1000);
    set32(cfg, "rc:bps_max", KBPS * 1000 + 500000);
    set32(cfg, "rc:bps_min", KBPS * 1000 - 500000);
    set32(cfg, "rc:gop", GOP);
    set32(cfg, "h264:profile", 100);
    set32(cfg, "h264:level", 40);
    set32(cfg, "h264:cabac_en", 1);
    set32(cfg, "h264:trans8x8", 1);
    if (e->mpi->control(e->ctx, MPP_ENC_SET_CFG, cfg) != MPP_OK) return -1;

    if (mpp_buffer_group_get_internal(&e->grp,
            MPP_BUFFER_TYPE_DRM | MPP_BUFFER_FLAGS_CACHABLE) != MPP_OK)
        return -1;
    /* E1：RGA DRM prime fd 直进编码器（关键验证点） */
    MppBufferInfo info; memset(&info, 0, sizeof info);
    info.type = MPP_BUFFER_TYPE_EXT_DMA;
    info.fd = fd;
    info.size = fd_size;
    if (mpp_buffer_import(&e->in_buf, &info) != MPP_OK || !e->in_buf) {
        fprintf(stderr, "[probe1] mpp_buffer_import(fd=%d) FAIL\n", fd);
        return -1;
    }
    printf("[probe1] mpp_buffer_import EXT_DMA fd=%d size=%zu OK\n", fd, fd_size);
    if (mpp_frame_init(&e->frame) != MPP_OK) return -1;
    mpp_frame_set_fmt(e->frame, MPP_FMT_YUV420SP);
    mpp_frame_set_width(e->frame, OUT_W);
    mpp_frame_set_height(e->frame, OUT_H);
    mpp_frame_set_hor_stride(e->frame, OUT_W);
    mpp_frame_set_ver_stride(e->frame, OUT_H);
    mpp_frame_set_buffer(e->frame, e->in_buf);
    for (int i = 0; i < 3; i++)
        if (mpp_buffer_get(e->grp, &e->pkt[i],
                (size_t)OUT_W * OUT_H / 2 + 65536) != MPP_OK)
            return -1;
    return 0;
}

/* 一帧 put + 恰好一次 get（生产成熟模式，hwpipe enc_one 同款）。
 * 返回该帧产出的码流字节（<0=错误）。 */
static int64_t enc_one(struct enc *e, FILE *outf) {
    if (!e->hdr_done) {
        MppBuffer pb = NULL;
        if (mpp_buffer_get(e->grp, &pb, (size_t)OUT_W * OUT_H / 2 + 65536) != MPP_OK)
            return -1;
        MppPacket hd = NULL;
        mpp_packet_init_with_buffer(&hd, pb);
        mpp_packet_set_length(hd, 0);
        MPP_RET r = e->mpi->control(e->ctx, MPP_ENC_GET_HDR_SYNC, hd);
        if (r == MPP_OK && hd) {
            void *ptr = mpp_packet_get_pos(hd);
            size_t l = mpp_packet_get_length(hd);
            if (ptr && l) fwrite(ptr, 1, l, outf);
        }
        mpp_packet_deinit(&hd);
        mpp_buffer_put(pb);
        e->hdr_done = 1;
    }
    mpp_frame_set_pts(e->frame, e->n);
    mpp_frame_set_eos(e->frame, 0);
    MPP_RET ret = e->mpi->encode_put_frame(e->ctx, e->frame);
    if (ret) { fprintf(stderr, "[probe1] put_frame 0x%x\n", (unsigned)ret); return -1; }
    MppBuffer pb2 = e->pkt[e->pkt_idx];
    e->pkt_idx = (e->pkt_idx + 1) % 3;
    MppPacket packet = NULL;
    mpp_packet_init_with_buffer(&packet, pb2);
    mpp_packet_set_length(packet, 0);
    ret = e->mpi->encode_get_packet(e->ctx, &packet);
    if (ret) { fprintf(stderr, "[probe1] get_packet 0x%x\n", (unsigned)ret); return -1; }
    int64_t bytes = 0;
    if (packet) {
        void *ptr = mpp_packet_get_pos(packet);
        size_t l = mpp_packet_get_length(packet);
        if (ptr && l) { fwrite(ptr, 1, l, outf); bytes = (int64_t)l; }
        mpp_packet_deinit(&packet);
    }
    e->n++;
    return bytes;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);   /* 无缓冲，崩溃前也能看到打点 */
    const char *outpath = (argc > 1) ? argv[1] : "/tmp/probe1.h264";
    int total = (argc > 2) ? atoi(argv[2]) : 300;
    FILE *outf = fopen(outpath, "wb");
    if (!outf) { perror("fopen out"); return 2; }

    /* ---- 1. RGA 初始化（先于一切 MPP） ---- */
    printf("[p] rga init...\n");
    if (c_RkRgaInit() != 0) { fprintf(stderr, "[probe1] c_RkRgaInit fail\n"); return 2; }

    /* ---- 2. RGA 分配 3 个 buffer + mmap + fd ---- */
    bo_t srcA = {0}, srcB = {0}, dst = {0};
    int srcA_fd = -1, srcB_fd = -1, dst_fd = -1;
    if (c_RkRgaGetAllocBuffer(&srcA, SRC_W, SRC_H, 12) != 0 ||
        c_RkRgaGetAllocBuffer(&srcB, SRC_W, SRC_H, 12) != 0 ||
        c_RkRgaGetAllocBuffer(&dst, OUT_W, OUT_H, 12) != 0) {
        fprintf(stderr, "[probe1] rga alloc fail\n"); return 3;
    }
    int mmA = c_RkRgaGetMmap(&srcA), mmB = c_RkRgaGetMmap(&srcB), mmD = c_RkRgaGetMmap(&dst);
    c_RkRgaGetBufferFd(&srcA, &srcA_fd);
    c_RkRgaGetBufferFd(&srcB, &srcB_fd);
    c_RkRgaGetBufferFd(&dst, &dst_fd);
    printf("[p] rga bo: srcA fd=%d(%zu) srcB fd=%d(%zu) dst fd=%d(%zu) mmap=%d/%d/%d\n",
           srcA_fd, srcA.size, srcB_fd, srcB.size, dst_fd, dst.size, mmA, mmB, mmD);
    if (srcA_fd < 0 || srcB_fd < 0 || dst_fd < 0 ||
        !srcA.ptr || !srcB.ptr || !dst.ptr) {
        fprintf(stderr, "[probe1] getfd/mmap fail fd=%d/%d/%d ptr=%p/%p/%p\n",
                srcA_fd, srcB_fd, dst_fd, srcA.ptr, srcB.ptr, dst.ptr);
        return 3;
    }

    /* ---- 3. [关键顺序] RGA blit 自检先于一切 MPP（hwpipe 铁律）----
     * 真实 blit + 回读，证明 RGA 路径真实工作，且在 MPP import 前完成
     *（import 后读回全 0）。 */
    printf("[p] rga blit selfcheck (before MPP)...\n");
    fill_nv12((uint8_t*)srcA.ptr, SRC_W, SRC_H, 200);
    {
        rga_info_t si = {0}, di = {0};
        si.fd = srcA_fd; si.virAddr = srcA.ptr; si.mmuFlag = 1;
        si.format = RK_FORMAT_YCbCr_420_SP;
        rga_set_rect(&si.rect, 0, 0, SRC_W, SRC_H, SRC_W, SRC_H, RK_FORMAT_YCbCr_420_SP);
        di.fd = dst_fd; di.virAddr = dst.ptr; di.mmuFlag = 1;
        di.format = RK_FORMAT_YCbCr_420_SP;
        rga_set_rect(&di.rect, 0, 0, OUT_W, SRC_H, OUT_W, OUT_H, RK_FORMAT_YCbCr_420_SP);
        int rc = c_RkRgaBlit(&si, &di, NULL);
        __clear_cache((char*)dst.ptr, (char*)dst.ptr + dst.size);
        uint8_t *dy = (uint8_t*)dst.ptr;
        int yv = dy[240 * OUT_W + 320];
        printf("[probe1] selfcheck: blit rc=%d top_Y=%d (want ~200)\n", rc, yv);
        if (rc != 0 || abs(yv - 200) > 4) {
            fprintf(stderr, "[probe1] RGA SELFCHECK FAIL rc=%d Y=%d\n", rc, yv);
            return 5;
        }
        printf("[probe1] RGA selfcheck OK\n");
    }

    /* ---- 4. MPP 编码器 init（自检之后） ---- */
    printf("[p] mpp enc init...\n");
    struct enc enc; memset(&enc, 0, sizeof enc);
    if (enc_init(&enc, dst_fd, dst.size) != 0) {
        fprintf(stderr, "[probe1] enc init fail\n"); return 6;
    }

    /* ---- 5. 主循环 ---- */
    printf("[p] main loop start (total=%d)\n", total);
    int fd0 = fd_count();
    int fd_warm = -1;   /* f=16 时采样：热身完成后基线 */
    double blit_us[256], enc_us[256];
    uint64_t blit_sum = 0, enc_sum = 0;
    int blit_n = 0, enc_n = 0;
    int64_t total_bytes = 0; int err_frames = 0;

    for (int f = 0; f < total; f++) {
        /* fd 泄漏监视：每 16 帧采样，验证饱和（惰性初始化）而非线性增长 */
        if ((f & 15) == 0) {
            if (f == 16) fd_warm = fd_count();   /* 热身后基线 */
            printf("[p] f=%d fd_now=%d\n", f, fd_count());
        }
        /* 图案渐变（避免 H.264 判静态） */
        /* 彩条图案（2026-12-11：灰填充 -> SMPTE 7 彩条，色度通路首次被
         * 验证）；时间 Y 脉冲防静态。顶 shift=0 / 底 shift=3。 */
        int yoff = 16 + (f * 9) % 24;
        fill_nv12_bars((uint8_t*)srcA.ptr, SRC_W, SRC_H, 0, yoff);
        fill_nv12_bars((uint8_t*)srcB.ptr, SRC_W, SRC_H, 3, yoff);

        /* RGA 合成：srcA → 上半 (0,0)，srcB → 下半 (0,SRC_H) */
        rga_info_t si = {0}, di = {0};
        di.fd = dst_fd; di.virAddr = dst.ptr; di.mmuFlag = 1;
        di.format = RK_FORMAT_YCbCr_420_SP;

        double t0 = now_ms();
        si.fd = srcA_fd; si.virAddr = srcA.ptr; si.mmuFlag = 1;
        si.format = RK_FORMAT_YCbCr_420_SP;
        rga_set_rect(&si.rect, 0, 0, SRC_W, SRC_H, SRC_W, SRC_H, RK_FORMAT_YCbCr_420_SP);
        rga_set_rect(&di.rect, 0, 0, OUT_W, SRC_H, OUT_W, OUT_H, RK_FORMAT_YCbCr_420_SP);
        int rc = c_RkRgaBlit(&si, &di, NULL);
        si.fd = srcB_fd; si.virAddr = srcB.ptr;
        rga_set_rect(&di.rect, 0, SRC_H, OUT_W, SRC_H, OUT_W, OUT_H, RK_FORMAT_YCbCr_420_SP);
        rc |= c_RkRgaBlit(&si, &di, NULL);
        double b_us = (now_ms() - t0) * 1000.0;
        if (rc != 0) {
            fprintf(stderr, "[probe1] blit fail f=%d rc=%d\n", f, rc);
            err_frames++;
            if (err_frames > 10) return 4;
        }
        blit_sum += (uint64_t)b_us; blit_n++;
        if (blit_n < 256) blit_us[blit_n] = b_us;

        /* 首帧回读验证上下两半 */
        if (f == 0) {
            __clear_cache((char*)dst.ptr, (char*)dst.ptr + dst.size);
            uint8_t *dy = (uint8_t*)dst.ptr;
            /* 中心 x=320 -> 条 idx=3（顶 shift=0 -> bars7[3]；底 shift=3
             * -> bars7[(3+3)%7]=bars7[6]）。UV：中心 x=320 对应
             * UV 列 160 对 = 字节偏移 320；顶 UV 行 120（240/2），
             * 底 UV 行 360（480/2+240/2）。Y 与 UV 全验（色度通路）。 */
            int top = dy[240 * OUT_W + 320];
            int bot = dy[(size_t)OUT_W * SRC_H + 240 * OUT_W + 320];
            uint8_t *duv = dy + (size_t)OUT_W * OUT_H;
            int topU = duv[120 * OUT_W + 320], topV = duv[120 * OUT_W + 321];
            int botU = duv[360 * OUT_W + 320], botV = duv[360 * OUT_W + 321];
            int top_want = bars7[3].y + yoff, bot_want = bars7[6].y + yoff;
            printf("[probe1] verify: top_Y=%d(want ~%d) bot_Y=%d(want ~%d) "
                   "top_U=%d(want %d) top_V=%d(want %d) bot_U=%d(want %d) bot_V=%d(want %d)\n",
                   top, top_want, bot, bot_want,
                   topU, bars7[3].u, topV, bars7[3].v,
                   botU, bars7[6].u, botV, bars7[6].v);
            if (abs(top - top_want) > 4 || abs(bot - bot_want) > 4 ||
                abs(topU - bars7[3].u) > 4 || abs(topV - bars7[3].v) > 4 ||
                abs(botU - bars7[6].u) > 4 || abs(botV - bars7[6].v) > 4) {
                fprintf(stderr, "[probe1] VERIFY FAIL: 合成结果（Y 或 UV）与预期不符\n");
                return 5;
            }
            printf("[probe1] composition verify OK (Y+UV)\n");
        }

        /* MPP 编码（E1：src 帧直接编码，fd 已在 init 时 import） */
        t0 = now_ms();
        int64_t b = enc_one(&enc, outf);
        double eus = (now_ms() - t0) * 1000.0;
        if (b < 0) { err_frames++; if (err_frames > 10) return 7; }
        else total_bytes += b;
        enc_sum += (uint64_t)eus; enc_n++;
        if (enc_n < 256) enc_us[enc_n] = eus;

        if (f == 1 || (f & 63) == 0)
            printf("[p] frame %d ok (cum_err=%d)\n", f, err_frames);
    }

    /* flush 编码器（EOS） */
    mpp_frame_set_pts(enc.frame, enc.n);
    mpp_frame_set_eos(enc.frame, 1);
    enc_one(&enc, outf);
    enc_one(&enc, outf);
    fflush(outf);
    fclose(outf);

    int fd1 = fd_count();
    int fd_delta_warm = fd1 - fd_warm;   /* 热身(16帧)后→结束：真泄漏信号 */
    int fd_delta_all = fd1 - fd0;        /* 全程：含 MPP 惰性初始化一次性 +N */
    /* 中位数（只取前 256 个采样，插入排序） */
    int m = blit_n < 256 ? blit_n : 256;
    for (int i = 0; i < m; i++) {
        double v = blit_us[i]; int j = i - 1;
        while (j >= 0 && blit_us[j] > v) { blit_us[j+1] = blit_us[j]; j--; }
        blit_us[j+1] = v;
        v = enc_us[i]; j = i - 1;
        while (j >= 0 && enc_us[j] > v) { enc_us[j+1] = enc_us[j]; j--; }
        enc_us[j+1] = v;
    }
    double bmed = blit_us[m/2], emed = enc_us[m/2];

    printf("=== probe1 结果 ===\n");
    printf("frames=%d err_frames=%d\n", total, err_frames);
    printf("blit:  sum=%.1fus n=%d median=%.1fus avg=%.1fus\n",
           (double)blit_sum, blit_n, bmed, (double)blit_sum / blit_n);
    printf("enc:   sum=%.1fus n=%d median=%.1fus avg=%.1fus\n",
           (double)enc_sum, enc_n, emed, (double)enc_sum / enc_n);
    printf("stream: %s bytes=%lld (%.1f kbps @%d fps)\n", outpath,
           (long long)total_bytes, total_bytes * 8.0 / (total / FPS) / 1000.0, FPS);
    printf("fd: before=%d warm(f16)=%d after=%d | all_delta=%d warm_delta=%d (leak if warm_delta>=2)\n",
           fd0, fd_warm, fd1, fd_delta_all, fd_delta_warm);

    int fd_leak_ok = (fd_warm < 0) ? (fd1 - fd0) < 5 : (fd1 - fd_warm) < 2;
    int ok = (err_frames == 0) && total_bytes > 10000 && fd_leak_ok
             && bmed < 2000.0 && emed < 15000.0;
    printf("PROBE1 %s\n", ok ? "PASS" : "FAIL");
    /* 生产语义：petrel-pipe 长驻，boot→reboot 从不 MPP destroy。
     * MPP 1.4.0 析构器本机 abort（hwpipe.c 头注 R6：munmap_chunk
     * invalid pointer / ~MppMetaService assert）。probe 在统计已全量输出后
     * 直接 _exit(0)——跳过已知损坏的析构路径（内核回收全部资源），
     * 与生产"长驻不 destroy"一致，避免误报退出崩溃。 */
    fflush(stdout);
    _exit(ok ? 0 : 8);
}
