/*
 * hwpipe_live_probe.c -- P3 全链路隔离验证：MJPG 帧序列 -> MPP 解码 ->
 *   RGA NV16->NV12 -> RGA 绿框(动态 box + TTL) -> MPP H.264 E1 零拷贝 -> .264
 *
 * 与 hwpipe_probe.c（单张静态 jpg，固定红框）不同，本探针模拟"活帧"生产路径：
 *   - 输入 = N 个连续 MJPG 帧（真实摄像头帧序列）
 *   - 框 = 命令行给的动态框（模拟 detector set_boxes，每帧可换 + TTL 过期清除）
 *   - 全程每帧一条 RGA blit + 编码，测 30 帧吞吐与零拷贝
 *
 * 编译: gcc -O2 -o hwpipe_live_probe hwpipe_live_probe.c \
 *         -I/usr/include/rockchip -I/usr/include/rga -lrockchip_mpp -lrga
 * 用法: ./hwpipe_live_probe <mjpg_dir> <out.264> [nframes] [box_csv]
 *   box_csv: "x,y,w,h; ..." 每帧一个（不足循环）；"none"=不画框
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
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
#include <rockchip/rk_venc_cmd.h>
#include <rockchip/rk_venc_rc.h>
#include <rockchip/rk_venc_cfg.h>
#include <rga/RgaApi.h>

#define W 1024
#define H 768
#define GREEN 0xFF2C9615   /* NV12 真绿（RGA 逐字节直通 word: B=V=21 G=Y=150 R=U=44） */
#define DECFMT MPP_FMT_YUV422SP
#define BOX_T 4

static MppCtx dec_ctx = NULL;
static MppApi *mpi_dec = NULL;
static MppBufferGroup dec_grp = NULL;
static MppFrame dec_out_frame = NULL;
static MppFrame dec_frame = NULL;

static bo_t nv12_bo = { .fd = -1 };
static int nv12_dma_fd = -1;
static MppBuffer enc_buf = NULL;
static MppCtx enc_ctx = NULL;
static MppApi *mpi_enc = NULL;
static MppBufferGroup enc_grp = NULL;
static MppFrame enc_frame = NULL;

static double now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static MPP_RET set32(MppEncCfg c, const char *k, RK_S32 v) {
    MPP_RET r = mpp_enc_cfg_set_s32(c, k, v);
    if (r != MPP_OK) fprintf(stderr, "  [warn] %s=%d fail 0x%x\n", k, v, (unsigned)r);
    return r;
}

/* ---------- 解码 ---------- */
static int dec_init(void) {
    if (mpp_create(&dec_ctx, &mpi_dec) != MPP_OK) return -1;
    if (mpp_init(dec_ctx, MPP_CTX_DEC, MPP_VIDEO_CodingMJPEG) != MPP_OK) return -1;
    MppFrameFormat fmt = DECFMT;
    if (mpi_dec->control(dec_ctx, MPP_DEC_SET_OUTPUT_FORMAT, &fmt) != MPP_OK) return -1;
    if (mpp_buffer_group_get_internal(&dec_grp, MPP_BUFFER_TYPE_DRM) != MPP_OK) return -1;
    printf("[dec] init ok (MJPEG -> NV16 DRM)\n");
    return 0;
}

/* 解码一个 MJPG 文件 -> dec_frame（NV16, DRM fd）。
 * 输出 buffer 生命周期 = 直到下一次 dec_run_file 调用（调用方须在两次调用之间
 * 用完 dec_frame 的数据，如 RGA 转换）。 */
static MppBuffer held_out_buf = NULL;

