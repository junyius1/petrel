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
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include "common/proto.h"
#include "cconfig.h"
#include "hwpipe.h"
#include "recorder.h"
#include "uds_server.h"
#include "v4l2_capture.h"

#define APP "petrel-pipe"

static volatile sig_atomic_t g_running = 1;
static void on_signal(int sig) { (void)sig; g_running = 0; }

/* P8 管线死亡标志（2026-12-07 长稳）：解码/编码持续失败、无有效输出时置 1。
 * 置位后 UDS STATS 标 pipeline_dead=true（故障显形），主循环收尾时退出码
 * 由 0 变 1——长稳实证该故障进程内不可自愈（解码器状态损坏、mmap 残留），
 * 进程退出由 systemd Restart=always 拉起新进程是唯一恢复手段。
 * volatile sig_atomic_t 保证看门狗线程与主线程间可见性。 */
static volatile sig_atomic_t g_pipeline_dead = 0;

/* P8 mem guard: RSS watchdog for MPP 1.4.0 per-frame leak.
 * Soak measured ~256 B/frame (19 MB/h); 24/7 -> +400 MB/day,
 * hits the 1.9 GB device ceiling in ~10 days -> OOM reboot.
 * Self-restart at a fixed ceiling returns to the ~20 MB
 * baseline; gentler than OOM. V2: upgrade MPP to fix root cause. */
static volatile sig_atomic_t g_mem_leak = 0;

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
    /* P9.6a：recorder_feed 内部持 recorder 锁（与 UDS 线程 START/STOP_REC
     * 并发安全）。本函数由主线程 hwpipe_feed 回调（hwpipe 锁**外**调用，
     * 见 hwpipe.c on_packet 注释）——主线程此刻不持 hwpipe 锁，与 recorder
     * 锁无嵌套，无死锁。 */
    recorder_feed(sc->rec, data, len);
}

/* ---------- P9.6a：UDS 服务线程（独立于主线程 feed/DQBUF） ----------
 * 原单线程 poll 模型下 UDS handle 与 hwpipe_feed 同线程执行：双路（RGB+NIR）
 * 同时以 15fps 拉 PRT_REQUEST_OVERLAY 时，handle 的 ~2ms memcpy 与 feed 的
 * RGA/编码段互相饿死 —— Probe-3 实测 RGB 8.4fps / NIR 0.5fps（远低于 15）。
 * 线程化后 UDS 拉帧不再排队等 feed，双路各可满 15fps。
 *
 * 并发契约（P9.6a 核心）：
 *   - 本线程访问 hwpipe 共享状态（set_boxes / latest_nv12 / latest_overlay
 *     / enc_hdr / stats）一律经 uds_server_handle 内部持 hwpipe_lock
 *     （锁内仅 memcpy/计数读，**无阻塞 I/O**——enc_hdr 是栈 memcpy；
 *     recorder 操作已移到 hwpipe 锁外，见 uds_server.c 头注）。
 *   - 本线程访问 recorder 走 recorder 自身锁（start/stop/feed 内部加锁）。
 *   - 本线程**不得**同时持有 hwpipe 锁与 recorder 锁（uds_server.c 已保证
 *     start_rec 先锁内取 SPS/PPS、锁外再 recorder_start）。
 *   - cap 结构体读（fd / t_v4l2_frame / t_rt_frame / 计数）对主线程写是
 *     良性竞态：最坏一次时间戳撕裂导致 rtsp 配对降一档、stats 数值跳一格，
 *     无崩溃路径（见 v4l2_capture.h 双时间戳注；t_* 是 16B 结构，非原子
 *     读在 aarch64 上为逐 8B 对齐 load，不产生野指针/越界）。
 * 退出：g_running=0 后本线程最多 200ms（poll 超时）退出；主线程收尾
 * 先 join 本线程再 hwpipe_uninit（避免 uninit 与本线程的 hwpipe 读并发）。
 */
