/*
 * rga_diag.c — RGA/MPP 能力逐项诊断（Petrel P3 前置实验，第二轮）
 *
 * 背景（第一轮 POC 在设备实测发现）：
 *   1. librga 2.0.0 的 c_RkRgaColorFill 返回 0，但 dmesg 报
 *      "dst:rga2_get_img_info fail / RGA2: DMA buf copy error /
 *       Fix it please enable iommu flag"，读回像素未变化——
 *      fill 在驱动层静默失败。
 *   2. 内核 cmdline 带 swiotlb=1（1MB 池），NV12 1024x768 帧 = 1.12MB > 1MB。
 *   3. RGA 节点无 iommus（无 SMMU），MPP 导入 RGA fd 后 mmap 失败。
 *
 * 本程序逐项定位，每个用例独立：
 *   T1  RGA fill 不同尺寸/分配方式：哪条路径像素真正被写？
 *       a) 128x128 非缓存 DRM   b) 320x240 非缓存 DRM
 *       c) 640x480 非缓存 DRM   d) 128x128 缓存 DRM
 *   T2  MPP 用自分配 DRM 缓冲能否编出有效流（隔离"导入外部 fd"问题）
 *   T3  MPP 导入 RGA 分配的 fd 后 mpp_buffer_get_ptr 是否成功
 *
 * 编译（设备本地）: gcc -O2 -o rga_diag rga_diag.c -I/usr/include/rga -I/usr/include/rockchip -lrga -lrockchip_mpp
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>

#include "RgaApi.h"
#include "rk_mpi.h"
#include "rk_mpi_cmd.h"
#include "rk_venc_cmd.h"
#include "rk_venc_rc.h"
#include "rk_venc_cfg.h"

#define SET_S32(cfg, key, val) do { \
    MPP_RET _r = mpp_enc_cfg_set_s32((cfg), (key), (val)); \
    if (_r != MPP_OK) fprintf(stderr, "  [warn] cfg %s=%d fail(0x%x)\n", (key), (val), (unsigned)_r); \
} while (0)

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* 打包 NV12 读回：Y 行距 w，UV 偏移 w*h */
static int check_red(const uint8_t *buf, int w, int h, int *n_red) {
    const uint8_t *uv = buf + w * h;
    *n_red = 0;
    for (int j = 0; j < h; j += 4)
        for (int i = 0; i < w; i += 4) {
            uint8_t yv = buf[j * w + i];
            uint8_t v  = uv[(j >> 1) * w + (i & ~1)];
            uint8_t u  = uv[(j >> 1) * w + (i & ~1) + 1];
            /* 红色 RGB(255,0,0) -> Y=0x51, V=0xF0, U=0x5A，给宽容差 */
            if (yv < 0x40 && yv > 0x30 && v > 0xE0 && u < 0x70) (*n_red)++;
        }
    return *n_red;
}

static int run_fill_case(const char *name, int w, int h, int cached) {
    bo_t bo = {0};
    int ret = cached ? c_RkRgaGetAllocBufferCache(&bo, w, h, 12)
                     : c_RkRgaGetAllocBuffer(&bo, w, h, 12);
    if (ret != 0) { printf("[%s] alloc FAIL ret=%d\n", name, ret); return 0; }
    c_RkRgaGetMmap(&bo);
    int fd = -1;
    c_RkRgaGetBufferFd(&bo, &fd);
    uint8_t *buf = bo.ptr;
    memset(buf, 0x80, bo.size);  /* 灰底 */

    rga_info_t d = {0};
    d.fd = fd;
    d.virAddr = bo.ptr;
    d.format = RK_FORMAT_YCbCr_420_SP;
    d.bufferSize = (int)bo.size;
    rga_set_rect(&d.rect, 0, 0, w, h, w, h, RK_FORMAT_YCbCr_420_SP);
    d.color = 0xFFFF0000;

    system("dmesg -c > /dev/null 2>&1");
    double t0 = now_ms();
    int r = c_RkRgaColorFill(&d);
    double ms = now_ms() - t0;
    int n_red = 0;
    check_red(buf, w, h, &n_red);
    uint8_t corner = buf[w + 1]; /* (1,1) 应为红色 */

    printf("[%s] %dx%d %s: fill ret=%d (%.1f ms) 像素(1,1)=0x%02X 红像素=%d -> %s\n",
           name, w, h, cached ? "cached" : "uncached",
           r, ms, corner, n_red,
           (n_red > 0) ? "PASS 像素已写" : "FAIL 像素未变");
    fflush(stdout);
    int drc = system("dmesg | grep -iE 'rga|error' | tail -4 > /tmp/_diag_dmesg.txt 2>&1");
    FILE *f = fopen("/tmp/_diag_dmesg.txt", "r");
    if (f) { char line[256]; while (fgets(line, sizeof line, f)) printf("    dmesg: %s", line); fclose(f); }
    c_RkRgaUnmap(&bo);
    c_RkRgaFree(&bo);
    return n_red > 0;
}