static int dec_run_file(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) { perror(path); return -1; }
    fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
    unsigned char *jpg = malloc(n);
    if (fread(jpg, 1, n, fp) != (size_t)n) { fclose(fp); free(jpg); return -1; }
    fclose(fp);

    /* 上一帧输出 buffer：调用方已消费完，现在归还 */
    if (held_out_buf) { mpp_buffer_put(held_out_buf); held_out_buf = NULL; }

    MppBuffer in_buf = NULL, out_buf = NULL;
    MppPacket packet = NULL;
    MppTask in_task = NULL, out_task = NULL;
    if (mpp_buffer_get(dec_grp, &in_buf, n) != MPP_OK) { free(jpg); return -1; }
    memcpy(mpp_buffer_get_ptr(in_buf), jpg, n); free(jpg);
    if (mpp_buffer_get(dec_grp, &out_buf, (size_t)W * H * 4) != MPP_OK) {
        mpp_buffer_put(in_buf); return -1; }

    if (mpp_packet_init_with_buffer(&packet, in_buf) != MPP_OK) goto fail;
    mpp_packet_set_pos(packet, mpp_buffer_get_ptr(in_buf));
    mpp_packet_set_length(packet, n);
    mpp_packet_set_eos(packet);

    if (!dec_out_frame) {
        if (mpp_frame_init(&dec_out_frame) != MPP_OK) goto fail;
        mpp_frame_set_width(dec_out_frame, W);
        mpp_frame_set_height(dec_out_frame, H);
        mpp_frame_set_hor_stride(dec_out_frame, W);
        mpp_frame_set_ver_stride(dec_out_frame, H);
        mpp_frame_set_fmt(dec_out_frame, DECFMT);
    }
    mpp_frame_set_buf_size(dec_out_frame, (size_t)W * H * 4);
    mpp_frame_set_buffer(dec_out_frame, out_buf);

    if (mpi_dec->poll(dec_ctx, MPP_PORT_INPUT, MPP_POLL_BLOCK) != MPP_OK) goto fail;
    if (mpi_dec->dequeue(dec_ctx, MPP_PORT_INPUT, &in_task) != MPP_OK) goto fail;
    mpp_task_meta_set_packet(in_task, KEY_INPUT_PACKET, packet);
    mpp_task_meta_set_frame(in_task, KEY_OUTPUT_FRAME, dec_out_frame);
    if (mpi_dec->enqueue(dec_ctx, MPP_PORT_INPUT, in_task) != MPP_OK) goto fail;
    in_task = NULL;
    if (mpi_dec->poll(dec_ctx, MPP_PORT_OUTPUT, MPP_POLL_BLOCK) != MPP_OK) goto fail;
    if (mpi_dec->dequeue(dec_ctx, MPP_PORT_OUTPUT, &out_task) != MPP_OK) goto fail;
    if (mpp_task_meta_get_frame(out_task, KEY_OUTPUT_FRAME, &dec_frame) != MPP_OK) goto fail;
    if (dec_frame && mpp_frame_get_errinfo(dec_frame)) {
        fprintf(stderr, "[dec] errinfo=%u %s\n", mpp_frame_get_errinfo(dec_frame), path);
        mpi_dec->enqueue(dec_ctx, MPP_PORT_OUTPUT, out_task); out_task = NULL;
        goto fail;
    }
    if (mpi_dec->enqueue(dec_ctx, MPP_PORT_OUTPUT, out_task) != MPP_OK) goto fail;
    out_task = NULL;
    /* 输出 buffer 延迟一帧归还（调用方要在本帧内用完 dec_frame 数据） */
    mpp_buffer_put(in_buf);
    held_out_buf = out_buf;          /* 下一帧 dec_run_file 开头归还 */
    mpp_packet_deinit(&packet);
    return 0;
fail:
    if (in_task) mpi_dec->enqueue(dec_ctx, MPP_PORT_INPUT, in_task);
    if (out_task) mpi_dec->enqueue(dec_ctx, MPP_PORT_OUTPUT, out_task);
    mpp_buffer_put(in_buf);
    if (out_buf) mpp_buffer_put(out_buf);
    if (packet) mpp_packet_deinit(&packet);
    return -1;
}