struct uds_thread_ctx {
    uds_server_t  *uds;
    v4l2_cap_t    *cap;
    const char    *cam;
    long           recon_ms;
    const cconfig_t *cfg;
    hwpipe_t      *pipe;
    recorder_t    *rec;
};

static void *uds_thread_func(void *arg) {
    struct uds_thread_ctx *uc = (struct uds_thread_ctx *)arg;
    while (g_running) {
        struct pollfd ufd;
        ufd.fd = uds_server_fd(uc->uds);
        ufd.events = POLLIN;
        ufd.revents = 0;
        int pr = poll(&ufd, 1, 200);
        if (pr < 0) {
            if (errno == EINTR) continue;
            log_line(uc->cam, "uds thread: poll %s", strerror(errno));
            break;
        }
        if (pr > 0 && (ufd.revents & POLLIN)) {
            if (uds_server_handle(uc->uds, uc->cap, uc->cam, uc->recon_ms,
                                  uc->cfg, uc->pipe, uc->rec,
                                  (int)g_pipeline_dead) < 0)
                log_line(uc->cam, "uds thread: protocol error, client dropped");
        }
    }
    return NULL;
}

/* ---------- P8 管线死亡看门狗（2026-12-07 长稳缺陷 2 修复） ----------
 * 长稳实证：RGB MJPG 解码器损坏后 captured 照涨、编码归零、旧统计全绿，
 * 录像链路静默死亡 10 小时无人知晓。判据（满足其一即判死）：
 *   a) 连续 hwpipe_feed 失败 >= 3000 次（解码持续错误且无任何产出）；
 *   b) 曾出过包但距上次编码出包 > 30s（编码链路停摆）。
 * 从未出过包时不判死（初始化/首包阶段；首包后本判据天然激活）。
 * 判死前置：相机正在供帧（最近帧年龄 < 3x watchdog）——断连/重连期间
 * 编码器合法停摆，不判死（避免与 v4l2 重连机制互相干扰）。
 * 判死动作：置 g_pipeline_dead（STATS 显形）+ 日志 + g_running=0
 * （走正常收尾：停录像落盘 + _exit(1)，systemd 自动重启）。每 5s 检查。 */
/* own VmRSS in kB; -1 on failure. */
static long self_rss_kb(void) {
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256];
    long kb = -1;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "VmRSS:", 6) == 0) {
            kb = atol(line + 6);
            break;
        }
    }
    fclose(f);
    return kb;
}

/* mem ceiling: 300 MB (see deadwatch comment). */
#define MEM_LIMIT_KB (300L * 1024L)

