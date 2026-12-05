/*
 * petrel-pipe — 单路硬件视频管线守护进程（P1：V4L2 采集 + UDS stats）
 *
 * 目标全硬件链（已在 hwtest 实证，见 HARDWARE_COMPATIBILITY.md §14）：
 *   V4L2 MJPG 1024x768@30（by-id）
 *     -> MPP MJPEG 硬解码 (NV16, DRM fd)      [P3]
 *     -> RGA NV16->NV12 (blit, fd)            [P3]
 *     -> RGA 4 段 RGBA->NV12 画框（绿 0xFF2C9615，框带 TTL）[P3]
 *     -> MPP H.264 硬编（E1 零拷贝 import RGA fd）[P3]
 *     -> ffmpeg -c:v copy 封装 MP4             [P3]
 *
 * P1 范围（A01/A02/A03）：
 *   - by-id 设备发现 + 能力探测（格式/分辨率/帧率白名单）
 *   - V4L2 MJPG MMAP 采集 + 帧率/丢帧/断连统计（UDS stats 暴露）
 *   - 断连重连（DQBUF 硬错误 或 无帧看门狗 → close/reopen，间隔可配）
 *   - USB 带宽检查输出
 *   - 单进程单通道（systemd 起 2 个实例，互不干扰）
 *   - 帧留内存环形缓冲，不落盘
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

static void usage(const char *p) {
    fprintf(stderr,
        "usage: %s --cam <rgb|nir> --config <path>\n"
        "  --cam     camera id (rgb|nir)\n"
        "  --config  config file (config.local.yaml)\n"
        "  --probe-only   只做能力探测+USB 带宽报告后退出（A 验收辅助）\n"
        "  --help    this text\n", p);
}

int main(int argc, char **argv) {
    const char *cam = NULL, *cfg_path = NULL;
    int probe_only = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--cam") == 0 && i + 1 < argc)        cam = argv[++i];
        else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) cfg_path = argv[++i];
        else if (strcmp(argv[i], "--probe-only") == 0)            probe_only = 1;
        else if (strcmp(argv[i], "--help") == 0) { usage(argv[0]); return 0; }
        else { fprintf(stderr, "%s: unknown arg '%s'\n", APP, argv[i]); usage(argv[0]); return 2; }
    }
    if (!cam || (strcmp(cam, "rgb") != 0 && strcmp(cam, "nir") != 0)) {
        fprintf(stderr, "%s: --cam must be 'rgb' or 'nir'\n", APP);
        usage(argv[0]); return 2;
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

    uint32_t width  = (uint32_t)cconfig_geti(cfg, "capture.width", 1024);
    uint32_t height = (uint32_t)cconfig_geti(cfg, "capture.height", 768);
    uint32_t fps    = (uint32_t)cconfig_geti(cfg, "capture.fps", 30);
    int      nbuf   = (int)cconfig_geti(cfg, "capture.frame_queue", 8);
    long     recon_ms = cconfig_geti(cfg, "capture.reconnect_interval_sec", 2) * 1000;
    long     watchdog_s = cconfig_geti(cfg, "capture.watchdog_sec", 5);
    if (nbuf < 2) nbuf = 2;
    if (nbuf > V4L2_MAX_BUFS) nbuf = V4L2_MAX_BUFS;

    v4l2_cap_t cap; memset(&cap, 0, sizeof cap);
    cap.fd = -1;
    snprintf(cap.devpath, sizeof cap.devpath, "%s", devpath);
    cap.width = width; cap.height = height; cap.fps = fps;
    cap.nbuf = nbuf;
    cap.watchdog_ms = (int)(watchdog_s > 0 ? watchdog_s : 5) * 1000;

    log_line(cam, "petrel-pipe starting cam=%s dev=%s %ux%u@%u nbuf=%d watchdog=%dms recon=%ldms",
             cam, devpath, width, height, fps, nbuf, (int)cap.watchdog_ms, recon_ms);

    /* --- 能力探测 + USB 带宽（启动时 + probe-only） --- */
    char detail[256] = {0}, bw[1024] = {0};
    int prc = v4l2_probe(devpath, width, height, fps, detail, sizeof detail);
    v4l2_usb_bw_report(devpath, bw, sizeof bw);
    log_line(cam, "probe: rc=%d %s", prc, detail);
    if (bw[0]) log_line(cam, "usb_bw:\n%s", bw);
    if (probe_only) { int rc = (prc == 0 ? 0 : 1); cconfig_free(cfg); return rc; }

    if (prc != 0) {
        log_line(cam, "probe failed at startup (device may be unplugged); will keep retrying open");
    }

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);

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
            if (due && v4l2_cap_open(&cap) == 0) {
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
                if (uds_server_handle(uds, &cap, cam, recon_ms, cfg) < 0)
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

        /* 视频 fd 可读 → 尽量清空 DQBUF（一次 burst） */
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
            if (uds_server_handle(uds, &cap, cam, recon_ms, cfg) < 0) {
                log_line(cam, "uds: protocol error, client dropped");
            }
        }
    }

    log_line(cam, "shutting down: frames=%llu dropped=%llu reconnects=%llu errors=%llu",
             (unsigned long long)cap.frames_captured, (unsigned long long)cap.frames_dropped,
             (unsigned long long)cap.reconnects, (unsigned long long)cap.errors);
    v4l2_cap_close(&cap);
    if (uds) uds_server_stop(uds);
    cconfig_free(cfg);
    return 0;
}