/* ---------- RGA ---------- */
static int draw_strip(int ox, int oy, int ew, int eh, uint32_t color) {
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
    di.fd = nv12_dma_fd; di.virAddr = nv12_bo.ptr; di.mmuFlag = 1;
    di.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&di.rect, ox, oy, ew, eh, W, H, RK_FORMAT_YCbCr_420_SP);
    int r = c_RkRgaBlit(&si, &di, NULL);
    c_RkRgaUnmap(&s); c_RkRgaFree(&s);
    return r;
}

static void draw_box(int x, int y, int bw, int bh) {
    x = x < 0 ? 0 : x; y = y < 0 ? 0 : y;
    if (x + bw > W) bw = W - x;
    if (y + bh > H) bh = H - y;
    if (bw < 2 || bh < 2) return;
    (void)draw_strip(x, y, bw, BOX_T, GREEN);
    (void)draw_strip(x, y + bh - BOX_T, bw, BOX_T, GREEN);
    (void)draw_strip(x, y, BOX_T, bh, GREEN);
    (void)draw_strip(x + bw - BOX_T, y, BOX_T, bh, GREEN);
}

/* 绿色自检：NV12 角落画一小段绿条，读回像素断言 Y≈150/U≈44/V≈21。
 * NV12 chroma 为 UV 交错、行宽 W/2：U=uv[(cy*(W/2)+cx)*2], V=+1。 */
static int green_selfcheck(void) {
    const int sx = 10, sy = 10, sw = 64, sh = 8;
    if (draw_strip(sx, sy, sw, sh, GREEN) != 0) {
        fprintf(stderr, "[selfchk] blit fail\n"); return -1;
    }
    __clear_cache(nv12_bo.ptr, (char *)nv12_bo.ptr + nv12_bo.size);
    uint8_t *y  = (uint8_t *)nv12_bo.ptr;
    uint8_t *uv = y + W * H;
    const int cx = (sx + sw / 2) / 2, cy = (sy + sh / 2) / 2;
    const int k  = (cy * (W / 2) + cx) * 2;
    uint8_t yv = y[(sy + sh / 2) * W + (sx + sw / 2)];
    uint8_t u  = uv[k];
    uint8_t v  = uv[k + 1];
    printf("[selfchk] green px: Y=%d U=%d V=%d (expect ~150/44/21)\n", yv, u, v);
    if (abs((int)yv - 150) > 12 || abs((int)u - 44) > 16 || abs((int)v - 21) > 16) {
        fprintf(stderr, "[selfchk] GREEN MISMATCH\n");
        return -1;
    }
    printf("[selfchk] GREEN OK\n");
    return 0;
}

static int rga_init_nv12(void) {
    if (c_RkRgaGetAllocBuffer(&nv12_bo, W, H, 12) != 0) return -1;
    c_RkRgaGetMmap(&nv12_bo);
    c_RkRgaGetBufferFd(&nv12_bo, &nv12_dma_fd);
    if (nv12_dma_fd < 0 || !nv12_bo.ptr) return -1;
    return 0;
}

static int rga_convert_nv16_to_nv12(int src_fd) {
    rga_info_t src = {0}, dst = {0};
    src.fd = src_fd; src.mmuFlag = 1; src.format = RK_FORMAT_YCbCr_422_SP;
    rga_set_rect(&src.rect, 0, 0, W, H, W, H, RK_FORMAT_YCbCr_422_SP);
    dst.fd = nv12_dma_fd; dst.virAddr = nv12_bo.ptr; dst.mmuFlag = 1;
    dst.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&dst.rect, 0, 0, W, H, W, H, RK_FORMAT_YCbCr_420_SP);
    int r = c_RkRgaBlit(&src, &dst, NULL);
    return r == 0 ? 0 : -1;
}

