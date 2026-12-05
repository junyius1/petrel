/*
 * hwpipe_probe.c -- MPP decode -> RGA NV16->NV12 -> RGA box -> MPP H.264
 *                    完整硬件链路单进程验证 (RK3399Pro)
 *
 * 验证目标 (Petrel P3 前置):
 *   E1: RGA 画完框的 NV12 缓冲 fd, 经 mpp_buffer_import(EXT_DMA) 直接
 *       送入 MPP H.264 编码器 -- 零拷贝, 无整帧 CPU 拷贝
 *   E2: 对照组, 进程内 DRM|CACHABLE 缓冲 + 一次 memcpy (兜底路径)
 *
 * 注: 此前 mpp_enc_probe.c 误用 MPP_BUFFER_TYPE_NORMAL (CPU 堆) 导致
 *     VPU_IOC_SET_REG errno 14, 曾误判 "VPU 硬编不可用";
 *     官方 /usr/bin/mpi_enc_test 用 DRM|CACHABLE 在本板可正常编码。
 *
 * 编译: gcc -O2 -o hwpipe_probe hwpipe_probe.c \
 *         -I/usr/include/rockchip -I/usr/include/rga -lrockchip_mpp -lrga
 * 用法: ./hwpipe_probe [in.jpg] [e1.264] [e2.264] [nframes]
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/ioctl.h>

#include <rockchip/rk_type.h>
#include <rockchip/mpp_err.h>
#include <rockchip/rk_mpi.h>
#include <rockchip/rk_mpi_cmd.h>
#include <rockchip/mpp_task.h>
#include <rockchip/mpp_meta.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_buffer.h>
#include <rockchip/mpp_meta.h>
#include <rockchip/rk_venc_cmd.h>
#include <rockchip/rk_venc_rc.h>
#include <rockchip/rk_venc_cfg.h>
#include <rga/RgaApi.h>

#define IMAGE_WIDTH  1024
#define IMAGE_HEIGHT 768
#define BOX_X 200
#define BOX_Y 150
#define BOX_W 400
#define BOX_H 300
#define BOX_T 4
#define DECODED_FORMAT MPP_FMT_YUV422SP

#ifndef MPP_ALIGN
#define MPP_ALIGN(x, a) (((x) + (a) - 1) & ~((a) - 1))
#endif

static MppCtx dec_ctx = NULL;
static MppApi *mpi = NULL;
static MppBufferGroup dec_grp = NULL;
static MppBuffer dec_in_buf = NULL;
static MppBuffer dec_out_buf = NULL;
static MppPacket dec_packet = NULL;
static MppFrame dec_out_frame = NULL;
static MppFrame dec_frame = NULL;
static MppTask dec_in_task = NULL;
static MppTask dec_out_task = NULL;

static bo_t nv12_bo = { .fd = -1 };
static int nv12_dma_fd = -1;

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

static int read_file(const char *p, unsigned char **data, size_t *size) {
    FILE *fp = fopen(p, "rb");
    if (!fp) { perror(p); return -1; }
    fseek(fp, 0, SEEK_END);
    long n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    *data = malloc(n);
    if (fread(*data, 1, n, fp) != (size_t)n) { fclose(fp); return -1; }
    fclose(fp);
    *size = n;
    printf("[jpg] %s %zu bytes\n", p, n);
    return 0;
}
/* ========== 1) MPP MJPEG 硬解码 ========== */

static int dec_init(void) {
    MPP_RET ret;
    if (mpp_create(&dec_ctx, &mpi) != MPP_OK) { printf("[dec] mpp_create FAIL\n"); return -1; }
    if (mpp_init(dec_ctx, MPP_CTX_DEC, MPP_VIDEO_CodingMJPEG) != MPP_OK) {
        printf("[dec] mpp_init MJPEG FAIL\n"); return -1;
    }
    MppFrameFormat fmt = DECODED_FORMAT;
    if (mpi->control(dec_ctx, MPP_DEC_SET_OUTPUT_FORMAT, &fmt) != MPP_OK) {
        printf("[dec] SET_OUTPUT_FORMAT FAIL\n"); return -1;
    }
    if (mpp_buffer_group_get_internal(&dec_grp, MPP_BUFFER_TYPE_DRM) != MPP_OK) {
        printf("[dec] drm group FAIL\n"); return -1;
    }
    printf("[dec] init ok (MJPEG -> NV16, DRM group)\n");
    return 0;
}

