/*
 * petrel-pipe — 单路硬件视频管线守护进程（P3：全硬件管线 + UDS 业务接口）
 *
 * 每路一个实例（systemd），单线程 poll 模型：
 *   V4L2 MJPG 640x480（by-id，PRD 2026-12-06 修订）
 *     -> hwpipe：MPP MJPEG 硬解 (NV16) -> RGA NV16->NV12 -> RGA 绿框
 *                -> MPP H.264 硬编（E1 零拷贝 import RGA fd）
 *     -> recorder：编码包 copy-mux 进 frag MP4（start_rec/stop_rec 控制）
 *   UDS（/run/petrel/pipe-<cam>.sock）：
 *     stats / ping / set_boxes / request_frame / start_rec / stop_rec
 *
 * P1 采集语义（断连重连/看门狗/统计）保留；帧消费经 v4l2_cap_t.frame_sink
 * 在 DQBUF 与 QBUF 之间交给 hwpipe（背压：busy>1 时跳过，V4L2 侧自然丢帧）。
 *
 * 退出语义（R6，§14.7.2）：MPP 1.4.0 静态析构会 abort；SIGTERM 收尾 =
 * 停录像（ffmpeg 正常退出落 moof）后 _exit(0)。长驻期间不 create/destroy MPP。
 */
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include "common/proto.h"
#include "cconfig.h"
#include "hwpipe.h"
#include "recorder.h"
#include "uds_server.h"
#include "v4l2_capture.h"

#define APP "petrel-pipe"

static volatile sig_atomic_t g_running = 1;
static void on_signal(int sig) { (void)sig; g_running = 0; }