/* ---------- 编码 ---------- */
static int enc_init(void) {
    if (mpp_create(&enc_ctx, &mpi_enc) != MPP_OK) return -1;
    MppPollType timeout = MPP_POLL_BLOCK;
    mpi_enc->control(enc_ctx, MPP_SET_OUTPUT_TIMEOUT, &timeout);
    if (mpp_init(enc_ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC) != MPP_OK) return -1;
    MppEncCfg cfg; mpp_enc_cfg_init(&cfg);
    set32(cfg, "codec:type", MPP_VIDEO_CodingAVC);
    set32(cfg, "prep:width", W); set32(cfg, "prep:height", H);
    set32(cfg, "prep:hor_stride", W); set32(cfg, "prep:ver_stride", H);
    set32(cfg, "prep:format", MPP_FMT_YUV420SP);
    set32(cfg, "rc:mode", MPP_ENC_RC_MODE_CBR);
    set32(cfg, "rc:fps_in_num", 30); set32(cfg, "rc:fps_in_denorm", 1);
    set32(cfg, "rc:fps_out_num", 30); set32(cfg, "rc:fps_out_denorm", 1);
    set32(cfg, "rc:bps_target", 2000000); set32(cfg, "rc:bps_max", 2500000);
    set32(cfg, "rc:bps_min", 1500000); set32(cfg, "rc:gop", 30);
    set32(cfg, "h264:profile", 100); set32(cfg, "h264:level", 40);
    set32(cfg, "h264:cabac_en", 1); set32(cfg, "h264:trans8x8", 1);
    if (mpi_enc->control(enc_ctx, MPP_ENC_SET_CFG, cfg) != MPP_OK) return -1;
    if (mpp_buffer_group_get_internal(&enc_grp, MPP_BUFFER_TYPE_DRM | MPP_BUFFER_FLAGS_CACHABLE) != MPP_OK)
        return -1;
    MppBuffer pkt_buf = NULL;
    if (mpp_buffer_get(enc_grp, &pkt_buf, (size_t)W * H / 2 + 65536) != MPP_OK) return -1;
    /* E1: RGA fd 零拷贝 import（整段运行期复用同一 import buffer） */
    MppBufferInfo info; memset(&info, 0, sizeof info);
    info.type = MPP_BUFFER_TYPE_EXT_DMA;
    info.fd = nv12_dma_fd;
    info.size = nv12_bo.size;
    if (mpp_buffer_import(&enc_buf, &info) != MPP_OK || !enc_buf) {
        fprintf(stderr, "[enc] E1 import rga_fd=%d FAIL\n", nv12_dma_fd);
        return -1;
    }
    if (mpp_frame_init(&enc_frame) != MPP_OK) return -1;
    mpp_frame_set_fmt(enc_frame, MPP_FMT_YUV420SP);
    mpp_frame_set_width(enc_frame, W); mpp_frame_set_height(enc_frame, H);
    mpp_frame_set_hor_stride(enc_frame, W); mpp_frame_set_ver_stride(enc_frame, H);
    mpp_frame_set_buffer(enc_frame, enc_buf);
    mpp_buffer_put(pkt_buf);
    printf("[enc] init ok (H.264 CBR 2Mbps, E1 zero-copy import rga_fd=%d)\n", nv12_dma_fd);
    return 0;
}

static int enc_get_hdr(FILE *fo) {
    MppPacket hd = NULL;
    MppBuffer pb = NULL;
    if (mpp_buffer_get(enc_grp, &pb, (size_t)W * H / 2 + 65536) != MPP_OK) return -1;
    mpp_packet_init_with_buffer(&hd, pb);
    mpp_packet_set_length(hd, 0);
    MPP_RET ret = mpi_enc->control(enc_ctx, MPP_ENC_GET_HDR_SYNC, hd);
    if (ret == MPP_OK && hd) {
        void *p = mpp_packet_get_pos(hd); size_t l = mpp_packet_get_length(hd);
        if (p && l) { fwrite(p, 1, l, fo); printf("[enc] SPS/PPS %zu bytes\n", l); }
    }
    mpp_packet_deinit(&hd); mpp_buffer_put(pb);
    return 0;
}