static int dec_run(const unsigned char *jpeg, size_t jpeg_sz) {
    MPP_RET ret;
    if (mpp_buffer_get(dec_grp, &dec_in_buf, jpeg_sz) != MPP_OK) { printf("[dec] in_buf FAIL\n"); return -1; }
    memcpy(mpp_buffer_get_ptr(dec_in_buf), jpeg, jpeg_sz);
    size_t out_sz = (size_t)IMAGE_WIDTH * IMAGE_HEIGHT * 4;
    if (mpp_buffer_get(dec_grp, &dec_out_buf, out_sz) != MPP_OK) { printf("[dec] out_buf FAIL\n"); return -1; }
    printf("[dec] in_buf fd=%d  out_buf fd=%d\n", mpp_buffer_get_fd(dec_in_buf), mpp_buffer_get_fd(dec_out_buf));
    if (mpp_packet_init_with_buffer(&dec_packet, dec_in_buf) != MPP_OK) { printf("[dec] packet FAIL\n"); return -1; }
    mpp_packet_set_pos(dec_packet, mpp_buffer_get_ptr(dec_in_buf));
    mpp_packet_set_length(dec_packet, jpeg_sz);
    mpp_packet_set_eos(dec_packet);
    if (mpp_frame_init(&dec_out_frame) != MPP_OK) { printf("[dec] frame FAIL\n"); return -1; }
    mpp_frame_set_width(dec_out_frame, IMAGE_WIDTH);
    mpp_frame_set_height(dec_out_frame, IMAGE_HEIGHT);
    mpp_frame_set_hor_stride(dec_out_frame, IMAGE_WIDTH);
    mpp_frame_set_ver_stride(dec_out_frame, IMAGE_HEIGHT);
    mpp_frame_set_fmt(dec_out_frame, DECODED_FORMAT);
    mpp_frame_set_buf_size(dec_out_frame, out_sz);
    mpp_frame_set_buffer(dec_out_frame, dec_out_buf);
    if (mpi->poll(dec_ctx, MPP_PORT_INPUT, MPP_POLL_BLOCK) != MPP_OK) { printf("[dec] poll in FAIL\n"); return -1; }
    if (mpi->dequeue(dec_ctx, MPP_PORT_INPUT, &dec_in_task) != MPP_OK) { printf("[dec] dequeue in FAIL\n"); return -1; }
    mpp_task_meta_set_packet(dec_in_task, KEY_INPUT_PACKET, dec_packet);
    mpp_task_meta_set_frame(dec_in_task, KEY_OUTPUT_FRAME, dec_out_frame);
    if (mpi->enqueue(dec_ctx, MPP_PORT_INPUT, dec_in_task) != MPP_OK) { printf("[dec] enqueue in FAIL\n"); return -1; }
    dec_in_task = NULL;
    if (mpi->poll(dec_ctx, MPP_PORT_OUTPUT, MPP_POLL_BLOCK) != MPP_OK) { printf("[dec] poll out FAIL\n"); return -1; }
    if (mpi->dequeue(dec_ctx, MPP_PORT_OUTPUT, &dec_out_task) != MPP_OK) { printf("[dec] dequeue out FAIL\n"); return -1; }
    if (mpp_task_meta_get_frame(dec_out_task, KEY_OUTPUT_FRAME, &dec_frame) != MPP_OK) { printf("[dec] get frame FAIL\n"); return -1; }
    ret = MPP_OK;
    if (dec_frame && mpp_frame_get_errinfo(dec_frame)) {
        printf("[dec] frame errinfo=%u\n", mpp_frame_get_errinfo(dec_frame));
        ret = MPP_NOK;
    }
    if (mpi->enqueue(dec_ctx, MPP_PORT_OUTPUT, dec_out_task) != MPP_OK) { printf("[dec] enqueue out FAIL\n"); return -1; }
    dec_out_task = NULL;
    if (ret != MPP_OK) return -1;
    printf("[dec] ok: %ux%u fmt=0x%x hor=%u ver=%u  out_fd=%d\n",
           mpp_frame_get_width(dec_frame), mpp_frame_get_height(dec_frame),
           (unsigned)mpp_frame_get_fmt(dec_frame),
           mpp_frame_get_hor_stride(dec_frame), mpp_frame_get_ver_stride(dec_frame),
           mpp_buffer_get_fd(mpp_frame_get_buffer(dec_frame)));
    return 0;
}