static void log_line(const char *cam, const char *fmt, ...) __attribute__((format(printf,2,3)));
static char g_cam[8] = "?";
static void log_line(const char *cam, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tmv; localtime_r(&ts.tv_sec, &tmv);
    char tbuf[32];
    strftime(tbuf, sizeof tbuf, "%Y-%m-%dT%H:%M:%S", &tmv);
    fprintf(stderr, "%s.%03ld [%s] ", tbuf, (long)(ts.tv_nsec / 1e6), cam);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ---------- 帧/包回调（v4l2 钩子与 recorder 的 user 数据） ---------- */

struct sink_ctx {
    v4l2_cap_t *cap;
    hwpipe_t   *pipe;
    recorder_t *rec;
    uint64_t    feed_errors;
};

/* DQBUF->QBUF 之间：喂 hwpipe（阻塞解码一帧）。
 * 注意：data 是 V4L2 DMA 缓冲，QBUF 后立即回收；hwpipe_feed 内部 memcpy 到
 * 自己的 slot，本回调期间数据有效（契约见 v4l2_capture.h frame_sink）。 */
static void on_frame(void *user, const void *data, size_t len) {
    struct sink_ctx *sc = user;
    if (hwpipe_feed(sc->pipe, data, len) < 0)
        sc->feed_errors++;
}

static void on_packet(const uint8_t *data, size_t len, void *user) {
    struct sink_ctx *sc = user;
    recorder_feed(sc->rec, data, len);
}

static void usage(const char *p) {
    fprintf(stderr,
        "usage: %s --cam <rgb|nir> --config <path> [opts]\n"
        "  --cam     camera id (rgb|nir)\n"
        "  --config  config file (config.local.yaml)\n"
        "  --probe-only   只做能力探测+USB 带宽报告后退出（A 验收辅助）\n"
        "  --no-pipeline  禁用硬件管线（P1 行为，排障用）\n"
        "  --help    this text\n", p);
}

int main(int argc, char **argv) {
    const char *cam = NULL, *cfg_path = NULL;
    int probe_only = 0, no_pipeline = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--cam") == 0 && i + 1 < argc)        cam = argv[++i];
        else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) cfg_path = argv[++i];
        else if (strcmp(argv[i], "--probe-only") == 0)            probe_only = 1;
        else if (strcmp(argv[i], "--no-pipeline") == 0)           no_pipeline = 1;
        else if (strcmp(argv[i], "--help") == 0) { usage(argv[0]); return 0; }
        else { fprintf(stderr, "%s: unknown arg '%s'\n", APP, argv[i]); usage(argv[0]); return 2; }
    }
    if (!cam || (strcmp(cam, "rgb") != 0 && strcmp(cam, "nir") != 0)) {
        fprintf(stderr, "%s: --cam must be 'rgb' or 'nir'\n", APP);
        usage(argv[0]);
        return 2;
    }
    snprintf(g_cam, sizeof g_cam, "%s", cam);

    cconfig_t *cfg = NULL;
    if (cfg_path) {
        cfg = cconfig_load(cfg_path);
        if (!cfg) { fprintf(stderr, "%s: load config %s failed\n", APP, cfg_path); return 2; }
    }

    char devkey[64]; snprintf(devkey, sizeof devkey, "cameras.%s.v4l2_by_id", cam);
    const char *devpath = cconfig_get(cfg, devkey, NULL);
    if (!devpath || !*devpath) {
        fprintf(stderr, "%s: config missing %s\n", APP, devkey);
        cconfig_free(cfg);
        return 2;
    }

    uint32_t width  = (uint32_t)cconfig_geti(cfg, "capture.width", 640);
    uint32_t height = (uint32_t)cconfig_geti(cfg, "capture.height", 480);
    uint32_t fps    = (uint32_t)cconfig_geti(cfg, "capture.fps", 30);
    int      nbuf   = (int)cconfig_geti(cfg, "capture.frame_queue", 8);
    long     recon_ms = cconfig_geti(cfg, "capture.reconnect_interval_sec", 2) * 1000;
    long     watchdog_s = cconfig_geti(cfg, "capture.watchdog_sec", 5);
    if (nbuf < 2) nbuf = 2;
    if (nbuf > V4L2_MAX_BUFS) nbuf = V4L2_MAX_BUFS;

    /* P3 管线参数 */
    long   bitrate_kbps = cconfig_geti(cfg, "pipeline.encode.bitrate_kbps", 2000);
    uint32_t enc_fps    = (uint32_t)cconfig_geti(cfg, "pipeline.encode.fps", 30);
    long   box_color    = cconfig_geti(cfg, "pipeline.box_color_word", 0xff2c9615);
    const char *rec_root = cconfig_get(cfg, "recording.dir", "/opt/petrel/data/recordings");

    v4l2_cap_t cap; memset(&cap, 0, sizeof cap);
    cap.fd = -1;
    snprintf(cap.devpath, sizeof cap.devpath, "%s", devpath);
    snprintf(cap.cam, sizeof cap.cam, "%s", cam);
    cap.width = width; cap.height = height; cap.fps = fps;
    cap.nbuf = nbuf;
    cap.watchdog_ms = (int)(watchdog_s > 0 ? watchdog_s : 5) * 1000;

    log_line(cam, "petrel-pipe starting cam=%s dev=%s %ux%u@%u nbuf=%d watchdog=%dms recon=%ldms pipeline=%s",
             cam, devpath, width, height, fps, nbuf, (int)cap.watchdog_ms, recon_ms,
             no_pipeline ? "OFF" : "ON");

    /* --- 能力探测 + USB 带宽（启动时 + probe-only） --- */
    char detail[256] = {0}, bw[1024] = {0};
    int prc = v4l2_probe(devpath, width, height, fps, detail, sizeof detail);
    v4l2_usb_bw_report(devpath, bw, sizeof bw);
    log_line(cam, "probe: rc=%d %s", prc, detail);
    if (bw[0]) log_line(cam, "usb_bw:\n%s", bw);
    if (probe_only) { int rc = (prc == 0 ? 0 : 1); cconfig_free(cfg); return rc; }

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);

    /* --- hwpipe（全硬件管线）+ recorder --- */
    hwpipe_t *pipe = NULL;
    recorder_t rec; recorder_reset(&rec);
    struct sink_ctx sc = { &cap, NULL, &rec, 0 };
    if (!no_pipeline) {
        uint64_t yuv = 0;
        pipe = hwpipe_init((int)width, (int)height, (uint32_t)box_color,
                           (int)bitrate_kbps, (int)enc_fps, &yuv);
        if (pipe) {
            hwpipe_set_packet_cb(pipe, on_packet, &sc);
            sc.pipe = pipe;
            cap.frame_sink = on_frame;
            cap.frame_sink_user = &sc;
            uint8_t y = (uint8_t)(yuv >> 16), u = (uint8_t)(yuv >> 8), v = (uint8_t)yuv;
            log_line(cam, "hwpipe ready %ux%u green-selfchk Y=%u U=%u V=%u %s",
                     width, height, y, u, v,
                     ((y >= 138 && y <= 162) && (u >= 28 && u <= 60) && (v >= 5 && v <= 37))
                     ? "OK" : "MISMATCH(告警, 退回风险见 D5)");
        } else {
            no_pipeline = 1;
            log_line(cam, "hwpipe init FAILED -> running pipeline OFF (P1 mode)");
        }
        char cleandetail[512] = {0};
        int nc = recorder_cleanup_incomplete(rec_root, cam, cleandetail, sizeof cleandetail);
        log_line(cam, "incomplete cleanup: %s",
                 nc ? cleandetail : "(none)");
    }

    /* --- UDS --- */
    char sockpath[160];
    snprintf(sockpath, sizeof sockpath, "%s/pipe-%s.sock", PRT_SOCKET_DIR, cam);
    if (mkdir(PRT_SOCKET_DIR, 0755) != 0 && errno != EEXIST) {
        log_line(cam, "note: mkdir %s: %s", PRT_SOCKET_DIR, strerror(errno));
    }
    uds_server_t *uds = uds_server_start(sockpath);
    if (uds) log_line(cam, "uds listening on %s", sockpath);

    /* --- 主循环 --- */
    /* 退避用时间戳实现：重连等待期间 poll(uds, 1s) 保持 UDS 响应，
     * 使 stats 能区分 open/reconnecting（A02/A03 证据）。 */
    long recon_backoff_ms = 0;                    /* 0 = 立即尝试 */
    struct timespec t_next_attempt = {0, 0};
    while (g_running) {
        /* 未打开 → 按退避节奏尝试打开（含启动时设备未就绪） */
        if (cap.fd < 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            int due = (recon_backoff_ms == 0) ||
                      (now.tv_sec > t_next_attempt.tv_sec ||
                       (now.tv_sec == t_next_attempt.tv_sec && now.tv_nsec >= t_next_attempt.tv_nsec));
            if (due && v4l2_cap_open(&cap, cfg) == 0) {
                recon_backoff_ms = recon_ms;               /* 成功后下次失败从基线退避 */
                log_line(cam, "capture OPEN %ux%u@%u (reconnects=%llu)",
                         cap.width, cap.height, cap.fps, (unsigned long long)cap.reconnects);
                continue;
            }
            if (due) {
                long bo = (recon_backoff_ms == 0) ? recon_ms : recon_backoff_ms;
                struct timespec ts = { (time_t)(bo / 1000), (long)(bo % 1000) * 1000000L };
                t_next_attempt.tv_sec = now.tv_sec + ts.tv_sec;
                t_next_attempt.tv_nsec = now.tv_nsec + ts.tv_nsec;
                if (t_next_attempt.tv_nsec >= 1000000000L) {
                    t_next_attempt.tv_sec += 1; t_next_attempt.tv_nsec -= 1000000000L;
                }
                if (bo < recon_ms * 8) recon_backoff_ms = bo * 2;   /* 指数退避封顶 8x */
            }
            struct pollfd ufd = { 0, 0, 0 };
            int nf = 0;
            if (uds) { ufd.fd = uds_server_fd(uds); ufd.events = POLLIN; nf = 1; }
            if (nf == 0) {
                struct timespec ts = { 1, 0 };
                nanosleep(&ts, NULL);
                continue;
            }
            int pr = poll(&ufd, (nfds_t)nf, 1000);
            if (pr > 0 && (ufd.revents & POLLIN)) {
                if (uds_server_handle(uds, &cap, cam, recon_ms, cfg, pipe, &rec) < 0)
                    log_line(cam, "uds: protocol error, client dropped");
            }
            continue;
        }

        struct pollfd pfds[2];
        int nf = 0;
        pfds[nf].fd = cap.fd;  pfds[nf].events = POLLIN; nf++;
        if (uds) { pfds[nf].fd = uds_server_fd(uds); pfds[nf].events = POLLIN; nf++; }

        int pr = poll(pfds, (nfds_t)nf, 200);
        if (pr < 0) {
            if (errno == EINTR) continue;
            log_line(cam, "poll: %s", strerror(errno));
            break;
        }
        if (pr == 0) {
            /* 超时：看门狗检查 */
            if (v4l2_cap_watchdog(&cap)) {
                log_line(cam, "WATCHDOG: no frame for >%dms -> reconnect", cap.watchdog_ms);
                v4l2_cap_close(&cap);
                cap.reconnects++;
                continue;
            }
            continue;
        }

        /* 视频 fd 可读 → 尽量清空 DQBUF（一次 burst；frame_sink 在 dq/q 之间消费） */
        if (pfds[0].revents & POLLIN) {
            int n = 0;
            while (n < 64) {
                int r = v4l2_cap_dqbuf(&cap);
                if (r == 0) { n++; continue; }
                if (r == -1) {
                    log_line(cam, "DQBUF hard error -> reconnect (reconnects=%llu)",
                             (unsigned long long)cap.reconnects);
                    v4l2_cap_close(&cap);
                    cap.reconnects++;
                    break;
                }
                break;    /* EAGAIN */
            }
        }
        if (pfds[0].revents & (POLLERR | POLLHUP)) {
            log_line(cam, "video fd POLLERR/HUP -> reconnect");
            v4l2_cap_close(&cap);
            cap.reconnects++;
            continue;
        }

        /* UDS 请求 */
        if (uds && (pfds[1].revents & POLLIN)) {
            if (uds_server_handle(uds, &cap, cam, recon_ms, cfg, pipe, &rec) < 0) {
                log_line(cam, "uds: protocol error, client dropped");
            }
        }
    }

    /* --- 收尾：先停录像（ffmpeg 正常退出，frag moof 落盘 + rename），
     * 再 _exit(0)（跳过 MPP/RGA 静态析构——R6 abort 规避） --- */
    if (rec.active) {
        char final[400] = {0};
        recorder_stop(&rec, final, sizeof final);
        log_line(cam, "recording stopped: %s (%llu bytes)", final,
                 (unsigned long long)rec.bytes_raw);
    }
    log_line(cam, "shutting down: frames=%llu dropped=%llu reconnects=%llu errors=%llu feed_errors=%llu encoded=%llu",
             (unsigned long long)cap.frames_captured,
             (unsigned long long)cap.frames_dropped,
             (unsigned long long)cap.reconnects,
             (unsigned long long)cap.errors,
             (unsigned long long)sc.feed_errors,
             pipe ? (unsigned long long)hwpipe_frames_encoded(pipe) : 0ULL);
    fflush(stderr);
    _exit(0);
}