/* 编码一帧（enc_frame 已指向画好框的 NV12 RGA buffer）-> 写包到 fo。
 * 与 hwpipe_probe.c 一致的成熟模式：一次 put_frame + 恰好一次 get_packet
 * （阻塞 MPP_POLL_BLOCK 下每个输入帧对应一个输出包）。
 * 注意：不要用 while(!mpp_packet_get_eos()) 循环取包——eos 只在流结束
 * 时为真，中途会永久阻塞（P3 调试踩坑）。 */
static int enc_one(int n, int ntotal, FILE *fo) {
    mpp_frame_set_pts(enc_frame, n);
    mpp_frame_set_eos(enc_frame, n == ntotal - 1 ? 1 : 0);
    MPP_RET ret = mpi_enc->encode_put_frame(enc_ctx, enc_frame);
    if (ret) { fprintf(stderr, "[enc] put_frame %d fail 0x%x\n", n, (unsigned)ret); return -1; }
    MppBuffer pb = NULL;
    if (mpp_buffer_get(enc_grp, &pb, (size_t)W * H / 2 + 65536) != MPP_OK) return -1;
    MppPacket packet = NULL;
    mpp_packet_init_with_buffer(&packet, pb);
    mpp_packet_set_length(packet, 0);
    ret = mpi_enc->encode_get_packet(enc_ctx, &packet);   /* &packet！恰好取一次 */
    if (ret) { fprintf(stderr, "[enc] get_packet %d ret 0x%x\n", n, (unsigned)ret);
               mpp_packet_deinit(&packet); mpp_buffer_put(pb); return -1; }
    if (packet) {
        void *p = mpp_packet_get_pos(packet); size_t l = mpp_packet_get_length(packet);
        if (p && l) fwrite(p, 1, l, fo);
        mpp_packet_deinit(&packet);
    }
    mpp_buffer_put(pb);
    return 0;
}