/* ========== 2) RGA: NV16->NV12 + 4 段 RGBA->NV12 blit 空心红框 ========== */
/*
 * 颜色值 = 目标 NV12 的 (B=V, G=Y, R=U) 字节序。本板 2 端口 RGBA->NV12 blit
 *   是逐字节直通(非 RGB->YUV CSC, 已用 5 点标定验证):
 *   真红 NV12 (Y=76,U=86,V=255) -> word = 0xFF<<24 | U<<16 | Y<<8 | V = 0xFF564CFF
 *   c_RkRgaColorFill / 0xFFFF0000 在本 librga 上无法表达真色(只能出灰/青), 不可用。
 */
#define TRUE_RED_NV12 0xFF564CFF
static int draw_strip(int nv12_fd, void *nv12_ptr, int fw, int fh,
                      int ox, int oy, int ew, int eh, uint32_t color) {
    bo_t s = {0};
    if (c_RkRgaGetAllocBuffer(&s, ew, eh, 32) != 0) return -1;
    c_RkRgaGetMmap(&s);
    int sfd = -1; c_RkRgaGetBufferFd(&s, &sfd);
    if (!s.ptr) { c_RkRgaFree(&s); return -1; }
    uint32_t *px = (uint32_t *)s.ptr;
    for (int i = 0; i < ew * eh; i++) px[i] = color;
    __clear_cache(s.ptr, (char *)s.ptr + s.size);
    rga_info_t si = {0}, di = {0};
    si.fd = sfd; si.virAddr = s.ptr; si.mmuFlag = 1;
    si.format = RK_FORMAT_RGBA_8888;
    rga_set_rect(&si.rect, 0, 0, ew, eh, ew, eh, RK_FORMAT_RGBA_8888);
    di.fd = nv12_fd; di.virAddr = nv12_ptr; di.mmuFlag = 1;
    di.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&di.rect, ox, oy, ew, eh, fw, fh, RK_FORMAT_YCbCr_420_SP);
    int r = c_RkRgaBlit(&si, &di, NULL);
    c_RkRgaUnmap(&s); c_RkRgaFree(&s);
    return r;
}