/* T1e/f: 虚拟地址路径（fd=-1）——RGA2 驱动可能只支持 dma-buf，也可能支持 vaddr */
static int run_fill_vaddr_case(const char *name, int w, int h, int use_dma_buf) {
    void *buf;
    int fd = -1;
    bo_t bo = {0};
    size_t sz;
    if (use_dma_buf) {
        if (c_RkRgaGetAllocBuffer(&bo, w, h, 12) != 0) return 0;
        c_RkRgaGetMmap(&bo);
        c_RkRgaGetBufferFd(&bo, &fd);
        buf = bo.ptr;
        sz = bo.size;
    } else {
        sz = (size_t)w * h * 3 / 2;
        buf = malloc(sz);
    }
    memset(buf, 0x80, sz);
    rga_info_t d = {0};
    d.fd = -1;                       /* 关键：只给虚拟地址，不给 fd */
    d.virAddr = buf;
    d.format = RK_FORMAT_YCbCr_420_SP;
    d.bufferSize = (int)sz;
    rga_set_rect(&d.rect, 0, 0, w, h, w, h, RK_FORMAT_YCbCr_420_SP);
    d.color = 0xFFFF0000;
    system("dmesg -c > /dev/null 2>&1");
    int r = c_RkRgaColorFill(&d);
    int n_red = 0;
    check_red((uint8_t *)buf, w, h, &n_red);
    printf("[%s] %s vaddr-only(fd=-1): fill ret=%d 红像素=%d -> %s\n",
           name, use_dma_buf ? "DMAbuf-mmap" : "malloc", r, n_red,
           n_red > 0 ? "PASS 像素已写" : "FAIL 像素未变");
    fflush(stdout);
    int drc = system("dmesg | grep -iE 'rga|error' | tail -3 > /tmp/_diag_dmesg.txt 2>&1");
    FILE *f = fopen("/tmp/_diag_dmesg.txt", "r");
    if (f) { char line[256]; while (fgets(line, sizeof line, f)) printf("    dmesg: %s", line); fclose(f); }
    if (use_dma_buf) { c_RkRgaUnmap(&bo); c_RkRgaFree(&bo); }
    else free(buf);
    return n_red > 0;
}

/* T2: MPP 自分配缓冲编码（不导入外部 fd） */
static int run_mpp_selfalloc(int w, int h, int nframes, const char *out) {
    MppCtx ctx; MppApi *mpi;
    if (mpp_create(&ctx, &mpi) != MPP_OK) { printf("[T2] mpp_create FAIL\n"); return 1; }
    if (mpp_init(ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC) != MPP_OK) { printf("[T2] mpp_init FAIL\n"); return 1; }
    MppEncCfg cfg;
    mpp_enc_cfg_init(&cfg);
    SET_S32(cfg, "prep:width", w);
    SET_S32(cfg, "prep:height", h);
    SET_S32(cfg, "prep:hor_stride", w);
    SET_S32(cfg, "prep:ver_stride", h);
    SET_S32(cfg, "prep:format", MPP_FMT_YUV420SP);
    SET_S32(cfg, "rc:mode", MPP_ENC_RC_MODE_CBR);
    SET_S32(cfg, "rc:bps_target", 1000000);
    SET_S32(cfg, "rc:fps_in_num", 30);
    SET_S32(cfg, "rc:fps_in_denom", 1);
    SET_S32(cfg, "rc:fps_out_num", 30);
    SET_S32(cfg, "rc:fps_out_denom", 1);
    SET_S32(cfg, "rc:gop", 1);
    MPP_RET r = mpi->control(ctx, MPP_ENC_SET_CFG, cfg);
    if (r != MPP_OK) { printf("[T2] MPP_ENC_SET_CFG FAIL 0x%x\n", (unsigned)r); return 1; }

    /* 自分配：MPP 自己经 DRM allocator 分配 */
    MppBufferGroup grp;
    size_t need = w * h * 3 / 2;
    if (mpp_buffer_group_get_internal(&grp, MPP_BUFFER_TYPE_DRM) != MPP_OK) {
        printf("[T2] buffer group internal FAIL\n"); return 1;
    }
    MppBuffer buf = NULL;
    mpp_buffer_get(grp, &buf, need);
    if (!buf) { printf("[T2] buffer get FAIL\n"); return 1; }
    uint8_t *p = (uint8_t *)mpp_buffer_get_ptr(buf);
    printf("[T2] MPP 自分配: ptr=%p fd=%d size=%zu\n", p, mpp_buffer_get_fd(buf), mpp_buffer_get_size(buf));
    if (!p) { printf("[T2] get_ptr NULL（MPP 自己的 DRM 缓冲都无法映射？）\n"); return 1; }
    memset(p, 0x80, need);
    /* 手动画个红块，验证编码链路能带上像素差异 */
    for (int j = 40; j < 80; j++)
        for (int i = 40; i < 120; i++) {
            p[j*w+i] = 0x51;
            uint8_t *uv = p + w*h;
            uv[(j>>1)*w+(i&~1)] = 0xF0; uv[(j>>1)*w+(i&~1)+1] = 0x5A;
        }

    MppFrame frame;
    mpp_frame_init(&frame);
    mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
    mpp_frame_set_width(frame, w);
    mpp_frame_set_height(frame, h);
    mpp_frame_set_hor_stride(frame, w);
    mpp_frame_set_ver_stride(frame, h);
    mpp_frame_set_buffer(frame, buf);

    uint8_t *pkt_mem = malloc(4 * 1024 * 1024);
    MppPacket pkt;
    mpp_packet_init(&pkt, pkt_mem, 4 * 1024 * 1024);

    FILE *f264 = fopen(out, "wb");
    int ok = 0, hdr = 0, nout = 0, total = 0;
    double t0 = now_ms();
    for (int n = 0; n < nframes; n++) {
        mpp_frame_set_pts(frame, n);
        MPP_RET er = mpi->encode(ctx, frame, &pkt);
        if (er != MPP_OK) { printf("[T2] frame %d encode ret=0x%x\n", n, (unsigned)er); break; }
        if (mpp_frame_get_info_change(frame) && !hdr) {
            MppPacket hp = NULL;
            if (mpi->control(ctx, MPP_ENC_GET_HDR_SYNC, &hp) == MPP_OK) {
                fwrite(mpp_packet_get_data(hp), 1, mpp_packet_get_length(hp), f264);
                mpp_packet_deinit(&hp);
                hdr = 1;
                printf("[T2] SPS/PPS 已出\n");
            }
        }
        size_t pl = mpp_packet_get_length(pkt);
        if (pl > 0) { fwrite(mpp_packet_get_data(pkt), 1, pl, f264); nout++; total += pl; }
    }
    double enc_ms = now_ms() - t0;
    fclose(f264);
    ok = (nout > 0 && hdr);
    printf("[T2] MPP 自分配编码: %s 帧数=%d 码流=%dB 耗时=%.1fms (~%.1ffps)\n",
           ok ? "PASS" : "FAIL", nout, total, enc_ms, nframes * 1000.0 / enc_ms);
    mpp_packet_deinit(&pkt); free(pkt_mem);
    mpp_frame_deinit(&frame);
    mpp_buffer_put(buf);
    mpp_buffer_group_put(&grp);
    mpp_enc_cfg_deinit(cfg);
    mpp_destroy(ctx);
    return ok ? 0 : 1;
}