/* ---------- main ---------- */
typedef struct { int x, y, w, h; } box_t;

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "/tmp/petrel-build/mjpg_burst";
    const char *out = argc > 2 ? argv[2] : "/tmp/petrel-build/live_probe.264";
    int nframes = argc > 3 ? atoi(argv[3]) : 30;
    const char *boxspec = argc > 4 ? argv[4] : "200,150,400,300";

    /* 解析框序列 */
    box_t boxes[64]; int nbox = 0;
    if (strcmp(boxspec, "none") != 0) {
        char *spec = strdup(boxspec);
        char *tok = strtok(spec, ";");
        while (tok && nbox < 64) {
            box_t b;
            if (sscanf(tok, "%d,%d,%d,%d", &b.x, &b.y, &b.w, &b.h) == 4) boxes[nbox++] = b;
            tok = strtok(NULL, ";");
        }
        free(spec);
    }

    /* 收集 MJPG 文件（按名排序） */
    char files[256][400]; int nfile = 0;
    DIR *dp = opendir(dir);
    if (!dp) { perror(dir); return 1; }
    struct dirent *de;
    while ((de = readdir(dp)) && nfile < 256) {
        if (de->d_name[0] == '.') continue;
        size_t l = strlen(de->d_name);
        if (l > 5 && strcmp(de->d_name + l - 5, ".mjpg") == 0)
            snprintf(files[nfile++], sizeof files[0], "%s/%s", dir, de->d_name);
    }
    closedir(dp);
    /* 简单字典序排序（f_0000 定宽，直接 strcmp） */
    for (int i = 0; i < nfile; i++)
        for (int j = i + 1; j < nfile; j++)
            if (strcmp(files[i], files[j]) > 0) { char t[400]; strcpy(t, files[i]); strcpy(files[i], files[j]); strcpy(files[j], t); }
    printf("[in] %d MJPG frames in %s (use %d)\n", nfile, dir, nframes < nfile ? nframes : nfile);
    if (nfile == 0) return 1;

    if (c_RkRgaInit() != 0) { printf("[rga] init FAIL\n"); return 1; }
    int rc = 1;
    if (dec_init() < 0) goto done;
    if (rga_init_nv12() < 0) { printf("[rga] nv12 alloc FAIL\n"); goto done; }
    if (green_selfcheck() < 0) goto done;
    if (enc_init() < 0) goto done;

    FILE *fo = fopen(out, "wb");
    if (!fo) { perror(out); goto done; }
    enc_get_hdr(fo);

    double t_dec = 0, t_rga = 0, t_enc = 0;
    int ok = 0;
    for (int n = 0; n < nframes && n < nfile; n++) {
        double t0 = now_ms();
        if (dec_run_file(files[n]) < 0) break;
        t_dec += now_ms() - t0;
        int src_fd = mpp_buffer_get_fd(mpp_frame_get_buffer(dec_frame));

        double t1 = now_ms();
        if (rga_convert_nv16_to_nv12(src_fd) < 0) break;
        if (nbox) draw_box(boxes[n % nbox].x, boxes[n % nbox].y,
                           boxes[n % nbox].w, boxes[n % nbox].h);
        __clear_cache(nv12_bo.ptr, (char *)nv12_bo.ptr + nv12_bo.size);
        t_rga += now_ms() - t1;

        double t2 = now_ms();
        if (enc_one(n, nframes, fo) < 0) break;
        t_enc += now_ms() - t2;
        ok++;
        if (n == 0 || (n + 1) % 10 == 0)
            printf("[f%02d] dec total=%.1fms rga=%.1fms enc=%.1fms\n",
                   n, t_dec, t_rga, t_enc);
    }
    fflush(fo);
    fclose(fo);
    double total = (t_dec + t_rga + t_enc);
    printf("\n=== RESULT: %d frames ===\n", ok);
    printf("decode:  %.1f ms total  (%.2f ms/frame)\n", t_dec, ok ? t_dec / ok : 0);
    printf("rga csc+box: %.1f ms total  (%.2f ms/frame)\n", t_rga, ok ? t_rga / ok : 0);
    printf("encode:  %.1f ms total  (%.2f ms/frame)\n", t_enc, ok ? t_enc / ok : 0);
    printf("total:   %.1f ms  ->  %.1f fps (3 stages, single process)\n",
           total, ok ? ok * 1000.0 / total : 0);
    rc = (ok == nframes) ? 0 : 1;
    /* R6（§14.7.2 / 计划风险表）：MPP 1.4.0 退出期 buffer 引用告警会 abort
     * (munmap_chunk，C++ 静态析构触发)。probe 只关心跑完的证据：RESULT 打印
     * 后 _exit 直接终止（不走 atexit/静态析构）。生产 daemon 长驻不热路径
     * destroy，SIGTERM 退出码语义见计划 §6。 */
    fflush(stdout);
    _exit(rc);
done:
    if (held_out_buf) mpp_buffer_put(held_out_buf);
    if (enc_frame) mpp_frame_deinit(&enc_frame);
    if (enc_buf) mpp_buffer_put(enc_buf);
    if (enc_grp) mpp_buffer_group_put(enc_grp);
    if (enc_ctx) mpp_destroy(enc_ctx);
    if (nv12_bo.ptr) c_RkRgaUnmap(&nv12_bo);
    if (nv12_bo.fd >= 0) c_RkRgaFree(&nv12_bo);
    if (dec_frame && dec_frame != dec_out_frame) mpp_frame_deinit(&dec_frame);
    if (dec_out_frame) mpp_frame_deinit(&dec_out_frame);
    if (dec_grp) mpp_buffer_group_put(dec_grp);
    if (dec_ctx) mpp_destroy(dec_ctx);
    c_RkRgaDeInit();
    return rc;
}