static int rga_convert_and_drawbox(void) {
    int ret;
    if (c_RkRgaGetAllocBuffer(&nv12_bo, IMAGE_WIDTH, IMAGE_HEIGHT, 12) != 0) {
        printf("[rga] nv12 alloc FAIL\n"); return -1;
    }
    c_RkRgaGetMmap(&nv12_bo);
    c_RkRgaGetBufferFd(&nv12_bo, &nv12_dma_fd);
    printf("[rga] nv12 bo: fd=%d dma_fd=%d size=%zu ptr=%p\n",
           nv12_bo.fd, nv12_dma_fd, nv12_bo.size, nv12_bo.ptr);
    if (nv12_dma_fd < 0 || !nv12_bo.ptr) return -1;

    MppBuffer mb = mpp_frame_get_buffer(dec_frame);
    int src_fd = mpp_buffer_get_fd(mb);
    printf("[rga] src(MPP NV16) fd=%d\n", src_fd);

    double t0 = now_ms();
    rga_info_t src = {0}, dst = {0};
    src.fd = src_fd;
    src.mmuFlag = 1;
    src.format = RK_FORMAT_YCbCr_422_SP;
    rga_set_rect(&src.rect, 0, 0, IMAGE_WIDTH, IMAGE_HEIGHT, IMAGE_WIDTH, IMAGE_HEIGHT, RK_FORMAT_YCbCr_422_SP);
    dst.fd = nv12_dma_fd;
    dst.mmuFlag = 1;
    dst.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&dst.rect, 0, 0, IMAGE_WIDTH, IMAGE_HEIGHT, IMAGE_WIDTH, IMAGE_HEIGHT, RK_FORMAT_YCbCr_420_SP);
    ret = c_RkRgaBlit(&src, &dst, NULL);
    if (ret != 0) { printf("[rga] blit NV16->NV12 FAIL ret=%d\n", ret); return -1; }
    printf("[rga] blit NV16->NV12 ok (%.2f ms)\n", now_ms() - t0);

    /* 4 段 fill 空心框 (6 条边按 4 段: 上/下/左/右) */
    t0 = now_ms();
    /* 4 段 RGBA->NV12 blit 空心真红框 (top/bottom 宽 BOX_W 高 BOX_T; left/right 宽 BOX_T 高 BOX_H) */
    int r1 = draw_strip(nv12_dma_fd, nv12_bo.ptr, IMAGE_WIDTH, IMAGE_HEIGHT,
                        BOX_X, BOX_Y,        BOX_W, BOX_T, TRUE_RED_NV12);
    int r2 = draw_strip(nv12_dma_fd, nv12_bo.ptr, IMAGE_WIDTH, IMAGE_HEIGHT,
                        BOX_X, BOX_Y+BOX_H-BOX_T, BOX_W, BOX_T, TRUE_RED_NV12);
    int r3 = draw_strip(nv12_dma_fd, nv12_bo.ptr, IMAGE_WIDTH, IMAGE_HEIGHT,
                        BOX_X, BOX_Y,        BOX_T, BOX_H, TRUE_RED_NV12);
    int r4 = draw_strip(nv12_dma_fd, nv12_bo.ptr, IMAGE_WIDTH, IMAGE_HEIGHT,
                        BOX_X+BOX_W-BOX_T, BOX_Y, BOX_T, BOX_H, TRUE_RED_NV12);
    __clear_cache(nv12_bo.ptr, (char *)nv12_bo.ptr + nv12_bo.size);
    if (r1 || r2 || r3 || r4) {
        printf("[rga] box draw FAIL r1=%d r2=%d r3=%d r4=%d\n", r1, r2, r3, r4);
        return -1;
    }
    printf("[rga] 4-seg RGBA->NV12 box ok (%.2f ms, box %d,%d %dx%d t=%d RED=0x%08x)\n",
           now_ms() - t0, BOX_X, BOX_Y, BOX_W, BOX_H, BOX_T, TRUE_RED_NV12);
    return 0;
}
/* ========== 3) MPP H.264 编码 ========== */

static MppBufferGroup enc2_grp = NULL;

static MPP_RET enc_setup(MppCtx *ctx, MppApi **mpi) {
    if (mpp_create(ctx, mpi) != MPP_OK) return MPP_NOK;
    /* 阻塞式取包 (mpi_enc_test 同款, 必须在 mpp_init 前) */
    MppPollType timeout = MPP_POLL_BLOCK;
    (*mpi)->control(*ctx, MPP_SET_OUTPUT_TIMEOUT, &timeout);
    if (mpp_init(*ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC) != MPP_OK) return MPP_NOK;
    MppEncCfg cfg;
    mpp_enc_cfg_init(&cfg);
    set32(cfg, "codec:type", MPP_VIDEO_CodingAVC);
    set32(cfg, "prep:width", IMAGE_WIDTH);
    set32(cfg, "prep:height", IMAGE_HEIGHT);
    set32(cfg, "prep:hor_stride", IMAGE_WIDTH);
    set32(cfg, "prep:ver_stride", IMAGE_HEIGHT);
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
    if ((*mpi)->control(*ctx, MPP_ENC_SET_CFG, cfg) != MPP_OK) return MPP_NOK;
    printf("[enc] SET_CFG ok\n");
    return MPP_OK;
}

/* mode 1: RGA fd 经 mpp_buffer_import(EXT_DMA) 直接作为编码输入（零拷贝）
 * mode 2: 进程内 DRM 缓冲 + 从 RGA 缓冲 memcpy 一次（对照/兜底路径） */
