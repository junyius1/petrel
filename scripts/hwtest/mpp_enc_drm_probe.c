/*
 * mpp_enc_drm_probe.c — MPP H.264 硬件编码独立验证 (Firefly RK3399Pro, MPP 1.4.0)
 *
 * 历史: 早期 mpp_enc_probe.c 用 MPP_BUFFER_TYPE_NORMAL 堆缓冲, VPU 无法 DMA
 *       -> VPU_IOC_SET_REG errno 14 -> 误判 "VPU 硬编不可用"。
 *       官方 /usr/bin/mpi_enc_test 用 MPP_BUFFER_TYPE_DRM|CACHABLE 正常。
 *
 * 本探针严格照 rockchip-linux/mpp v1.4.0 test/mpi_enc_test.c 的循环模式:
 *   - SET_OUTPUT_TIMEOUT = MPP_POLL_BLOCK (阻塞式取包)
 *   - frm_buf 大小 = frame_size + header_size, pkt_buf = frame_size
 *   - SPS/PPS: 循环前 mpp_packet_init_with_buffer + MPP_ENC_GET_HDR_SYNC(packet 按值)
 *   - 每帧: packet 重新 init_with_buffer -> set_length(0) -> put_frame
 *           -> do { encode_get_packet(ctx, &packet); 写; deinit } while (!eoi)
 *       注意 encode_get_packet 第二参是 MppPacket* (传 &packet),
 *       传错(传 packet 值)会破坏内部指针导致永久阻塞 —— 之前自研探针挂死的根因。
 *
 * 用法: ./mpp_enc_drm_probe <in.nv12> <out.264> <w> <h> <nframes>
 * 编译: gcc -O2 -o mpp_enc_drm_probe mpp_enc_drm_probe.c -I/usr/include/rockchip -lrockchip_mpp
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
        fprintf(stderr, "input too small for one frame\n");
        fclose(f); free(frame_data); return 1;
    }
    fclose(f);

    /* 缓冲大小公式照 mpi_enc_test (mpi_enc_ref.c / mpi_enc_test.c) */
    size_t aligned_frame = (size_t)MPP_ALIGN(MPP_ALIGN(w, 64), 64)
                            * MPP_ALIGN(MPP_ALIGN(h, 64), 64) * 3 / 2;
    size_t header_size = (size_t)MPP_ALIGN(
        MPP_ALIGN(w, 16) * MPP_ALIGN(h, 16) / 16, 4096);

    MppCtx ctx; MppApi *mpi;
    if (mpp_create(&ctx, &mpi) != MPP_OK) { printf("mpp_create FAIL\n"); return 1; }

    /* 阻塞式取包 (mpi_enc_test 同款) */
    MppPollType timeout = MPP_POLL_BLOCK;
    if (mpi->control(ctx, MPP_SET_OUTPUT_TIMEOUT, &timeout) != MPP_OK)
        printf("[warn] SET_OUTPUT_TIMEOUT failed\n");

    if (mpp_init(ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC) != MPP_OK) {
        printf("mpp_init FAIL\n"); return 1;
    }
    printf("[init] MPP H.264 encoder %dx%d nframes=%d (MPP 1.4.0 vendor pattern)\n", w, h, nfr);

    MppBufferGroup grp = NULL;
    mpp_buffer_group_get_internal(&grp, MPP_BUFFER_TYPE_DRM | MPP_BUFFER_FLAGS_CACHABLE);

    MppBuffer frm_buf = NULL, pkt_buf = NULL;
    if (mpp_buffer_get(grp, &frm_buf, aligned_frame + header_size) != MPP_OK || !frm_buf) {
        printf("[alloc] frm_buf FAIL\n"); return 1;
    }
    if (mpp_buffer_get(grp, &pkt_buf, aligned_frame) != MPP_OK || !pkt_buf) {
        printf("[alloc] pkt_buf FAIL\n"); return 1;
    }
    void *bptr = mpp_buffer_get_ptr(frm_buf);
    if (!bptr) { printf("[alloc] buffer ptr NULL\n"); return 1; }
    printf("[alloc] frm fd=%d size=%zu ptr=%p | pkt fd=%d size=%zu\n",
           mpp_buffer_get_fd(frm_buf), mpp_buffer_get_size(frm_buf), bptr,
           mpp_buffer_get_fd(pkt_buf), mpp_buffer_get_size(pkt_buf));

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

    /* SPS/PPS: 编码器启动后、编码循环前取一次 (mpi_enc_test 同款, packet 按值传) */
    {
        MppPacket hd = NULL;
        mpp_packet_init_with_buffer(&hd, pkt_buf);
        mpp_packet_set_length(hd, 0);
        ret = mpi->control(ctx, MPP_ENC_GET_HDR_SYNC, hd);
        if (ret == MPP_OK && hd) {
            void *hptr = mpp_packet_get_pos(hd);
            size_t hlen = mpp_packet_get_length(hd);
            if (hptr && hlen > 0) {
                fwrite(hptr, 1, hlen, fo);
                bytes += (int)hlen;
                printf("[hdr] %zu bytes SPS/PPS\n", hlen);
            }
        } else {
            printf("[warn] GET_HDR_SYNC ret 0x%x\n", (unsigned)ret);
        }
        if (hd) mpp_packet_deinit(&hd);
    }

    int pkts = 0, pkt_eos = 0;
    struct timespec ts0, ts1;
    clock_gettime(CLOCK_MONOTONIC, &ts0);

    for (int n = 0; n < nfr && !pkt_eos; n++) {
        memcpy(bptr, frame_data, frame_size);
        __clear_cache(bptr, (char *)bptr + frame_size);

        mpp_frame_set_pts(frame, n);
        mpp_frame_set_eos(frame, n == nfr - 1 ? 1 : 0);
        mpp_frame_set_buffer(frame, frm_buf);

        ret = mpi->encode_put_frame(ctx, frame);
        if (ret) { printf("[enc] put_frame %d FAIL 0x%x\n", n, (unsigned)ret); break; }

        /* 每帧一个 packet, 生命周期 = 本帧 (mpi_enc_test 同款) */
        MppPacket packet = NULL;
        mpp_packet_init_with_buffer(&packet, pkt_buf);
        mpp_packet_set_length(packet, 0);
        int eoi = 1;
        do {
            ret = mpi->encode_get_packet(ctx, &packet);
            if (ret) {
                printf("[enc] get_packet frame %d ret 0x%x\n", n, (unsigned)ret);
                break;
            }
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

    printf("\n[result] pkts=%d bytes=%d elapsed=%.1fms (~%.1f fps) eos=%d\n",
           pkts, bytes, ms, ms > 0 ? nfr * 1000.0 / ms : 0, pkt_eos);
    if (pkts > 0 && bytes > 1000)
        printf("[PASS] VPU 硬件编码出有效码流: %s\n", out);
    else
        printf("[FAIL] 无有效码流\n");

    mpp_frame_deinit(&frame);
    mpp_buffer_put(frm_buf);
    mpp_buffer_put(pkt_buf);
    mpp_buffer_group_put(grp);
    mpp_enc_cfg_deinit(cfg);
    mpp_destroy(ctx);
    free(frame_data);
    printf("[done]\n");
    return (pkts > 0 && bytes > 1000) ? 0 : 2;
}
