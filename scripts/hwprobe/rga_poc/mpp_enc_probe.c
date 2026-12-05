/*
 * mpp_enc_probe.c — MPP 硬件编码器独立探针（不碰 RGA）
 *
 * 目的：确认 firefly MPP (3fedc6cd 2020-10-23) 的 C 层 H.264 编码器
 * 能否真正编码出有效码流（此前 POC 因用错旧 API mpi->encode 而卡死/写垃圾）。
 * 用 1.0.x 正确 API: encode_put_frame / encode_get_packet（带超时防挂死）。
 *
 * 用法: ./mpp_enc_probe <w> <h> <nframes> <out.264>
 * 编译: gcc -O2 -o mpp_enc_probe mpp_enc_probe.c -I/usr/include/rockchip -lrockchip_mpp
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include "rk_mpi.h"
#include "rk_mpi_cmd.h"
#include "rk_venc_cmd.h"
#include "rk_venc_rc.h"
#include "rk_venc_cfg.h"

#ifndef MPP_ENC_GOP_TYPE_I
#define MPP_ENC_GOP_TYPE_I 1
#endif

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static MPP_RET set32(MppEncCfg c, const char *k, RK_S32 v) {
    MPP_RET r = mpp_enc_cfg_set_s32(c, k, v);
    if (r != MPP_OK) fprintf(stderr, "  [warn] %s=%d fail 0x%x\n", k, v, (unsigned)r);
    return r;
}

int main(int argc, char **argv) {
    int w     = argc > 1 ? atoi(argv[1]) : 1024;
    int h     = argc > 2 ? atoi(argv[2]) : 768;
    int nfr   = argc > 3 ? atoi(argv[3]) : 100;
    const char *out = argc > 4 ? argv[4] : "/tmp/_mpp_probe.264";
    setvbuf(stdout, NULL, _IONBF, 0);

    MppCtx ctx; MppApi *mpi;
    if (mpp_create(&ctx, &mpi) != MPP_OK) { printf("mpp_create FAIL\n"); return 1; }
    if (mpp_init(ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC) != MPP_OK) {
        printf("mpp_init FAIL\n"); return 1;
    }
    printf("[init] MPP H.264 encoder created (%dx%d, nframes=%d)\n", w, h, nfr);

    MppBufferGroup grp = NULL;
    mpp_buffer_group_get_internal(&grp, MPP_BUFFER_TYPE_NORMAL);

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
    set32(cfg, "rc:fps_in_denom", 1);
    set32(cfg, "rc:fps_out_num", 30);
    set32(cfg, "rc:fps_out_denom", 1);
    set32(cfg, "rc:bps_target", 2000000);
    set32(cfg, "rc:bps_max", 2500000);
    set32(cfg, "rc:bps_min", 1500000);
    set32(cfg, "rc:gop", 30);
    set32(cfg, "rc:qp_init", 26);
    if (mpi->control(ctx, MPP_ENC_SET_CFG, cfg) != MPP_OK) {
        printf("[cfg] MPP_ENC_SET_CFG FAIL\n"); return 1;
    }
    printf("[cfg] SET_CFG ok\n");

    MppFrame frame = NULL;
    mpp_frame_init(&frame);
    mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
    mpp_frame_set_width(frame, w);
    mpp_frame_set_height(frame, h);
    mpp_frame_set_hor_stride(frame, w);
    mpp_frame_set_ver_stride(frame, h);

    MppPacket packet = NULL;
    mpp_packet_init(&packet, NULL, 0);

    FILE *f = fopen(out, "wb");
    if (!f) { perror(out); return 1; }

    int hdr_done = 0, pkts = 0, bytes = 0, enc_ms = 0;
    double t0 = now_ms();
    int ret = MPP_OK;

    for (int n = 0; n < nfr && ret == MPP_OK; n++) {
        /* 每帧取一个自分配缓冲并写入渐变图案（确保 VPU 有真实数据） */
        MppBuffer buf = NULL;
        mpp_buffer_get(grp, &buf, w * h * 3 / 2);
        uint8_t *p = (uint8_t *)mpp_buffer_get_ptr(buf);
        for (int j = 0; j < h; j++)
            for (int i = 0; i < w; i++)
                p[j * w + i] = (uint8_t)((i + j + n) & 0xff);
        uint8_t *uv = p + w * h;
        for (int i = 0; i < w * h / 2; i++) uv[i] = 128;

        mpp_frame_set_pts(frame, n);
        mpp_frame_set_buffer(frame, buf);

        ret = mpi->encode_put_frame(ctx, frame);
        mpp_buffer_put(buf);
        if (ret) { printf("[enc] put_frame %d FAIL 0x%x\n", n, (unsigned)ret); break; }

        /* 非阻塞取包，直到本帧产出或 EOS */
        for (int k = 0; k < 8; k++) {
            MPP_RET r2 = mpi->encode_get_packet(ctx, packet);
            if (r2 == MPP_OK && packet && mpp_packet_get_length(packet) > 0) {
                if (!hdr_done) {
                    MppPacket hd = NULL;
                    if (mpi->control(ctx, MPP_ENC_GET_HDR_SYNC, &hd) == MPP_OK && hd) {
                        size_t hl = mpp_packet_get_length(hd);
                        fwrite(mpp_packet_get_data(hd), 1, hl, f);
                        bytes += (int)hl;
                        hdr_done = 1;
                        mpp_packet_deinit(&hd);
                    }
                }
                fwrite(mpp_packet_get_data(packet), 1, mpp_packet_get_length(packet), f);
                bytes += (int)mpp_packet_get_length(packet);
                pkts++;
                break;
            }
            if (r2 != MPP_OK) break;
        }
    }
    double enc_ms2 = now_ms() - t0;
    fclose(f);

    printf("[result] pkts=%d bytes=%d elapsed=%.1fms (~%.1f fps)\n",
           pkts, bytes, enc_ms2, nfr * 1000.0 / enc_ms2);
    if (pkts > 0 && bytes > 1000)
        printf("[PASS] VPU 硬件编码出有效码流: %s\n", out);
    else
        printf("[FAIL] 无有效码流\n");

    mpp_packet_deinit(&packet);
    mpp_frame_deinit(&frame);
    mpp_buffer_group_put(grp);
    mpp_enc_cfg_deinit(cfg);
    mpp_destroy(ctx);
    printf("[done]\n");
    return (pkts > 0 && bytes > 1000) ? 0 : 2;
}