static int enc_run(const char *out, int nframes, int mode) {
    MppCtx ctx; MppApi *mpi;
    if (enc_setup(&ctx, &mpi) != MPP_OK) return -1;
    MppBuffer buf = NULL;
    /* 编码输出 packet 必须有 buffer 承载（对齐 mpi_enc_test 的做法；
     * 裸 mpp_packet_init(NULL,0) 会触发 check_is_mpp_packet 失败刷屏） */
    if (!enc2_grp &&
        mpp_buffer_group_get_internal(&enc2_grp,
            MPP_BUFFER_TYPE_DRM | MPP_BUFFER_FLAGS_CACHABLE) != MPP_OK) {
        printf("[enc] pkt group FAIL\n"); mpp_destroy(ctx); return -1;
    }
    MppBuffer pkt_buf = NULL;
    if (mpp_buffer_get(enc2_grp, &pkt_buf, (size_t)IMAGE_WIDTH * IMAGE_HEIGHT / 2 + 65536) != MPP_OK) {
        printf("[enc] pkt_buf FAIL\n"); mpp_destroy(ctx); return -1;
    }
    if (mode == 1) {
        MppBufferInfo info;
        memset(&info, 0, sizeof(info));
        info.type = MPP_BUFFER_TYPE_EXT_DMA;
        info.fd = nv12_dma_fd;
        info.size = nv12_bo.size;
        if (mpp_buffer_import(&buf, &info) != MPP_OK || !buf) {
            printf("[enc E1] mpp_buffer_import(EXT_DMA, rga_fd=%d) FAIL\n", nv12_dma_fd);
            mpp_destroy(ctx);
            return -1;
        }
        printf("[enc E1] import ok: ptr=%p fd=%d size=%zu (零拷贝自 RGA 缓冲)\n",
               mpp_buffer_get_ptr(buf), mpp_buffer_get_fd(buf), mpp_buffer_get_size(buf));
    } else {
        /* 复用函数开头创建的 enc2_grp */
        size_t alloc = MPP_ALIGN(IMAGE_WIDTH, 64) * MPP_ALIGN(IMAGE_HEIGHT, 64) * 3 / 2;
        if (mpp_buffer_get(enc2_grp, &buf, alloc) != MPP_OK || !buf) {
            printf("[enc E2] mpp_buffer_get FAIL\n");
            mpp_destroy(ctx);
            return -1;
        }
        void *p = mpp_buffer_get_ptr(buf);
        if (p) {
            __clear_cache(nv12_bo.ptr, (char *)nv12_bo.ptr + nv12_bo.size);
            memcpy(p, nv12_bo.ptr, nv12_bo.size);
            __clear_cache(p, (char *)p + nv12_bo.size);
        }
        printf("[enc E2] in-proc DRM buffer fd=%d size=%zu; 已拷入画框 NV12\n",
               mpp_buffer_get_fd(buf), mpp_buffer_get_size(buf));
    }
    MppFrame frame = NULL;
    mpp_frame_init(&frame);
    mpp_frame_set_fmt(frame, MPP_FMT_YUV420SP);
    mpp_frame_set_width(frame, IMAGE_WIDTH);
    mpp_frame_set_height(frame, IMAGE_HEIGHT);
    mpp_frame_set_hor_stride(frame, IMAGE_WIDTH);
    mpp_frame_set_ver_stride(frame, IMAGE_HEIGHT);
    FILE *fo = fopen(out, "wb");
    if (!fo) { perror(out); return -1; }
    int pkts = 0, bytes = 0, ret = MPP_OK;

    /* SPS/PPS: 编码器启动后、编码循环前取一次 (mpi_enc_test 1.4.0 同款, packet 按值传) */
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
                printf("[enc mode=%d] hdr %zu bytes SPS/PPS\n", mode, hlen);
            }
        } else {
            printf("[enc mode=%d] GET_HDR_SYNC ret 0x%x\n", mode, (unsigned)ret);
        }
        if (hd) mpp_packet_deinit(&hd);
    }

    double t0 = now_ms();
    int pkt_eos = 0;
    for (int n = 0; n < nframes && !pkt_eos; n++) {
        mpp_frame_set_pts(frame, n);
        mpp_frame_set_eos(frame, n == nframes - 1 ? 1 : 0);
        mpp_frame_set_buffer(frame, buf);
        ret = mpi->encode_put_frame(ctx, frame);
        if (ret) { printf("[enc mode=%d] put_frame %d FAIL 0x%x\n", mode, n, (unsigned)ret); break; }

        /* 每帧一个 packet, 生命周期=本帧 (mpi_enc_test 1.4.0 同款)
         * 注意 encode_get_packet 第二参是 MppPacket* — 传错会永久阻塞 */
        MppPacket packet = NULL;
        mpp_packet_init_with_buffer(&packet, pkt_buf);
        mpp_packet_set_length(packet, 0);
        int eoi = 1;
        do {
            ret = mpi->encode_get_packet(ctx, &packet);
            if (ret) { printf("[enc mode=%d] get_packet frame %d ret 0x%x\n", mode, n, (unsigned)ret); break; }
            if (!packet) break;
            void *pptr = mpp_packet_get_pos(packet);
            size_t plen = mpp_packet_get_length(packet);
            if (pptr && plen > 0) {
                fwrite(pptr, 1, plen, fo);
                bytes += (int)plen;
                pkts++;
                if (n < 3 || n % 10 == 0)
                    printf("[enc mode=%d] frame %2d size %zu\n", mode, n, plen);
            }
            pkt_eos = mpp_packet_get_eos(packet);
            mpp_packet_deinit(&packet);
        } while (!eoi);
    }
    fflush(fo);
    double ms = now_ms() - t0;
    fclose(fo);
    printf("[enc mode=%d] pkts=%d bytes=%d elapsed=%.1fms (~%.1f fps) -> %s\n",
           mode, pkts, bytes, ms, nframes * 1000.0 / ms,
           (pkts > 0 && bytes > 1000) ? "PASS" : "FAIL");
    mpp_frame_deinit(&frame);
    if (buf) mpp_buffer_put(buf);
    mpp_buffer_put(pkt_buf);
    mpp_destroy(ctx);
    return (pkts > 0 && bytes > 1000) ? 0 : -1;
}
/* ---------- main ---------- */