/* T3: MPP 导入 RGA 分配的 fd */
static int run_mpp_import(int w, int h) {
    bo_t bo = {0};
    if (c_RkRgaGetAllocBuffer(&bo, w, h, 12) != 0) return 1;
    c_RkRgaGetMmap(&bo);
    int fd = -1;
    c_RkRgaGetBufferFd(&bo, &fd);

    MppCtx ctx; MppApi *mpi;
    mpp_create(&ctx, &mpi);
    MppBuffer buf = NULL;
    MppBufferInfo info;
    memset(&info, 0, sizeof info);
    info.type = MPP_BUFFER_TYPE_EXT_DMA;
    info.fd = fd;
    info.size = bo.size;
    MPP_RET r = mpp_buffer_import(&buf, &info);
    void *p = (r == MPP_OK && buf) ? mpp_buffer_get_ptr(buf) : NULL;
    printf("[T3] MPP 导入 RGA fd=%d size=%zu: import=%s ptr=%p -> %s\n",
           fd, bo.size, r == MPP_OK ? "ok" : "FAIL", p,
           (r == MPP_OK && p) ? "PASS 零拷贝可用" : "FAIL mmap 失败");
    if (buf) mpp_buffer_put(buf);
    if (ctx) mpp_destroy(ctx);
    c_RkRgaUnmap(&bo);
    c_RkRgaFree(&bo);
    return (r == MPP_OK && p) ? 0 : 1;
}

int main(int argc, char **argv) {
    int nframes = argc > 1 ? atoi(argv[1]) : 30;
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== RGA/MPP 能力诊断 ===\n");
    if (c_RkRgaInit() != 0) { printf("c_RkRgaInit FAIL\n"); return 1; }

    int pass_a = run_fill_case("T1a", 128, 128, 0);
    int pass_b = run_fill_case("T1b", 320, 240, 0);
    int pass_c = run_fill_case("T1c", 640, 480, 0);
    int pass_d = run_fill_case("T1d", 128, 128, 1);

    int t2 = run_mpp_selfalloc(1024, 768, nframes, "/tmp/_diag.264");
    int t3 = run_mpp_import(1024, 768);

    c_RkRgaDeInit();
    printf("\n=== 结论 ===\n");
    printf("T1 RGA color fill: %s\n",
           (pass_a||pass_b||pass_c||pass_d) ? "可用（见上表具体路径）" : "全部失败（驱动层 DMA 错误）");
    printf("T2 MPP 自分配编码: %s\n", t2 == 0 ? "PASS" : "FAIL");
    printf("T3 MPP 导入 RGA fd: %s\n", t3 == 0 ? "PASS" : "FAIL");
    return 0;
}