static void *deadwatch_thread(void *arg) {
    struct sink_ctx *sc = (struct sink_ctx *)arg;
    hwpipe_t *pipe = sc->pipe;
    const uint64_t fail_thresh = 3000;
    const long enc_stall_ms = 30 * 1000;
    while (g_running) {
        sleep(5);
        if (!g_running || !pipe) break;
        if (hwpipe_frames_encoded(pipe) == 0)
            continue;     /* 尚未出过包：初始化/首包阶段，不判死 */
        /* 相机供帧判定：最近帧年龄 < 3x watchdog 视为"相机正在供帧"。
         * 断连/重连期间（编码器合法停摆、无新帧）不判死——那由 v4l2
         * 看门狗+重连机制处理；只有"相机在供帧但管线没产出"才是真故障。 */
        long cap_age = v4l2_cap_last_frame_age_ms(sc->cap);
        long cap_live_ms = (long)sc->cap->watchdog_ms * 3;
        int camera_live = (cap_age >= 0) && (cap_age <= cap_live_ms);
        uint64_t ff = hwpipe_feed_consec_fail(pipe);
        uint64_t age_ms = 0;
        {
            struct timespec mts;
            clock_gettime(CLOCK_MONOTONIC, &mts);
            uint64_t mnow = (uint64_t)(mts.tv_sec * 1000 + mts.tv_nsec / 1e6);
            uint64_t last = hwpipe_last_encode_ms(pipe);
            if (last && mnow > last)
                age_ms = mnow - last;
        }
        if (camera_live && ff >= fail_thresh) {
            log_line(g_cam, "PIPELINE DEAD: consecutive feed failures=%llu"
                     " -> exiting(1) for supervisor restart",
                     (unsigned long long)ff);
            g_pipeline_dead = 1;
            g_running = 0;
            break;
        }
        if (camera_live && age_ms > (uint64_t)enc_stall_ms) {
            log_line(g_cam, "PIPELINE DEAD: no encoded packet for %llu ms"
                     " -> exiting(1) for supervisor restart",
                     (unsigned long long)age_ms);
            g_pipeline_dead = 1;
            g_running = 0;
            break;
        }
        /* mem ceiling: MPP vendor per-frame leak is not fixable in
         * user space; self-restart keeps RSS near baseline. Only
         * checks after first packet (steady state). */
        {
            long rss = self_rss_kb();
            if (rss > MEM_LIMIT_KB) {
                log_line(g_cam, "MEM LEAK GUARD: RSS=%ld kB > %ld kB"
                         " (MPP per-frame leak) -> exiting(1) for restart",
                         rss, (long)MEM_LIMIT_KB);
                g_mem_leak = 1;
                g_running = 0;
                break;
            }
        }
    }
    return NULL;
}

/* UVC 僵尸看门狗（2026-12-28 事故）：EP17 UVC 可进入僵尸态——USB 仍枚举、
 * by-id 符号链接仍在、v4l2 层无帧且重连循环无法自愈（2026-12-28 RGB 黑屏
 * 实证，手动 USB 重枚举后恢复）。本看门狗在 no_frame_reset_sec 内持续无帧
 * （fd<0 打不开 + fd>=0 无帧 均累计，CLOCK_MONOTONIC 抗 NTP 回拨——同事件
 * 期间 NTP 曾把墙钟拨回 24h，wall-clock 计时在此场景不可用）时，对本路相
 * 机的 USB 设备执行 unbind/bind 重枚举（sudo -n 受限 helper；RGB/NIR 实例
 * 各自解析各自 by-id 路径、独立复位、互不影响），随后交还原有重连循环。
 * 复位前先 v4l2_cap_close 释放 fd + mmap DMA 缓冲——对仍被本进程 mmap 的
 * 设备做 USB unbind，内核作废那些映射，pipe 下次触碰即 SEGV（2026-12-28
 * 受控测试实证：手动对健康设备复位 → 持有 fd 的 pipe 进程 signal 11）。
 * 冷却 300s 防风暴；helper/sudo/sysfs 任一不可用则记日志降级（不阻断部署，
 * 退化为纯 V4L2 重连）。no_frame_reset_sec=0 或 usb_reset_enabled: false
 * 禁用。 */
static struct {
    int    enabled;        /* 0 = 禁用（配置关闭或 helper 不存在） */
    long   threshold_ms;   /* 无帧累计阈值（ms） */
    char   sysdir[128];    /* 本路相机的 /sys/bus/usb/devices/<port>（每次触发时实时解析） */
    struct timespec t_start;      /* 进程起点（单调），从未成功打开时的无帧锚点 */
    struct timespec t_next_reset; /* 冷却门：早于此时刻不触发复位 */
    int    unresolvable_logged;   /* "sysdir 解析不出"告警已打印（防日志风暴） */
} g_usb_wd;