int main(int argc, char **argv) {
    const char *jpg = argc > 1 ? argv[1] : "/tmp/rgb_1024x768.jpg";
    const char *out_e1 = argc > 2 ? argv[2] : "/tmp/_pipe_e1.264";
    const char *out_e2 = argc > 3 ? argv[3] : "/tmp/_pipe_e2.264";
    int nframes = argc > 4 ? atoi(argv[4]) : 30;
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("========================================\n");
    printf("HW pipeline: MPP decode -> RGA NV16->NV12 -> RGA box -> MPP H.264\n");
    printf("========================================\n");
    if (c_RkRgaInit() != 0) { printf("[rga] init FAIL\n"); return 1; }
    unsigned char *jpeg = NULL; size_t jpeg_sz = 0;
    if (read_file(jpg, &jpeg, &jpeg_sz) < 0) return 1;
    int rc = 1;
    if (dec_init() < 0) goto done;
    double t_dec0 = now_ms();
    if (dec_run(jpeg, jpeg_sz) < 0) goto done;
    printf("[dec] elapsed %.2f ms\n", now_ms() - t_dec0);
    if (rga_convert_and_drawbox() < 0) goto done;
    int e1 = enc_run(out_e1, nframes, 1);
    int e2 = enc_run(out_e2, nframes, 2);
    rc = (e1 == 0) ? 0 : 1;
    printf("\n=== RESULT ===\n");
    printf("E1 (RGA fd zero-copy into MPP H.264): %s\n", e1 == 0 ? "PASS" : "FAIL");
    printf("E2 (in-proc DRM buffer control): %s\n", e2 == 0 ? "PASS" : "FAIL");
    if (e1 == 0)
        printf("PRODUCTION: RGA box -> fd direct to MPP encode, no full-frame CPU copy\n");
    else if (e2 == 0)
        printf("PRODUCTION: encoder OK but zero-copy import fails, need one buffer move before encode\n");
    else
        printf("PRODUCTION: both encode/import failed, see logs\n");
done:
    if (nv12_bo.ptr) c_RkRgaUnmap(&nv12_bo);
    if (nv12_bo.fd >= 0) c_RkRgaFree(&nv12_bo);
    if (nv12_dma_fd >= 0) close(nv12_dma_fd);
    if (dec_frame == dec_out_frame) dec_frame = NULL;
    if (dec_frame) mpp_frame_deinit(&dec_frame);
    if (dec_out_frame) mpp_frame_deinit(&dec_out_frame);
    if (dec_packet) mpp_packet_deinit(&dec_packet);
    if (dec_in_buf) mpp_buffer_put(dec_in_buf);
    if (dec_out_buf) mpp_buffer_put(dec_out_buf);
    if (dec_grp) mpp_buffer_group_put(dec_grp);
    if (dec_ctx) mpp_destroy(dec_ctx);
    if (enc2_grp) mpp_buffer_group_put(enc2_grp);
    c_RkRgaDeInit();
    free(jpeg);
    return rc;
}
