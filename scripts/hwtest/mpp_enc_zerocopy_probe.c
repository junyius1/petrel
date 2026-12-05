/*
 * mpp_enc_zerocopy_probe.c — 验证 RGA DMA fd 零拷贝导入 MPP H.264 编码器 (E1 路径)
 *
 * 目标: 判定生产管线能否 RGA 输出 -> (fd 导入) -> MPP 编码器, 无整帧 CPU 拷贝。
 *
 * 步骤:
 *   1) RGA 分配 NV12 缓冲, CPU 写入帧内容 (测试用, 生产由 RGA blit 写入)
 *   2) mpp_buffer_import: MPP_BUFFER_TYPE_EXT_DMA + rga_dma_fd + size
 *   3) MPP H.264 编码, 帧 buffer = 导入缓冲 (fd 交给 VPU DMA)
 *   4) 出包则零拷贝路径成立; 对比 mpp_enc_drm_probe (E2 拷贝路径)
 *
 * 编译: gcc -O2 -o mpp_enc_zerocopy_probe mpp_enc_zerocopy_probe.c \
 *         -I/usr/include/rga -I/usr/include/rockchip -lrga -lrockchip_mpp
 * 用法: ./mpp_enc_zerocopy_probe <in.nv12> <out.264> <w> <h> <nframes>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include "RgaApi.h"
#include "rk_mpi.h"
#include "rk_mpi_cmd.h"
#include "rk_venc_cmd.h"
#include "rk_venc_rc.h"
#include "rk_venc_cfg.h"

#ifndef MPP_ALIGN
#define MPP_ALIGN(x, a) (((x) + (a) - 1) & ~((a) - 1))
#endif

static MPP_RET set32(MppEncCfg c, const char *k, RK_S32 v) {
    MPP_RET r = mpp_enc_cfg_set_s32(c, k, v);
    if (r != MPP_OK) fprintf(stderr, "  [warn] %s=%d fail 0x%x\n", k, v, (unsigned)r);
    return r;
}

int main(int argc, char **argv) {
    if (argc < 6) {
        fprintf(stderr, "usage: %s in.nv12 out.264 w h nframes\n", argv[0]);
        return 1;
    }
    const char *in = argv[1], *out = argv[2];
    int w = atoi(argv[3]), h = atoi(argv[4]), nfr = atoi(argv[5]);
    setvbuf(stdout, NULL, _IONBF, 0);

    FILE *f = fopen(in, "rb");
    if (!f) { perror(in); return 1; }
    size_t frame_size = (size_t)w * h * 3 / 2;
    uint8_t *frame_data = malloc(frame_size);
    if (fread(frame_data, 1, frame_size, f) != frame_size) {
        fprintf(stderr, "input too small\n");
        fclose(f); free(frame_data); return 1;
    }
    fclose(f);

    size_t aligned_frame = (size_t)MPP_ALIGN(MPP_ALIGN(w, 64), 64)
                            * MPP_ALIGN(MPP_ALIGN(h, 64), 64) * 3 / 2;
    size_t header_size = (size_t)MPP_ALIGN(
        MPP_ALIGN(w, 16) * MPP_ALIGN(h, 16) / 16, 4096);

    /* --- 1) RGA 分配 NV12 缓冲并填入帧内容 (生产场景 = RGA blit 写入) --- */
    if (c_RkRgaInit() != 0) { printf("rga init FAIL\n"); return 1; }
    bo_t rgabo = {0};
    if (c_RkRgaGetAllocBuffer(&rgabo, w, h, 12) != 0) {
        printf("[rga] alloc FAIL\n"); return 1;
    }
    c_RkRgaGetMmap(&rgabo);
    int rga_fd = -1;
    c_RkRgaGetBufferFd(&rgabo, &rga_fd);
    if (!rgabo.ptr) { printf("[rga] mmap ptr NULL\n"); return 1; }
    memcpy(rgabo.ptr, frame_data, frame_size);
    __clear_cache(rgabo.ptr, (char *)rgabo.ptr + frame_size);
    printf("[E1] RGA buffer: fd=%d size=%zu (>=need %zu+%zu=%zu)\n",
           rga_fd, rgabo.size, aligned_frame, header_size, aligned_frame + header_size);
    if (rgabo.size < aligned_frame + header_size) {
        printf("[E1] RGA buffer 不够大, 编码器会越界 — 但先试\n");
    }

    /* --- 2) 导入 RGA fd 到 MPP --- */
    MppCtx ctx; MppApi *mpi;
    if (mpp_create(&ctx, &mpi) != MPP_OK) { printf("mpp_create FAIL\n"); return 1; }
    MppPollType timeout = MPP_POLL_BLOCK;
    mpi->control(ctx, MPP_SET_OUTPUT_TIMEOUT, &timeout);
    if (mpp_init(ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC) != MPP_OK) {
        printf("mpp_init FAIL\n"); return 1;
    }

    MppBufferGroup grp = NULL;
    mpp_buffer_group_get_internal(&grp, MPP_BUFFER_TYPE_DRM | MPP_BUFFER_FLAGS_CACHABLE);

    MppBuffer imported = NULL;
    MppBufferInfo info = {0};
    info.type = MPP_BUFFER_TYPE_EXT_DMA;
    info.fd   = rga_fd;
    info.size = aligned_frame + header_size;
    MPP_RET ir = mpp_buffer_import(&imported, &info);
    printf("[E1] mpp_buffer_import(fd=%d, size=%zu) ret=0x%x buf=%p\n",
           rga_fd, (size_t)info.size, (unsigned)ir, (void *)imported);
    if (ir != MPP_OK || !imported) {
        printf("[E1] FAIL: 导入失败 — 零拷贝路径不可用, 需 E2 拷贝路径\n");
        c_RkRgaUnmap(&rgabo); c_RkRgaFree(&rgabo); c_RkRgaDeInit();
        mpp_buffer_group_put(grp); mpp_destroy(ctx); free(frame_data);
        return 3;
    }
    void *iptr = mpp_buffer_get_ptr(imported);
    int ifd = mpp_buffer_get_fd(imported);
    size_t isz = mpp_buffer_get_size(imported);
    printf("[E1] imported: ptr=%p fd=%d size=%zu (ptr 为 NULL 可接受, VPU 只用 fd)\n",
           iptr, ifd, isz);

    /* pkt_buf 仍用 MPP DRM 组 (编码器输出缓冲, 与输入零拷贝无关) */
    MppBuffer pkt_buf = NULL;
    if (mpp_buffer_get(grp, &pkt_buf, aligned_frame) != MPP_OK || !pkt_buf) {
        printf("[alloc] pkt_buf FAIL\n"); return 1;
    }

    MppEncCfg cfg;
    mpp_enc_cfg_init(&cfg);
    set32(cfg, "codec:type", MPP_VIDEO_CodingAVC);
    set32(cfg, "prep:width", w);
    set32(cfg, "prep:height", h);
    set32(cfg, "prep:hor_stride", w);
    set32(cfg, "prep:ver_stride", h);
    set32(cfg, "prep:format", MPP_FMT_YUV420SP);
    set32(cfg, "rc:mode", MPP_ENC_RC_MODE_CBR);
    set32(cfg, "rc:fps_in_num", 30);
    set32(cfg, "rc:fps_in_denorm", 1);
    set32(cfg, "rc:fps_out_num", 30);
    set32(cfg, "rc:fps_out_denorm", 1);
    set32(cfg, "rc:bps_target", 2000000);
    set32(cfg, "rc:bps_max", 2500000);
    set32(cfg, "rc:bps_min", 1500000);
    set32(cfg, "rc:gop", 30);
    set32(cfg, "h264:profile", 100);
    set32(cfg, "h264:level", 40);
    set32(cfg, "h264:cabac_en", 1);
    set32(cfg, "h264:trans8x8", 1);
    if (mpi->control(ctx, MPP_ENC_SET_CFG, cfg) != MPP_OK) {
        printf("[cfg] SET_CFG FAIL\n"); return 1;
    }
    printf("[cfg] SET_CFG ok\n");

    MppFrame frame = NULL;
    mpp_frame_init(&frame);
    mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
    mpp_frame_set_width(frame, w);
    mpp_frame_set_height(frame, h);
    mpp_frame_set_hor_stride(frame, w);
    mpp_frame_set_ver_stride(frame, h);

    FILE *fo = fopen(out, "wb");
    if (!fo) { perror(out); return 1; }

    int bytes = 0, ret = MPP_OK;
    MppPacket hd = NULL;
    mpp_packet_init_with_buffer(&hd, pkt_buf);
    mpp_packet_set_length(hd, 0);
    ret = mpi->control(ctx, MPP_ENC_GET_HDR_SYNC, hd);
    if (ret == MPP_OK && hd) {
        void *hptr = mpp_packet_get_pos(hd);
        size_t hlen = mpp_packet_get_length(hd);
        if (hptr && hlen > 0) { fwrite(hptr, 1, hlen, fo); bytes += (int)hlen;
                                printf("[hdr] %zu bytes SPS/PPS\n", hlen); }
    } else printf("[warn] GET_HDR_SYNC ret 0x%x\n", (unsigned)ret);
    if (hd) mpp_packet_deinit(&hd);

    int pkts = 0, pkt_eos = 0;
    struct timespec ts0, ts1;
    clock_gettime(CLOCK_MONOTONIC, &ts0);

    for (int n = 0; n < nfr && !pkt_eos; n++) {
        /* 零拷贝: 不写 buffer, 直接用导入的 RGA fd 帧 */
        mpp_frame_set_pts(frame, n);
        mpp_frame_set_eos(frame, n == nfr - 1 ? 1 : 0);
        mpp_frame_set_buffer(frame, imported);

        ret = mpi->encode_put_frame(ctx, frame);
        if (ret) { printf("[enc] put_frame %d FAIL 0x%x\n", n, (unsigned)ret); break; }

        MppPacket packet = NULL;
        mpp_packet_init_with_buffer(&packet, pkt_buf);
        mpp_packet_set_length(packet, 0);
        int eoi = 1;
        do {
            ret = mpi->encode_get_packet(ctx, &packet);
            if (ret) { printf("[enc] get_packet frame %d ret 0x%x\n", n, (unsigned)ret); break; }
            if (!packet) break;
            void *pptr = mpp_packet_get_pos(packet);
            size_t plen = mpp_packet_get_length(packet);
            if (pptr && plen > 0) {
                fwrite(pptr, 1, plen, fo);
                bytes += (int)plen;
                pkts++;
                if (n < 3 || n % 10 == 0)
                    printf("encoded frame %2d   size %zu\n", n, plen);
            }
            pkt_eos = mpp_packet_get_eos(packet);
            mpp_packet_deinit(&packet);
        } while (!eoi);
    }

    clock_gettime(CLOCK_MONOTONIC, &ts1);
    double ms = (ts1.tv_sec - ts0.tv_sec) * 1000.0 + (ts1.tv_nsec - ts0.tv_nsec) / 1e6;
    fflush(fo);
    fclose(fo);

    printf("\n[result] pkts=%d bytes=%d elapsed=%.1fms eos=%d\n", pkts, bytes, ms, pkt_eos);
    if (pkts > 0 && bytes > 1000)
        printf("[E1 PASS] 零拷贝 (RGA fd -> MPP VPU) 出有效码流: %s\n", out);
    else
        printf("[E1 FAIL] 零拷贝路径无效\n");

    mpp_frame_deinit(&frame);
    mpp_buffer_put(pkt_buf);
    mpp_buffer_put(imported);
    mpp_buffer_group_put(grp);
    mpp_enc_cfg_deinit(cfg);
    mpp_destroy(ctx);
    c_RkRgaUnmap(&rgabo); c_RkRgaFree(&rgabo); c_RkRgaDeInit();
    free(frame_data);
    printf("[done]\n");
    return (pkts > 0 && bytes > 1000) ? 0 : 2;
}