static void usb_wd_check(v4l2_cap_t *cap) {
    if (!g_usb_wd.enabled) return;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    /* 无"内容不同帧"起点（全部 CLOCK_MONOTONIC，复用 v4l2_cap_t 时间戳）。
     * 统一判据覆盖两类故障：
     *   ① 黑屏/UVC 僵尸：驱动停帧 → 没有新帧 → 距 t_last_distinct 一直涨
     *   ② 帧定格：驱动重发同一帧缓存 → 新帧字节相同 → t_last_distinct 不
     *      刷新（v4l2_cap_dqbuf 仅在帧内容变化时更新它）→ 同样涨满
     * 锚点：本段已打开 → t_last_distinct（首帧到达/内容变化即刷新；开段
     * 瞬间 =t_open）；从未打开 → 进程起点 t_start（重连循环中）。 */
    struct timespec anchor;
    if (cap->t_open.tv_sec != 0)           anchor = cap->t_last_distinct;
    else                                   anchor = g_usb_wd.t_start;
    long elapsed_ms = (long)((now.tv_sec - anchor.tv_sec) * 1000 +
                             (now.tv_nsec - anchor.tv_nsec) / 1000000);
    if (elapsed_ms < g_usb_wd.threshold_ms) return;
    /* 冷却门（复位后 300s 内不再触发，无论成败） */
    if (now.tv_sec < g_usb_wd.t_next_reset.tv_sec ||
        (now.tv_sec == g_usb_wd.t_next_reset.tv_sec &&
         now.tv_nsec <= g_usb_wd.t_next_reset.tv_nsec))
        return;
    /* 每次触发都实时重解析 sysdir（不信任启动时缓存）：设备节点消失（拔线/
     * 部分死态）时启动缓存已失效，拿陈旧路径去 reset 不存在的端口、或重枚举
     * 后端口变化（4-1→4-2）打到错误端口，都是静默失败。解析不出 = 本次复位
     * 无从下手，只走重连循环（拔线场景重连循环本就正确）。 */
    if (v4l2_cap_usb_sysdir(cap->devpath, g_usb_wd.sysdir,
                            sizeof g_usb_wd.sysdir) != 0) {
        if (!g_usb_wd.unresolvable_logged) {
            log_line(g_cam, "USB-WD: no-frame %ld s but usb sysdir"
                     " unresolvable (dev=%s) — reset skipped, reconnect loop"
                     " continues", elapsed_ms / 1000, cap->devpath);
            g_usb_wd.unresolvable_logged = 1;
        }
        g_usb_wd.t_next_reset = now;
        g_usb_wd.t_next_reset.tv_sec += 300;
        return;
    }
    g_usb_wd.unresolvable_logged = 0;
    {
        /* 复位前必须先释放本进程持有的 V4L2 fd 与 mmap DMA 缓冲——
         * 对仍被本进程 mmap 的设备做 USB unbind，内核会作废那些映射，
         * 复位后 pipe 下次 DQBUF/QBUF 触碰即 SEGV（use-after-free，
         * 2026-12-28 受控测试实证：手动对健康设备复位 → 持有 fd 的 pipe
         * 进程 signal 11）。close 同时 munmap（见 v4l2_cap_close），
         * 复位后由主循环的重连分支干净 reopen（P8：不 munmap 的残留
         * 映射会令后续 open 的 S_FMT 永远 EBUSY）。 */
        if (cap->fd >= 0) {
            log_line(g_cam, "USB-WD: releasing V4L2 fd + mmap before reset");
            v4l2_cap_close(cap);   /* 签名 v4l2_cap_t *cap，勿多取地址 */
        }
        log_line(g_cam, "USB-WD: no frame for %ld s (threshold %ld s);"
                 " resetting usb device %s via helper",
                 elapsed_ms / 1000, g_usb_wd.threshold_ms / 1000,
                 g_usb_wd.sysdir);
        pid_t pid = fork();
        int st = 0;
        if (pid == 0) {
            int fd = open("/dev/null", O_RDWR);
            if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
            execlp("sudo", "sudo", "-n",
                   "/opt/petrel/bin/petrel-cam-usb-reset", g_usb_wd.sysdir,
                   (char *)NULL);
            _exit(127);
        }
        if (pid < 0) {
            log_line(g_cam, "USB-WD: fork failed: %s", strerror(errno));
        } else {
            time_t t0 = time(NULL);
            while (waitpid(pid, &st, WNOHANG) == 0) {
                if (time(NULL) - t0 > 90) {
                    kill(pid, SIGKILL);
                    waitpid(pid, &st, 0);
                    log_line(g_cam, "USB-WD: helper timeout (>90s) killed; continuing");
                    break;
                }
                nanosleep(&(struct timespec){0, 200 * 1000000L}, NULL);
            }
        }
        cap->usb_resets++;
        if (pid >= 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0)
            log_line(g_cam, "USB-WD: reset OK (usb_resets=%llu); reconnect loop continues",
                     (unsigned long long)cap->usb_resets);
        else if (pid >= 0)
            log_line(g_cam, "USB-WD: helper rc=%d (exit) sig=%d (signal);"
                     " reconnect loop continues (usb_resets=%llu)",
                     WIFEXITED(st) ? WEXITSTATUS(st) : -1,
                     WIFSIGNALED(st) ? WTERMSIG(st) : 0,
                     (unsigned long long)cap->usb_resets);
    }
    /* 冷却 300s（无论成败） */
    g_usb_wd.t_next_reset = now;
    g_usb_wd.t_next_reset.tv_sec += 300;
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

    /* UVC 僵尸 USB 复位看门狗（默认 600s 启用，见 usb_wd_check 头注） */
    clock_gettime(CLOCK_MONOTONIC, &g_usb_wd.t_start);   /* 从未成功打开时的无帧锚点 */
    long no_frame_reset_s = cconfig_geti(cfg, "capture.no_frame_reset_sec", 600);
    long usb_reset_en     = cconfig_geti(cfg, "capture.usb_reset_enabled", 1);
    if (no_frame_reset_s > 0 && usb_reset_en) {
        struct stat stb;
        if (stat("/opt/petrel/bin/petrel-cam-usb-reset", &stb) == 0) {
            g_usb_wd.enabled = 1;
            g_usb_wd.threshold_ms = no_frame_reset_s * 1000;
            if (v4l2_cap_usb_sysdir(devpath, g_usb_wd.sysdir, sizeof g_usb_wd.sysdir) == 0)
                log_line(cam, "usb-watchdog: on threshold=%lds sysdir=%s"
                         " (re-resolved at each trigger)",
                         no_frame_reset_s, g_usb_wd.sysdir);
            else
                log_line(cam, "usb-watchdog: on threshold=%lds; sysdir"
                         " unresolvable at startup (dev=%s) — will re-resolve"
                         " at each trigger", no_frame_reset_s, devpath);
        } else {
            log_line(cam, "usb-watchdog: DISABLED (helper /opt/petrel/bin/"
                     "petrel-cam-usb-reset missing; deploy.sh installs it)");
        }
    } else {
        log_line(cam, "usb-watchdog: disabled by config (no_frame_reset_sec=%ld"
                 " usb_reset_enabled=%ld)", no_frame_reset_s, (long)usb_reset_en);
    }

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
    /* V1.3 事件预缓冲：最近 N 秒编码包 RAM 环（默认 5s；0 禁用）。
     * 容量 = 目标码率 x 1.25（bps_max 余量）x N 秒。start_rec 时从环内
     * 最老 IDR 起 flush，录像含事件前 ~N 秒（recorder_prebuffer_init
     * 见 recorder.h 头注）。 */
    {
        long pb_sec = cconfig_geti(cfg, "recording.prebuffer_sec", 5);
        size_t pb_bytes = (size_t)((unsigned long)bitrate_kbps * 125 *
                                   (pb_sec > 0 ? pb_sec : 0)) / 8u;
        recorder_prebuffer_init(&rec, pb_bytes);
        log_line(cam, "recorder prebuffer: %ld%s",
                 pb_sec, pb_bytes ? "" : " (disabled)");
    }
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

    /* P8：管线死亡看门狗（仅 pipeline ON 时启用） */
    pthread_t deadwatch;
    int deadwatch_on = 0;
    if (!no_pipeline) {
        if (pthread_create(&deadwatch, NULL, deadwatch_thread, &sc) == 0)
            deadwatch_on = 1;
        else
            log_line(cam, "deadwatch: pthread_create failed (degraded)");
    }

    /* P9.6a：UDS 服务线程（独立于主线程 feed/DQBUF，见 uds_thread_func 注释） */
    pthread_t uds_thread;
    int uds_thread_on = 0;
    if (uds) {
        struct uds_thread_ctx uctx = { uds, &cap, cam, recon_ms, cfg, pipe, &rec };
        if (pthread_create(&uds_thread, NULL, uds_thread_func, &uctx) == 0)
            uds_thread_on = 1;
        else
            log_line(cam, "uds thread: pthread_create failed (degraded, UDS 停摆)");
    }

    /* --- 主循环 ---
     * P9.6a：UDS 由独立 uds_thread 服务（见 uds_thread_func 注释），主循环
     * 不再 poll UDS fd。重连退避期间 UDS 仍由线程独立响应（stats 区分
     * open/reconnecting 的 A02/A03 语义不变）。 */
    long recon_backoff_ms = 0;                    /* 0 = 立即尝试 */
    struct timespec t_next_attempt = {0, 0};
    while (g_running) {
        usb_wd_check(&cap);                       /* UVC 僵尸 USB 复位（单调钟，见头注） */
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
            /* P9.6a：退避期只睡——UDS 由独立 uds_thread 响应，无需在此
             * poll（原 poll(uds,1s) 是单线程模型下保 UDS 响应的措施）。 */
            {
                struct timespec ts = { 1, 0 };
                nanosleep(&ts, NULL);
            }
            continue;
        }

        struct pollfd pfds[1];
        pfds[0].fd = cap.fd;  pfds[0].events = POLLIN;

        int pr = poll(pfds, 1, 200);   /* P9.6a：UDS 由独立线程服务 */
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
        /* P9.6a：UDS 请求由独立 uds_thread 处理，主循环不再涉及 */
    }

    /* --- 收尾 ---
     * P9.6a：顺序 = 先停 uds 线程（join，确保无并发 UDS 处理），再停录像，
     * 再 _exit(0)（跳过 MPP/RGA 静态析构——R6 abort 规避）。uds 线程的
     * poll 超时 200ms + recv 超时 5s（SO_RCVTIMEO），join 最坏 ~5.2s。 */
    if (uds_thread_on)
        pthread_join(uds_thread, NULL);
    if (uds) {
        uds_server_stop(uds);
        uds = NULL;
    }

    /* 先停录像（ffmpeg 正常退出，frag moof 落盘 + rename） */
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
      if (deadwatch_on)
          pthread_join(deadwatch, NULL);
      /* P8.2（2026-12-08 长稳缺陷根因）：_exit 前显式 hwpipe_uninit。
       * 实证：主线程 _exit 后 MPP 1.4.0 内部 2 个工作线程卡 futex_wait 不退出
       * （do_exit 需等所有线程）-> 进程僵尸 14h，supervisor 阻塞 wait 无人重启。
       * mpp_destroy 是*显式*销毁（init 失败路径已在用，安全）；R6 的 abort 是
       * 进程退出时 MPP 静态析构子线程所致，与显式 uninit 不同。显式 uninit
       * 释放 MPP 上下文、让其内部线程退出 -> 进程干净终止。若该路径异常，
       * soak supervisor 带超时等待+SIGKILL 仍兜底。 */
      if (pipe)
          hwpipe_uninit(pipe), pipe = NULL;
      fflush(stderr);
      _exit((g_pipeline_dead || g_mem_leak) ? 1 : 0);
}
