/*
 * petrel-rtsp — RGB/NIR 双路绘框帧硬件合成 RTSP 推流（V1.1，PRD §16）
 *
 * 进程定位（PRD §16.7 隔离性）：第 6 个自治进程。只读 petrel-pipe 的 UDS
 *（PRT_REQUEST_OVERLAY op 7，绘框后 640×480 NV12 + 双时间戳头），不碰
 * NPU/录像/时间同步。崩溃由 systemd 重启，pipe/detector/ctrl 零感知。
 * RTSP 是实时旁路：本进程任何故障不得反压 pipe（拉帧每请求独立连接，
 * 失败即跳过该帧，不阻塞节拍）。
 *
 * 流水线（全硬件，docs/RTSP_DESIGN.md §4，probe1/probe2 已实证）：
 *
 *   拉帧线程×2（UDS @15fps，每路 latest 双槽缓存）
 *     → 主线程合成节拍（15fps）：
 *         RGA 1:1 双 blit：rgb→dst 上半、nir→dst 下半（640×960 NV12
 *         ×2 slot 轮转，RGA 分配固定池零 alloc/free）
 *       → MPP H.264 硬编（E1：dst slot 的 DRM prime fd
 *         mpp_buffer_import(EXT_DMA) 整程一次；High/100 CBR 2Mbps
 *         15fps GOP30；一次 put + 恰好一次 get，hwpipe 成熟模式）
 *       → 最新 AU 快照
 *     → RTSP server 线程（自研，probe2 手机验收：TCP INTERLEAVED +
 *         RFC 6184；单 NALU ≤FRAG_MAX-12 直封 / 否则 FU-A chunk ≤
 *         FRAG_MAX-14；多客户端广播 + join_idr + 按客户端背压 500ms）
 *
 * 硬件约束（probe 实证，不可违背）：
 *   - RGA blit 自检必须先于一切 MPP init（MPP 1.4.0 顺序颠倒破坏堆）
 *   - c_RkRgaFree 本板每次泄漏 1 fd → 固定 buffer 池整程不 Free
 *   - MPP 1.4.0 buffer 池不复用 → 出包固定 3 槽轮转
 *   - MPP 1.4.0 每帧泄漏 ~256B → 监控线程 RSS 水位自退重启（同
 *     petrel-pipe deadwatch 模式；systemd Restart=always 拉起）
 *   - 退出 _exit() 不 exit()（MPP 静态析构 abort，R6）；运行期故障 =
 *     join 线程后 _exit(1)。MPP 初始化失败路径走显式 mpp_destroy
 *     （init 失败路径生产已在用，安全，hwpipe 同款）后 exit(2)。
 *
 * 降级（PRD §16.5/§16.7）：单路 stale >stall_ms（缺省 3s，pipe 侧 stale
 * 拒绝 + 本侧超时双保险）→ 该半屏黑底 + "SIGNAL LOST" 文字（RGA 渲染，
 * 复用 P8.6 时间戳字体方案）；另一路正常。双路同丢 → 全黑 + 双标识
 *（流不中断）。恢复自动回正常配对。
 *
 * 监控（§4.6）：60s 周期日志（cycle60s 风格，含 sync_diff 分布）；
 * UDS /run/petrel/rtsp.sock 的 PRT_STATS 供 sampler 采样；
 * 客户端连/断每事件一行日志。
 *
 * 配置：config.local.yaml 的 rtsp: 段（所有参数不得硬编码，§4.7）。
 * 编译（设备端，见 CMakeLists.txt）：-lrockchip_mpp -lrga -lpthread -lm -ldl
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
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
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <netdb.h>

#include <rga/RgaApi.h>
#include <rockchip/mpp_err.h>
#include <rockchip/rk_mpi.h>
#include <rockchip/rk_mpi_cmd.h>
#include <rockchip/mpp_task.h>
#include <rockchip/mpp_meta.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_buffer.h>

#include "common/proto.h"
#include "cconfig.h"

#define APP "petrel-rtsp"

/* ---------- 时间/日志 ---------- */

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void log_line(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tmv;
    localtime_r(&ts.tv_sec, &tmv);
    char tbuf[32];
    strftime(tbuf, sizeof tbuf, "%Y-%m-%dT%H:%M:%S", &tmv);
    fprintf(stderr, "%s.%03ld [rtsp] ", tbuf, (long)(ts.tv_nsec / 1e6));
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ---------- 配置 ---------- */

struct cfg {
    int port;
    char path[32];
    int fps;
    int out_w, out_h;       /* 合成输出（V1.1 定案 640x960） */
    int bitrate_kbps;
    int gop;
    int max_sync_diff_ms;
    int max_clients;
    int log_interval_sec;
    long src_w, src_h;      /* pipe 源分辨率（跟随 capture 段） */
    int stall_ms;           /* 单路帧 stale 判定（降级阈值） */
    char ntfy_topic[64];
    char ntfy_url[96];      /* ntfy HTTP 端点（默认 http://127.0.0.1:8080） */
    int mem_limit_mb;
    char compositor[16];    /* rga（生产，默认）| cpu（A19 A/B 对照，仅测试） */
    int cpu_compose;        /* compositor==cpu 时的开关 */
};

static struct cfg g_cfg;

/* ---------- 源帧（每路 latest 双槽缓存，DMA 承载） ----------
 * 2026-12-13 实测：本板 RGA sysmem->DMA blit 路径不可用（回读 Y≈65 而非
 * 200，selfcheck 拦截）；probe1/生产 hwpipe 全部走 DMA->DMA 且验证通过。
 * 故源帧用 DMA 缓冲承载：拉帧线程持锁 memcpy 进"非 latest"槽 +
 * __clear_cache 后发布（index 交换）；主线程持同一把锁做 RGA 同步 blit
 * （DMA 源，读完才解锁）。互斥保证两线程至多一个触碰该路的两个槽。 */

struct src {
    char cam[8];
    pthread_mutex_t lock;
    bo_t bo[2];             /* 双发布槽（DMA，src_w*src_h NV12 各一） */
    int fd[2];              /* 各槽 prime fd（RGA DMA 源，整程固定） */
    size_t buf_sz;
    int last_pub;           /* 最近发布的槽 index（拉帧线程据此选另一槽写） */
    int latest;             /* 已发布最新帧的槽 index（主线程 blit 时持 lock 用） */
    int have;
    uint64_t ts_rt_ns;      /* latest 的采集时刻（应答头，监控用） */
    uint64_t seq;           /* latest 帧序号 */
    uint64_t last_ok_us;    /* 最近成功拉帧（monotonic us） */
    uint64_t consec_fail;   /* 连续失败计数 */
};

static struct src g_src[2];   /* [0]=rgb [1]=nir */

/* ---------- 合成器（RGA） ---------- */

struct comp {
    bo_t dst_bo[2];  int dst_fd[2];
    int slot;                 /* 下一个写入 slot（0/1 轮转） */
    bo_t lost_bo;  int lost_fd;   /* SIGNAL LOST 文字 RGBA 缓冲 */
    uint32_t *lost_buf;
    int ok;
};

static struct comp g_comp;

/* ---------- MPP 编码器（E1：import dst slot fd） ---------- */

#define MAX_NALU_PER_AU 8
#define AU_NAL_MAX 32768    /* AU NALU 私有拷贝上限：2Mbps/15fps 帧均 ~13KB，
                             * 峰值留 2.5x 余量；超则弃该 AU 不发 */
/* NALU 在 AU 私有 data[] 内的引用：off = 相对 data 起点的偏移（非指针）。
 * struct au 经"值拷贝"发布（g_enc.latest = a）——若 nal[].p 是指向局部
 * a.data 的指针，拷贝后指针悬空（栈复用 -> RTSP 线程读到垃圾/全零）。
 * 偏移随结构体一起拷贝，恒指向 data[] 内的正确字节。 */
typedef struct { size_t off; size_t len; int type; } nalu_ref_t;
struct au {
    nalu_ref_t nal[MAX_NALU_PER_AU];
    int n;
    int is_idr;
    int is_intra;       /* 1 = 关键帧（IDR type5 或非IDR I-slice type1） */
    uint64_t seq;
    uint64_t src_seq[2];     /* 本帧配对使用的两路源 seq（监控追溯） */
    uint8_t data[AU_NAL_MAX];  /* NALU 私有拷贝：nal[i].off 全部相对本区起点。
                                 * MPP 3 槽 pkt 缓冲会被后续编码复用——AU 必须
                                 * 持私有副本才能安全跨编码周期被 RTSP 线程读。
                                 * 用 off（非指针）使结构体值拷贝后仍自包含。 */
    size_t data_len;
};

struct enc {
    MppCtx ctx;  MppApi *mpi;
    MppBufferGroup grp;
    MppBuffer in_buf[2];   /* import 两个 dst slot 的 fd（整程一次） */
    MppFrame frame;
    MppBuffer pkt[3];  int pkt_idx;
    uint8_t sps[512];  size_t sps_len;
    uint8_t pps[512];  size_t pps_len;
    uint64_t n;
    uint64_t frames_enc;
    uint64_t enc_err;
    int64_t last_pkt_us;
    int64_t last_idr_us;    /* 最近一个 IDR(type5) 的时刻（诊断） */
    int64_t last_intra_us;  /* 最近一个关键帧（intra）的时刻（join/告警基准） */
    volatile int idr_req;   /* 1 = 下一次编码前 MPP_ENC_SET_IDR_FRAME（主循环消费） */
    /* 最新 AU（单槽 latest）：编码线程写、RTSP 线程读；AU 内含 NALU
     * 私有拷贝（不指向 MPP pkt[3] 旋转缓冲），持锁整体发布后，读侧拷走
     * 即与下一轮编码解耦 */
    pthread_mutex_t lock;
    struct au latest;
    int have_au;
};

static struct enc g_enc;

/* ---------- RTSP server（probe2 已验收结构） ---------- */

#define RTP_HZ     90000
#define FRAG_MAX   1398            /* interleaved 帧内 RTP 包总长上限 */
#define SSRC       0x50455452u     /* "PETR" */

struct rtsp_cli {
    int fd;
    int playing;
    int join_idr;
    int64_t play_us;        /* PLAY 时刻（join 3s/6s 兜底计时） */
    int idr_req_sent;       /* join 兜底：已发 MPP_ENC_SET_IDR_FRAME 一次 */
    int force_sps;          /* join 兜底：强制加入时前置 SPS/PPS（非 IDR 起播） */
    char session[16];
    uint16_t seq;
    char reqbuf[8192];
    size_t reqlen;
    uint8_t wbuf[FRAG_MAX + 24];
    uint64_t sent_au;
    int64_t blocked_until;
};

struct rtsp {
    int lfd;
    struct rtsp_cli cli[16];
    int n_cli;
    char sdp[2048];
    uint32_t rtp_ts;          /* 全局发送时间戳（90kHz 单调） */
    uint64_t total_sent;
};

static struct rtsp g_rtsp;

/* ---------- 全局控制/统计 ---------- */

static volatile sig_atomic_t g_running = 1;
static void on_signal(int sig) { (void)sig; g_running = 0; }
static int64_t g_start_us = 0;   /* 进程启动时刻（monotonic；fps 分母） */

static volatile sig_atomic_t g_pipeline_dead = 0;
static volatile sig_atomic_t g_mem_leak = 0;

static uint64_t g_blit_ok, g_blit_fail;
static uint64_t g_blit_time_us;   /* 单帧两半区 blit 总耗时累计（A19 证据②：均值 <2ms） */
static int g_sync_over_run = 0;   /* 连续超差帧计数（P9.8 A28 边缘告警） */
static uint64_t g_compose_n;

/* sync_diff 环形（监控线程周期聚合） */
#define SYNC_HIST_N 300
static uint32_t g_sync_hist[SYNC_HIST_N];
static int g_sync_hist_pos = 0, g_sync_hist_n = 0;
static pthread_mutex_t g_sync_lock = PTHREAD_MUTEX_INITIALIZER;

static int64_t g_last_ntfy_us = 0;
static void ntfy_notify(const char *msg);

/* ============================================================
 * UDS 拉帧线程（每路一个，15fps pacing）
 * ============================================================
 * 每请求独立 connect（pipe 侧 uds_server_handle 处理完即 close 客户端，
 * 生产协议语义，P9.6a 起 pipe 的 UDS 由独立线程服务，双路 15fps 已验证）。
 * 应答 = 16B 头（u64be ts_v4l2_ns + u64be ts_realtime_ns）+ NV12；
 * JSON 拒绝（"frame stale"）按长度分流。失败 = 该帧跳过（不阻塞节拍），
 * 主线程按 last_ok_us 判 stale 降级。 */

struct pull_arg { int idx; };

static void *pull_thread(void *arg) {
    struct pull_arg *pa = arg;
    struct src *s = &g_src[pa->idx];
    char sockpath[128];
    snprintf(sockpath, sizeof sockpath, PRT_SOCKET_NAME("%s"), s->cam);
    int64_t period_us = 1000000 / (int64_t)(g_cfg.fps > 0 ? g_cfg.fps : 15);
    size_t nv12_sz = s->buf_sz;
    uint8_t *scratch = malloc(16 + nv12_sz + 64);   /* 私有 scratch（无锁写） */
    if (!scratch) return NULL;

    while (g_running) {
        int64_t t0 = now_us();
        int got = 0;
        int cfd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (cfd >= 0) {
            struct timeval tv = { 2, 0 };
            setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            struct sockaddr_un au;
            memset(&au, 0, sizeof au);
            au.sun_family = AF_UNIX;
            snprintf(au.sun_path, sizeof au.sun_path, "%s", sockpath);
            if (connect(cfd, (struct sockaddr *)&au, sizeof au) == 0) {
                uint8_t hdr[5] = { PRT_REQUEST_OVERLAY, 0, 0, 0, 0 };
                if (write(cfd, hdr, 5) == 5) {
                    uint8_t rh[5];
                    size_t have = 0;
                    while (have < 5) {
                        ssize_t r = recv(cfd, rh + have, 5 - have, 0);
                        if (r <= 0) break;
                        have += (size_t)r;
                    }
                    if (have == 5) {
                        uint32_t len = ((uint32_t)rh[1] << 24) | ((uint32_t)rh[2] << 16) |
                                       ((uint32_t)rh[3] << 8) | rh[4];
                        if (rh[0] == PRT_REQUEST_OVERLAY &&
                            len == (uint32_t)(16 + nv12_sz) &&
                            (size_t)len + 16 <= 16 + nv12_sz + 64) {
                            size_t havep = 0;
                            while (havep < (size_t)len) {
                                ssize_t r = recv(cfd, scratch + havep,
                                                 (size_t)len - havep, 0);
                                if (r <= 0) break;
                                havep += (size_t)r;
                            }
                            if (havep == (size_t)len) got = 1;
                        }
                    }
                }
            }
            close(cfd);
        }
        if (got) {
            uint64_t tv_rt = 0;
            for (int i = 0; i < 8; i++)
                tv_rt = (tv_rt << 8) | scratch[8 + i];
            /* 写入"非 latest" DMA 槽并发布。持锁 memcpy（~460KB，
             * 本机 memcpy ~200MB/s -> ~2ms）：与主线程的持锁 blit 互斥，
             * 两线程永不同时触碰同一槽（双槽轮转）。15fps 下每槽 66ms
             * 写一次，无饥饿。CPU 写入 DMA 缓冲后必须 __clear_cache
             * 把数据踢出 CPU cache 到 DRAM——否则 RGA（MMU DMA 读）
             * 读到旧数据（本板 sysmem 路径回读 65 的同类根因）。 */
            pthread_mutex_lock(&s->lock);
            int widx = 1 - s->last_pub;
            uint8_t *wslot = (uint8_t *)s->bo[widx].ptr;
            memcpy(wslot, scratch + 16, nv12_sz);
            __clear_cache((char *)wslot, (char *)wslot + nv12_sz);
            s->last_pub = widx;
            s->latest = widx;
            s->ts_rt_ns = tv_rt;
            s->have = 1;
            s->seq++;
            s->last_ok_us = now_us();
            s->consec_fail = 0;
            pthread_mutex_unlock(&s->lock);
        } else {
            pthread_mutex_lock(&s->lock);
            s->consec_fail++;
            pthread_mutex_unlock(&s->lock);
        }
        int64_t el = now_us() - t0;
        if (el < period_us) {
            struct timespec ts = { 0, (period_us - el) * 1000 };
            nanosleep(&ts, NULL);
        }
    }
    free(scratch);
    return NULL;
}

/* ============================================================
 * RGA 文字（SIGNAL LOST 标识）——复用 P8.6 时间戳字体方案
 *（5x7 点阵 x2 放大，白字，RGBA 缓冲 RGA blit 到 NV12）
 * ============================================================ */

#define FONT_W 5
#define FONT_H 7
#define LOST_TXT_W 200    /* "SIGNAL LOST" 11 字符*12 + 边距，4 对齐 */
#define LOST_TXT_H 16     /* 单行 7*2 + 边距 */

static void font_render_char(uint32_t *dst, int dst_w, int x, int y,
                             int ch, uint32_t color) {
    const uint8_t *g = NULL;
    switch (ch) {
    case '0': g = (const uint8_t[]){0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}; break;
    case '1': g = (const uint8_t[]){0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}; break;
    case '2': g = (const uint8_t[]){0x0E,0x11,0x10,0x0C,0x04,0x01,0x1F}; break;
    case '3': g = (const uint8_t[]){0x0E,0x11,0x10,0x1C,0x10,0x11,0x0E}; break;
    case '4': g = (const uint8_t[]){0x08,0x0C,0x0A,0x11,0x1F,0x08,0x08}; break;
    case '5': g = (const uint8_t[]){0x1F,0x01,0x1C,0x10,0x10,0x11,0x0E}; break;
    case '6': g = (const uint8_t[]){0x0E,0x01,0x01,0x1C,0x11,0x11,0x0E}; break;
    case '7': g = (const uint8_t[]){0x1F,0x10,0x08,0x04,0x02,0x02,0x02}; break;
    case '8': g = (const uint8_t[]){0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}; break;
    case '9': g = (const uint8_t[]){0x0E,0x11,0x11,0x1E,0x10,0x10,0x0E}; break;
    case 'S': g = (const uint8_t[]){0x0E,0x11,0x0E,0x04,0x09,0x12,0x0D}; break;
    case 'I': g = (const uint8_t[]){0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}; break;
    case 'G': g = (const uint8_t[]){0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}; break;
    case 'N': g = (const uint8_t[]){0x0A,0x15,0x11,0x11,0x11,0x11,0x11}; break;
    case 'A': g = (const uint8_t[]){0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}; break;
    case 'L': g = (const uint8_t[]){0x04,0x04,0x04,0x04,0x04,0x04,0x1F}; break;
    case 'O': g = (const uint8_t[]){0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}; break;
    case 'T': g = (const uint8_t[]){0x1F,0x04,0x04,0x04,0x04,0x04,0x04}; break;
    case ' ': return;
    default:  return;
    }
    for (int row = 0; row < FONT_H; row++)
        for (int col = 0; col < FONT_W; col++)
            if (g[row] & (1u << col)) {
                for (int sy = 0; sy < 2; sy++)
                    for (int sx = 0; sx < 2; sx++) {
                        int px = x + col * 2 + sx, py = y + row * 2 + sy;
                        if (px >= 0 && px < dst_w && py >= 0)
                            dst[py * dst_w + px] = color;
                    }
            }
}

static void lost_text_render(void) {
    if (!g_comp.lost_buf) return;
    uint32_t *dst = g_comp.lost_buf;
    for (int i = 0; i < LOST_TXT_W * LOST_TXT_H; i++) dst[i] = 0;   /* 透明 */
    const char *txt = "SIGNAL LOST";
    for (int i = 0; txt[i] && i < 20; i++)
        font_render_char(dst, LOST_TXT_W, 4 + i * 12, 2, txt[i], 0xFFFFFFFFu);
    __clear_cache(g_comp.lost_bo.ptr,
                  (char *)g_comp.lost_bo.ptr + g_comp.lost_bo.size);
}

/* 半区降级：该 slot 的半区(0 上/1 下)黑底 + SIGNAL LOST 文字。
 * 调用方需持有该路 src->lock（blit 期间 RGA 同步读 latest——但降级
 * 路径不读 latest，只写 dst；文字 blit 与主流程同 RGA 设备，串行安全）。 */
static void half_black(int slot, int half) {
    if (!g_comp.ok) return;
    bo_t *bo = &g_comp.dst_bo[slot];
    size_t ysz = (size_t)g_cfg.out_w * (size_t)g_cfg.out_h / 2;   /* 半区 Y 字节 */
    uint8_t *yp = (uint8_t *)bo->ptr + (size_t)half * ysz;
    size_t uv_off = (size_t)g_cfg.out_w * g_cfg.out_h;            /* 全帧 UV 平面起点 */
    size_t half_uv_bytes = ysz / 2;                                /* 半区 UV 字节数（w*(h/2)/2） */
    uint8_t *uvp = (uint8_t *)bo->ptr + uv_off + (size_t)half * half_uv_bytes;
    memset(yp, 16, ysz);                 /* Y=16 = 黑（限幅） */
    for (size_t i = 0; i < half_uv_bytes / 2; i++) {               /* UV 对数 = 字节数/2 */
        uvp[i * 2] = 128; uvp[i * 2 + 1] = 128;
    }
    __clear_cache((char *)yp, (char *)yp + ysz);
    __clear_cache((char *)uvp, (char *)uvp + half_uv_bytes);
    rga_info_t si = {0}, di = {0};
    si.fd = g_comp.lost_fd; si.virAddr = g_comp.lost_bo.ptr; si.mmuFlag = 1;
    si.format = RK_FORMAT_RGBA_8888;
    rga_set_rect(&si.rect, 0, 0, LOST_TXT_W, LOST_TXT_H,
                 LOST_TXT_W, LOST_TXT_H, RK_FORMAT_RGBA_8888);
    di.fd = g_comp.dst_fd[slot]; di.virAddr = bo->ptr; di.mmuFlag = 1;
    di.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&di.rect, 8, 8 + half * (g_cfg.out_h / 2), LOST_TXT_W, LOST_TXT_H,
                 g_cfg.out_w, g_cfg.out_h, RK_FORMAT_YCbCr_420_SP);
    if (c_RkRgaBlit(&si, &di, NULL) != 0)
        log_line("SIGNAL LOST text blit fail (slot=%d half=%d)", slot, half);
}

/* ============================================================
 * RGA 合成器
 * ============================================================ */

static int comp_init(void) {
    if (c_RkRgaInit() != 0) { log_line("c_RkRgaInit FAIL"); return -1; }
    for (int i = 0; i < 2; i++) {
        if (c_RkRgaGetAllocBuffer(&g_comp.dst_bo[i], g_cfg.out_w, g_cfg.out_h, 12) != 0) {
            log_line("dst slot%d alloc fail", i);
            return -1;
        }
        c_RkRgaGetMmap(&g_comp.dst_bo[i]);
        c_RkRgaGetBufferFd(&g_comp.dst_bo[i], &g_comp.dst_fd[i]);
        if (g_comp.dst_fd[i] < 0 || !g_comp.dst_bo[i].ptr) return -1;
    }
    if (c_RkRgaGetAllocBuffer(&g_comp.lost_bo, LOST_TXT_W, LOST_TXT_H, 32) != 0)
        return -1;
    c_RkRgaGetMmap(&g_comp.lost_bo);
    c_RkRgaGetBufferFd(&g_comp.lost_bo, &g_comp.lost_fd);
    if (!g_comp.lost_bo.ptr || g_comp.lost_fd < 0) return -1;
    g_comp.lost_buf = (uint32_t *)g_comp.lost_bo.ptr;
    lost_text_render();
    g_comp.ok = 1;
    log_line("comp ready: dst 2 slot %dx%d (fd=%d/%d)",
             g_cfg.out_w, g_cfg.out_h, g_comp.dst_fd[0], g_comp.dst_fd[1]);
    return 0;
}

/* 自检 blit（MPP init 之前！hwpipe 铁律）：DMA src 填灰 -> blit 上半 ->
 * 回读。验证 DMA->DMA blit 路径（主循环 blit_half 同款；本板 sysmem 源
 * 实测不可用，回读 Y≈65，故自检与生产都走 DMA 源）。 */
static int comp_selfcheck(void) {
    /* 临时静态 DMA 缓冲：整程分配一次不 free（c_RkRgaFree 在本板每次
     * 泄漏 1 fd；启动自检一次，退出由内核回收，不影响长驻行为） */
    static bo_t chk_bo;
    static int chk_fd = -1;
    int w = (int)g_cfg.src_w, h = (int)g_cfg.src_h;
    size_t ysz = (size_t)w * h;
    if (chk_fd < 0) {
        if (c_RkRgaGetAllocBuffer(&chk_bo, w, h, 12) != 0)
            { log_line("selfcheck: DMA src alloc FAIL"); return -1; }
        c_RkRgaGetMmap(&chk_bo);
        c_RkRgaGetBufferFd(&chk_bo, &chk_fd);
        if (chk_fd < 0 || !chk_bo.ptr) { log_line("selfcheck: DMA src fd FAIL"); return -1; }
    }
    uint8_t *chk = (uint8_t *)chk_bo.ptr;
    memset(chk, 200, ysz);
    for (size_t i = 0; i < ysz / 2; i++) { chk[ysz + i * 2] = 128; chk[ysz + i * 2 + 1] = 128; }
    __clear_cache((char *)chk, (char *)chk + ysz * 3 / 2);
    rga_info_t si = {0}, di = {0};
    si.fd = chk_fd; si.virAddr = chk_bo.ptr; si.mmuFlag = 1;
    si.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&si.rect, 0, 0, w, h, w, h, RK_FORMAT_YCbCr_420_SP);
    di.fd = g_comp.dst_fd[0]; di.virAddr = g_comp.dst_bo[0].ptr; di.mmuFlag = 1;
    di.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&di.rect, 0, 0, g_cfg.out_w, h, g_cfg.out_w, g_cfg.out_h, RK_FORMAT_YCbCr_420_SP);
    int rc = c_RkRgaBlit(&si, &di, NULL);
    __clear_cache(g_comp.dst_bo[0].ptr,
                  (char *)g_comp.dst_bo[0].ptr + g_comp.dst_bo[0].size);
    int yv = ((uint8_t *)g_comp.dst_bo[0].ptr)[(g_cfg.out_h / 4) * g_cfg.out_w + g_cfg.out_w / 2];
    log_line("selfcheck: DMA->DMA blit rc=%d mid_Y=%d (want ~200)", rc, yv);
    if (rc != 0 || abs(yv - 200) > 4) {
        log_line("SELFCHECK FAIL -> DMA blit 路径不可用，无法合成");
        return -1;
    }
    return 0;
}

/* 半区合成：src（DMA NV12，**调用方必须持有 src->lock**）-> dst 半区。
 * RGA 同步 blit：读完整段调用才返回，锁内执行保证拉帧线程不会在 blit
 * 期间覆写 src 槽（双槽轮转 + 持锁互斥，见 struct src 注释）。
 * DMA 源（si.fd + mmuFlag=1）：本板 sysmem 源实测不可用（selfcheck 拦截），
 * 用 probe1/hwpipe 同款 DMA->DMA 路径，经 comp_selfcheck 验证。 */
static int blit_half(int slot, int half, struct src *s, int sidx) {
    int w = (int)g_cfg.src_w, h = (int)g_cfg.src_h;
    bo_t *dbo = &g_comp.dst_bo[slot];
    rga_info_t si = {0}, di = {0};
    si.fd = s->fd[sidx]; si.virAddr = s->bo[sidx].ptr; si.mmuFlag = 1;
    si.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&si.rect, 0, 0, w, h, w, h, RK_FORMAT_YCbCr_420_SP);
    di.fd = g_comp.dst_fd[slot]; di.virAddr = dbo->ptr; di.mmuFlag = 1;
    di.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&di.rect, 0, half * h, g_cfg.out_w, h,
                 g_cfg.out_w, g_cfg.out_h, RK_FORMAT_YCbCr_420_SP);
    return c_RkRgaBlit(&si, &di, NULL);
}

/* CPU 合成（A19 验收 A/B 对照专用：rtsp.compositor=cpu，生产禁用）。
 * 1:1 同尺寸 NV12（src 与 dst 半区均 640x480，stride 相同）：Y 行 +
 * UV 行直拷，无缩放/色域转换。预期比 RGA 慢 ~50x（~100ms/帧 vs 1.3ms），
 * 用于证明生产路径确为 RGA 硬件合成。PRD §16.3 不得静默降级：
 * cpu 模式启动时 WARN 日志明示（仅测试模式，不进生产构建）。 */
static int blit_half_cpu(int slot, int half, struct src *s, int sidx) {
    int w = (int)g_cfg.src_w, h = (int)g_cfg.src_h;
    bo_t *dbo = &g_comp.dst_bo[slot];
    uint8_t *sp = (uint8_t *)s->bo[sidx].ptr;
    uint8_t *dp = (uint8_t *)dbo->ptr + (size_t)half * (size_t)w * (size_t)h;
    size_t ysz = (size_t)w * (size_t)h;
    for (int row = 0; row < h; row++)
        memcpy(dp + (size_t)row * (size_t)w, sp + (size_t)row * (size_t)w, (size_t)w);
    uint8_t *su = sp + ysz, *du = dp + ysz;
    for (int row = 0; row < h / 2; row++)
        memcpy(du + (size_t)row * (size_t)w, su + (size_t)row * (size_t)w, (size_t)w);
    __clear_cache((char *)dp, (char *)dp + ysz * 3 / 2);
    return 0;
}

/* compositor 分发（A19：生产 rga；对照 cpu） */
static int compose_half(int slot, int half, struct src *s, int sidx) {
    if (g_cfg.cpu_compose) return blit_half_cpu(slot, half, s, sidx);
    return blit_half(slot, half, s, sidx);
}

/* ============================================================
 * MPP 编码器（E1：import 两个 dst slot 的 fd）
 * ============================================================ */

static MPP_RET set32(MppEncCfg c, const char *k, RK_S32 v) {
    MPP_RET r = mpp_enc_cfg_set_s32(c, k, v);
    if (r != MPP_OK)
        log_line("cfg %s=%d fail 0x%x", k, v, (unsigned)r);
    return r;
}

static int enc_init(void) {
    if (mpp_create(&g_enc.ctx, &g_enc.mpi) != MPP_OK) return -1;
    MppPollType tmo = MPP_POLL_BLOCK;
    g_enc.mpi->control(g_enc.ctx, MPP_SET_OUTPUT_TIMEOUT, &tmo);
    if (mpp_init(g_enc.ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC) != MPP_OK) return -1;
    MppEncCfg cfg;
    mpp_enc_cfg_init(&cfg);
    set32(cfg, "codec:type", MPP_VIDEO_CodingAVC);
    set32(cfg, "prep:width", g_cfg.out_w); set32(cfg, "prep:height", g_cfg.out_h);
    set32(cfg, "prep:hor_stride", g_cfg.out_w); set32(cfg, "prep:ver_stride", g_cfg.out_h);
    set32(cfg, "prep:format", MPP_FMT_YUV420SP);
    set32(cfg, "rc:mode", MPP_ENC_RC_MODE_CBR);
    set32(cfg, "rc:fps_in_num", g_cfg.fps); set32(cfg, "rc:fps_in_denorm", 1);
    set32(cfg, "rc:fps_out_num", g_cfg.fps); set32(cfg, "rc:fps_out_denorm", 1);
    set32(cfg, "rc:bps_target", g_cfg.bitrate_kbps * 1000);
    set32(cfg, "rc:bps_max", g_cfg.bitrate_kbps * 1000 + 500000);
    set32(cfg, "rc:bps_min", g_cfg.bitrate_kbps * 1000 - 500000);
    set32(cfg, "rc:gop", g_cfg.gop);
    set32(cfg, "h264:profile", 100);
    set32(cfg, "h264:level", 40);
    set32(cfg, "h264:cabac_en", 1);
    set32(cfg, "h264:trans8x8", 1);
    if (g_enc.mpi->control(g_enc.ctx, MPP_ENC_SET_CFG, cfg) != MPP_OK) return -1;

    if (mpp_buffer_group_get_internal(&g_enc.grp,
            MPP_BUFFER_TYPE_DRM | MPP_BUFFER_FLAGS_CACHABLE) != MPP_OK)
        return -1;
    for (int i = 0; i < 2; i++) {
        MppBufferInfo info;
        memset(&info, 0, sizeof info);
        info.type = MPP_BUFFER_TYPE_EXT_DMA;
        info.fd = g_comp.dst_fd[i];
        info.size = g_comp.dst_bo[i].size;
        if (mpp_buffer_import(&g_enc.in_buf[i], &info) != MPP_OK || !g_enc.in_buf[i]) {
            log_line("mpp_buffer_import(slot%d fd=%d) FAIL", i, g_comp.dst_fd[i]);
            return -1;
        }
    }
    if (mpp_frame_init(&g_enc.frame) != MPP_OK) return -1;
    mpp_frame_set_fmt(g_enc.frame, MPP_FMT_YUV420SP);
    mpp_frame_set_width(g_enc.frame, g_cfg.out_w);
    mpp_frame_set_height(g_enc.frame, g_cfg.out_h);
    mpp_frame_set_hor_stride(g_enc.frame, g_cfg.out_w);
    mpp_frame_set_ver_stride(g_enc.frame, g_cfg.out_h);
    mpp_frame_set_buffer(g_enc.frame, g_enc.in_buf[0]);
    for (int i = 0; i < 3; i++)
        if (mpp_buffer_get(g_enc.grp, &g_enc.pkt[i],
                (size_t)g_cfg.out_w * g_cfg.out_h / 2 + 65536) != MPP_OK)
            return -1;
    pthread_mutex_init(&g_enc.lock, NULL);
    log_line("enc ready: %dx%d CBR %dkbps %dfps GOP%d High/CABAC "
             "(E1 import slot0 fd=%d slot1 fd=%d)",
             g_cfg.out_w, g_cfg.out_h, g_cfg.bitrate_kbps, g_cfg.fps, g_cfg.gop,
             g_comp.dst_fd[0], g_comp.dst_fd[1]);
    return 0;
}

/* 请求编码器下一帧输出 IDR。置 idr_req 标志，由主循环在 enc_one 内执行
 * MPP_ENC_SET_IDR_FRAME（与 encode_put_frame/get_packet 同线程串行，避免
 * MPP 控制面/数据面并发竞态）。用于修复 GOP IDR 状态损坏——NPU AUTO
 * REBOOT 后实测编码器只出 P 帧、不再出 IDR；此命令是独立于 GOP 计数器的
 * 旁路，可强制下一帧 intra。幂等：多请求无害（最多让下一帧 intra）。 */
static void request_idr(const char *why) {
    if (!g_enc.idr_req)
        log_line("IDR requested (%s)", why);
    g_enc.idr_req = 1;
}

static void extract_sps_pps(const uint8_t *p, size_t len) {
    size_t off = 0;
    while (off + 4 <= len) {
        int sc = 0;
        if (p[off] == 0 && p[off + 1] == 0 && p[off + 2] == 1) sc = 3;
        else if (off + 4 <= len && p[off] == 0 && p[off + 1] == 0 &&
                 p[off + 2] == 0 && p[off + 3] == 1) sc = 4;
        if (!sc) { off++; continue; }
        size_t start = off + sc;
        size_t nxt = len;   /* 默认延伸到包尾（同 enc_one 修复） */
        size_t q = start;
        while (q + 2 < len) {
            if (p[q] == 0 && p[q + 1] == 0 &&
                (p[q + 2] == 1 || (p[q + 2] == 0 && q + 4 <= len && p[q + 3] == 1))) {
                nxt = q;
                break;
            }
            q++;
        }
        int t = p[start] & 0x1F;
        if (t == 7 && nxt - start <= sizeof g_enc.sps) {
            memcpy(g_enc.sps, p + start, nxt - start);
            g_enc.sps_len = nxt - start;
        } else if (t == 8 && nxt - start <= sizeof g_enc.pps) {
            memcpy(g_enc.pps, p + start, nxt - start);
            g_enc.pps_len = nxt - start;
        }
        off = nxt;
    }
}

/* ---- H.264 slice header 解析（判断非IDR AU 是否 I 帧）----
 * 背景：VPU 并发竞争下（pipe 录像编码器同时活跃）rtsp 上下文只出
 * type-1 I-slice 不出 type-5 IDR（GOP=1 时全 type-1），type-5-only 的
 * is_idr 判断会把"每帧都可解"的流误判为不可 join。解析首个 slice
 * header 的 slice_type：2(BLA/...)/7(I) = I 帧。MSB-first ue(v)。 */
static int h264_ue(const uint8_t *p, size_t len, size_t *bp) {
    int zero = 0;
    while (1) {
        if (*bp / 8 >= len) return -1;
        int b = (p[*bp / 8] >> (7 - (*bp % 8))) & 1;
        (*bp)++;
        if (b) break;
        if (++zero > 31) return -1;
    }
    int val = (1 << zero) - 1;
    int add = 0;
    for (int i = 0; i < zero; i++) {
        if (*bp / 8 >= len) return -1;
        add = (add << 1) | ((p[*bp / 8] >> (7 - (*bp % 8))) & 1);
        (*bp)++;
    }
    return val + add;
}
/* 返回首个 NALU 的 slice_type（2 或 7 = I 帧）；非 slice NALU/解析失败 = -1 */
static int first_slice_type(const uint8_t *nal, size_t len) {
    if (len < 4) return -1;
    size_t bp = 8;            /* 跳过 NALU header 字节，从 slice header 起 */
    int first_mb = h264_ue(nal, len, &bp);   /* first_mb_in_slice ue(v) */
    if (first_mb < 0) return -1;
    int st = h264_ue(nal, len, &bp);         /* slice_type ue(v) */
    return st;
}

/* 编码 slot 内容一帧（成熟模式：一次 put + 恰好一次 get）。
 * 0 = 拿到码流包（NALU 解析入 latest AU）；1 = 无包（排队）；-1 错误 */
static int enc_one(int slot, uint64_t seq_rgb, uint64_t seq_nir) {
    /* 消费 IDR 请求（rtsp/monitor 线程置位）：下一帧强制 intra。在主循环
     * 线程执行 control，与 encode_put_frame/get_packet 同线程串行。 */
    if (g_enc.idr_req) {
        g_enc.idr_req = 0;
        MPP_RET r = g_enc.mpi->control(g_enc.ctx, MPP_ENC_SET_IDR_FRAME, NULL);
        if (r != MPP_OK)
            log_line("MPP_ENC_SET_IDR_FRAME 0x%x (forced-IDR req dropped)",
                     (unsigned)r);
    }
    mpp_frame_set_buffer(g_enc.frame, g_enc.in_buf[slot]);
    mpp_frame_set_pts(g_enc.frame, g_enc.n);
    mpp_frame_set_eos(g_enc.frame, 0);
    MPP_RET ret = g_enc.mpi->encode_put_frame(g_enc.ctx, g_enc.frame);
    if (ret) { log_line("enc put_frame 0x%x", (unsigned)ret); g_enc.enc_err++; return -1; }
    MppBuffer pb = g_enc.pkt[g_enc.pkt_idx];
    g_enc.pkt_idx = (g_enc.pkt_idx + 1) % 3;
    MppPacket packet = NULL;
    mpp_packet_init_with_buffer(&packet, pb);
    mpp_packet_set_length(packet, 0);
    ret = g_enc.mpi->encode_get_packet(g_enc.ctx, &packet);   /* &packet！ */
    if (ret) { log_line("enc get_packet 0x%x", (unsigned)ret); g_enc.enc_err++; return -1; }
    int rc = 1;
    if (packet) {
        uint8_t *ptr = (uint8_t *)mpp_packet_get_pos(packet);
        size_t l = mpp_packet_get_length(packet);
        if (ptr && l) {
            if (!g_enc.sps_len) extract_sps_pps(ptr, l);
            struct au a;
            memset(&a, 0, sizeof a);
            size_t off = 0;
            int au_ok = 1;
            while (off + 4 <= l) {
                int sc = 0;
                if (ptr[off] == 0 && ptr[off + 1] == 0 && ptr[off + 2] == 1) sc = 3;
                else if (off + 4 <= l && ptr[off] == 0 && ptr[off + 1] == 0 &&
                         ptr[off + 2] == 0 && ptr[off + 3] == 1) sc = 4;
                if (!sc) { off++; continue; }
                size_t start = off + sc;
                /* nxt 默认 = l（末 NALU 延伸到包尾）；仅当真正找到下一
                 * startcode 才截短。旧版循环在 nxt=l-2 处退出且 `nxt>=l`
                 * 不成立 -> 末 NALU 被砍 2 字节 -> CABAC 尾 underflow
                 * （"error while decoding last MB, bytestream -N"）。 */
                size_t nxt = l;
                size_t p = start;
                while (p + 2 < l) {
                    if (ptr[p] == 0 && ptr[p + 1] == 0 &&
                        (ptr[p + 2] == 1 || (ptr[p + 2] == 0 && p + 4 <= l && ptr[p + 3] == 1))) {
                        nxt = p;
                        break;
                    }
                    p++;
                }
                int t = ptr[start] & 0x1F;
                if ((t == 1 || t == 5 || t == 7 || t == 8) && a.n >= MAX_NALU_PER_AU) {
                    au_ok = 0;   /* NALU 超限：残缺 AU 拒发 */
                    break;
                }
                if ((t == 1 || t == 5 || t == 7 || t == 8)) {
                    size_t nl = nxt - start;
                    if (a.data_len + nl > AU_NAL_MAX) {   /* 超上限：弃 AU */
                        au_ok = 0;
                        break;
                    }
                    a.nal[a.n].off = a.data_len;          /* 相对 data 起点的偏移 */
                    memcpy(a.data + a.data_len, (const uint8_t *)ptr + start, nl);
                    a.data_len += nl;
                    a.nal[a.n].len = nl;
                    a.nal[a.n].type = t;
                    if (t == 5) a.is_idr = 1;
                    a.n++;
                }
                off = nxt;
            }
            if (au_ok && a.n > 0) {
                /* 关键帧判定：IDR(type5) 或 首 slice 为 I-slice(type1,
                 * slice_type 2/7)。VPU 竞争下 GOP=1 流全 type-1 I-slice，
                 * 必须覆盖（否则客户端永远 join 不进去）。 */
                a.is_intra = a.is_idr;
                if (!a.is_intra) {
                    for (int k = 0; k < a.n && !a.is_intra; k++) {
                        if (a.nal[k].type != 1) continue;
                        int st = first_slice_type(a.data + a.nal[k].off,
                                                  a.nal[k].len);
                        if (st == 2 || st == 7) a.is_intra = 1;
                    }
                }
                a.seq = g_enc.n;
                a.src_seq[0] = seq_rgb;
                a.src_seq[1] = seq_nir;
                pthread_mutex_lock(&g_enc.lock);
                g_enc.latest = a;
                g_enc.have_au = 1;
                if (a.is_idr) g_enc.last_idr_us = now_us();
                if (a.is_intra) g_enc.last_intra_us = now_us();
                pthread_mutex_unlock(&g_enc.lock);
                g_enc.frames_enc++;
                g_enc.last_pkt_us = now_us();
                rc = 0;
            }
        }
        mpp_packet_deinit(&packet);
    }
    g_enc.n++;
    return rc;
}

/* 读最新 AU（RTSP 线程）。0 = 有；-1 尚无 */
static int au_latest(struct au *out) {
    pthread_mutex_lock(&g_enc.lock);
    int r = g_enc.have_au ? 0 : -1;
    if (r == 0) *out = g_enc.latest;
    pthread_mutex_unlock(&g_enc.lock);
    return r;
}

/* ============================================================
 * RTSP server（probe2 已验收结构；SDP 运行时生成）
 * ============================================================ */

static void b64(const uint8_t *in, size_t len, char *out) {
    static const char T[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = in[i] << 16;
        if (i + 1 < len) v |= in[i + 1] << 8;
        if (i + 2 < len) v |= in[i + 2];
        out[o++] = T[(v >> 18) & 63];
        out[o++] = T[(v >> 12) & 63];
        out[o++] = (i + 1 < len) ? T[(v >> 6) & 63] : '=';
        out[o++] = (i + 2 < len) ? T[v & 63] : '=';
    }
    out[o] = 0;
}

static uint32_t local_ip(void) {
    static const char *ifs[] = { "wlan0", "eth0", "wlan1", "eno1", "eno1822", NULL };
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return htonl(0x7F000001);
    for (int i = 0; ifs[i]; i++) {
        struct ifreq q;
        memset(&q, 0, sizeof q);
        strncpy(q.ifr_name, ifs[i], IFNAMSIZ - 1);
        if (ioctl(fd, SIOCGIFADDR, &q) == 0) {
            uint32_t ip = ((struct sockaddr_in *)&q.ifr_addr)->sin_addr.s_addr;
            close(fd);
            if (ntohl(ip) >= 0x01000000) return ip;
        }
    }
    close(fd);
    return htonl(0x7F000001);
}

static void build_sdp(void) {
    char sps_b[1024], pps_b[1024];
    b64(g_enc.sps, g_enc.sps_len, sps_b);
    b64(g_enc.pps, g_enc.pps_len, pps_b);
    char ipstr[32];
    struct in_addr lip = { local_ip() };
    inet_ntop(AF_INET, &lip, ipstr, sizeof ipstr);
    snprintf(g_rtsp.sdp, sizeof g_rtsp.sdp,
        "v=0\r\n"
        "o=- 0 0 IN IP4 %s\r\n"
        "s=Petrel RTSP\r\n"
        "t=0 0\r\n"
        "c=IN IP4 %s\r\n"
        "b=AS:%d\r\n"
        "m=video 0 RTP/AVP 96\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 packetization-mode=1; profile-level-id=64c028; "
        "sprop-parameter-sets=%s,%s\r\n"
        "a=range:npt=0.000-\r\n"
        "a=control:track1\r\n",
        ipstr, ipstr, g_cfg.bitrate_kbps, sps_b, pps_b);
}

static void logc(const struct rtsp_cli *c, const char *what) {
    char ip[64] = "?";
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    if (getpeername(c->fd, (struct sockaddr *)&sa, &sl) == 0)
        inet_ntop(AF_INET, &sa.sin_addr, ip, sizeof ip);
    log_line("%s from %s:%d (cli#%d)", what, ip, (int)ntohs(sa.sin_port),
             (int)(c - g_rtsp.cli));
}

static int rtsp_respond(int fd, int code, const char *status,
                        const char *session, const char *transport,
                        int cseq, const char *extra_hdrs,
                        const char *body, size_t blen) {
    char out[4096];
    int o = snprintf(out, sizeof out,
        "RTSP/1.0 %d %s\r\nServer: " APP "\r\n"
        "Public: OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN\r\n"
        "CSeq: %d\r\n", code, status, cseq);
    if (session)
        o += snprintf(out + o, sizeof out - o, "Session: %s\r\n", session);
    if (transport)
        o += snprintf(out + o, sizeof out - o, "Transport: %s\r\n", transport);
    if (extra_hdrs)
        o += snprintf(out + o, sizeof out - o, "%s", extra_hdrs);
    if (body) {
        o += snprintf(out + o, sizeof out - o,
                      "Content-Type: application/sdp\r\nContent-Length: %zu\r\n\r\n",
                      blen);
        memcpy(out + o, body, blen);
        o += (int)blen;
    } else {
        o += snprintf(out + o, sizeof out - o, "\r\n");
    }
    int total = o;
    const char *wp = out;
    while (total > 0) {
        int w = (int)write(fd, wp, (size_t)total);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        wp += w; total -= w;
    }
    return 0;
}

static const char *hdr_get(const char *buf, size_t len, const char *key) {
    size_t klen = strlen(key);
    for (size_t i = 0; i + klen + 2 < len; i++) {
        if (strncasecmp(buf + i, key, klen) == 0 && buf[i + klen] == ':') {
            i += klen + 1;
            while (i < len && (buf[i] == ' ' || buf[i] == '\t')) i++;
            return buf + i;
        }
    }
    return NULL;
}

/** 完整 URL 的 path 与配置不符（有 path 且不等于 g_cfg.path）→ 1。
 *  url 形如 rtsp://host[:port][<path>]：先过 "://" 再取第一个 '/'，
 *  否则误把 scheme 分隔符当 path 起点（曾致 DESCRIBE 恒 404）。
 *  放行：无 path（默认流）/ 精确 path / path 的 track 子路径
 *  （RFC 2326：SETUP URL = 流 path + "/" + SDP a=control 值，
 *  如 /combined/track1）。 */
static int rtsp_url_path_mismatch(const char *url) {
    const char *auth = strstr(url, "://");
    const char *p = auth ? auth + 3 : url;
    const char *slash = strchr(p, '/');
    /* 无 path / 裸 "/"（客户端常自动补尾斜杠，如 rtsp://ip:8554/）= 默认流，放行 */
    if (slash == NULL || *slash == 0 || slash[1] == 0) return 0;
    if (strcmp(slash, g_cfg.path) == 0) return 0;  /* 精确流 URL */
    size_t pl = strlen(g_cfg.path);
    if (strncmp(slash, g_cfg.path, pl) == 0 && slash[pl] == '/')
        return 0;                                  /* track 子路径（SETUP） */
    /* 默认流会话（DESCRIBE rtsp://ip:8554 或 .../）：SETUP URL = /track1
     * （本服务单轨，SDP a=control 恒为 track1） */
    if (strcmp(slash, "/track1") == 0)
        return 0;
    return 1;
}

static int rtsp_handle_request(struct rtsp_cli *c) {
    char *eol = strstr(c->reqbuf, "\r\n\r\n");
    if (!eol) return 0;
    size_t hlen = (size_t)(eol - c->reqbuf) + 4;
    char method[32] = {0}, url[256] = {0};
    sscanf(c->reqbuf, "%31s %255s", method, url);
    int cseq = 0;
    const char *cv = hdr_get(c->reqbuf, hlen, "CSeq");
    if (cv) cseq = atoi(cv);

    if (strcmp(method, "OPTIONS") == 0) {
        rtsp_respond(c->fd, 200, "OK", c->session[0] ? c->session : NULL, NULL,
                     cseq, NULL, NULL, 0);
    } else if (rtsp_url_path_mismatch(url)) {
        /* url = 完整 URL（rtsp://host:port<path>）；有 path 且与配置不符 → 404
         * （无 path = 默认流，合法；OPTIONS 已在上方放行） */
        rtsp_respond(c->fd, 404, "Not Found", NULL, NULL, cseq, NULL, NULL, 0);
    } else if (strcmp(method, "DESCRIBE") == 0) {
        if (!c->session[0])
            snprintf(c->session, sizeof c->session, "%08x",
                     (unsigned)(rand() ^ (unsigned)now_us()));
        rtsp_respond(c->fd, 200, "OK", c->session, NULL, cseq, NULL,
                     g_rtsp.sdp, strlen(g_rtsp.sdp));
    } else if (strcmp(method, "SETUP") == 0) {
        if (!c->session[0])
            snprintf(c->session, sizeof c->session, "%08x",
                     (unsigned)(rand() ^ (unsigned)now_us()));
        const char *tv = hdr_get(c->reqbuf, hlen, "Transport");
        if (!tv || !strstr(tv, "interleaved=")) {
            logc(c, "SETUP(no-interleaved) -> 461");
            rtsp_respond(c->fd, 461, "Unsupported Transport", c->session, NULL,
                         cseq, NULL, NULL, 0);
            return 0;
        }
        {
            /* RFC 2326 §10.8：client_port 缺失时 server 分配合法端口 */
            char tval[256] = {0};
            size_t tl = 0;
            while (tl < sizeof tval - 1 && tv[tl] && tv[tl] != '\r' && tv[tl] != '\n') {
                tval[tl] = tv[tl];
                tl++;
            }
            tval[tl] = 0;
            int base = g_cfg.port;
            const char *cp = strstr(tval, "client_port=");
            if (cp) {
                int v = atoi(cp + 12);
                if (v >= 1024 && v < 65535) base = v;
            }
            char tr[256];
            snprintf(tr, sizeof tr, "RTP/AVP/TCP;unicast;interleaved=0-1;"
                     "client_port=%d-%d;server_port=%d-%d",
                     base, base + 1, g_cfg.port, g_cfg.port + 1);
            rtsp_respond(c->fd, 200, "OK", c->session, tr, cseq, NULL, NULL, 0);
        }
    } else if (strcmp(method, "PLAY") == 0) {
        c->playing = 1;
        c->join_idr = 1;
        c->play_us = now_us();
        c->idr_req_sent = 0;
        c->force_sps = 0;
        c->seq = 0;
        logc(c, "PLAY -> 200 (join at next IDR)");
        rtsp_respond(c->fd, 200, "OK", c->session[0] ? c->session : NULL, NULL,
                     cseq, "Range: npt=0.000-\r\n", NULL, 0);
    } else if (strcmp(method, "PAUSE") == 0) {
        c->playing = 0;
        rtsp_respond(c->fd, 200, "OK", c->session[0] ? c->session : NULL, NULL,
                     cseq, NULL, NULL, 0);
    } else if (strcmp(method, "TEARDOWN") == 0) {
        c->playing = 0;
        rtsp_respond(c->fd, 200, "OK", c->session[0] ? c->session : NULL, NULL,
                     cseq, NULL, NULL, 0);
        logc(c, "TEARDOWN");
        close(c->fd);
        for (int i = c + 1 - g_rtsp.cli; i < g_rtsp.n_cli - 1; i++)
            g_rtsp.cli[i] = g_rtsp.cli[i + 1];
        g_rtsp.n_cli--;
        return -1;
    } else if (strcmp(method, "GET_PARAMETER") == 0 ||
               strcmp(method, "SET_PARAMETER") == 0) {
        rtsp_respond(c->fd, 200, "OK", c->session[0] ? c->session : NULL, NULL,
                     cseq, NULL, NULL, 0);
    } else {
        rtsp_respond(c->fd, 501, "Not Implemented", NULL, NULL, cseq, NULL, NULL, 0);
    }
    size_t rem = c->reqlen - hlen;
    if (rem) memmove(c->reqbuf, c->reqbuf + hlen, rem);
    c->reqlen = rem;
    return 0;
}

/* interleaved 帧写（4B 头 '$' ch len16 + RTP 包；probe2 实测严格 4 字节） */
static int il_write(int fd, const uint8_t *pkt, int len) {
    uint8_t buf[FRAG_MAX + 16];
    if (len > FRAG_MAX) { errno = EINVAL; return -1; }
    buf[0] = '$'; buf[1] = 0x00;
    buf[2] = (uint8_t)(len >> 8); buf[3] = (uint8_t)(len & 0xFF);
    memcpy(buf + 4, pkt, (size_t)len);
    int total = len + 4;
    const uint8_t *bp = buf;
    /* P9.8（A23，2026-12-13）：写入耐心 20ms→2s + EAGAIN 小睡重试。
     * 弱 WiFi 客户端（手机 RTT ~400ms 实测）TCP 窗口排空要 ~1 RTT，
     * 原 20ms 必满 → 每 AU 写失败 → 500ms 阻塞循环 → 手机收不到完整
     * 帧、超时重连（tinyCam 实测 8 连 8 败，服务端 324× WRITE_FAIL）。
     * 2s 耐心（≈5×最坏 RTT）下慢客户端可排空缓冲；2s 仍满 = 客户端
     * 真断了，照旧 WRITE_FAIL。EAGAIN 时 usleep(5ms) 而非忙等。 */
    int64_t il_deadline = now_us() + 2000000;
    while (total > 0) {
        int w = (int)write(fd, bp, (size_t)total);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (now_us() > il_deadline) return -1;
                usleep(5000);
                continue;
            }
            return -1;
        }
        bp += w; total -= w;
    }
    return 0;
}

/* 一个 NALU -> 单包或 FU-A（probe2 修正后的上限：单包 len<=FRAG_MAX-12，
 * FU-A chunk<=FRAG_MAX-14） */
static int rtp_nalu(int fd, uint8_t *wbuf, uint16_t *seq, uint32_t ts, int mark,
                    const uint8_t *p, size_t len) {
    if (len <= (size_t)(FRAG_MAX - 12)) {
        uint8_t hdr[12];
        hdr[0] = 0x80;
        hdr[1] = (uint8_t)(mark << 7 | 96);
        hdr[2] = (uint8_t)(*seq >> 8); hdr[3] = (uint8_t)(*seq & 0xFF);
        hdr[4] = (uint8_t)(ts >> 24); hdr[5] = (uint8_t)(ts >> 16);
        hdr[6] = (uint8_t)(ts >> 8);  hdr[7] = (uint8_t)(ts & 0xFF);
        hdr[8] = (uint8_t)(SSRC >> 24); hdr[9] = (uint8_t)(SSRC >> 16);
        hdr[10] = (uint8_t)(SSRC >> 8); hdr[11] = (uint8_t)(SSRC & 0xFF);
        memcpy(wbuf, hdr, 12);
        memcpy(wbuf + 12, p, len);
        if (il_write(fd, wbuf, 12 + (int)len) == -1) return -1;
        (*seq)++;
        return 1;
    }
    uint8_t fi = (uint8_t)((p[0] & 0xE0) | 28);
    size_t off = 1;
    int first = 1;
    while (off < len || first) {
        size_t chunk = len - off;
        if (chunk > (size_t)(FRAG_MAX - 14)) chunk = FRAG_MAX - 14;
        int last = (off + chunk >= len);
        uint8_t hdr[14];
        hdr[0] = 0x80;
        hdr[1] = (uint8_t)(mark << 7 | 96);
        hdr[2] = (uint8_t)(*seq >> 8); hdr[3] = (uint8_t)(*seq & 0xFF);
        hdr[4] = (uint8_t)(ts >> 24); hdr[5] = (uint8_t)(ts >> 16);
        hdr[6] = (uint8_t)(ts >> 8);  hdr[7] = (uint8_t)(ts & 0xFF);
        hdr[8] = (uint8_t)(SSRC >> 24); hdr[9] = (uint8_t)(SSRC >> 16);
        hdr[10] = (uint8_t)(SSRC >> 8); hdr[11] = (uint8_t)(SSRC & 0xFF);
        hdr[12] = fi;
        hdr[13] = (uint8_t)(((first ? 0x80 : 0) | (last ? 0x40 : 0)) | (p[0] & 0x1F));
        memcpy(wbuf, hdr, 14);
        memcpy(wbuf + 14, p + off, chunk);
        if (il_write(fd, wbuf, 14 + (int)chunk) == -1) return -1;
        (*seq)++;
        off += chunk;
        first = 0;
    }
    return 0;
}

/* 发一个 AU 给客户端；IDR 前置 SPS/PPS（mid-join 恢复） */
static int au_send(struct rtsp_cli *c, const struct au *a, uint32_t ts) {
    if ((a->is_idr || c->force_sps) && g_enc.sps_len && g_enc.pps_len) {
        if (rtp_nalu(c->fd, c->wbuf, &c->seq, ts, 0, g_enc.sps, g_enc.sps_len) < 0) return -1;
        if (rtp_nalu(c->fd, c->wbuf, &c->seq, ts, 0, g_enc.pps, g_enc.pps_len) < 0) return -1;
    }
    c->force_sps = 0;   /* 强制加入的 SPS/PPS 已前置（仅非 IDR 起播首帧需要） */
    int n_slices = 0;
    for (int i = 0; i < a->n; i++)
        if (a->nal[i].type != 7 && a->nal[i].type != 8) n_slices++;
    int done = 0;
    for (int i = 0; i < a->n; i++) {
        int t = a->nal[i].type;
        if (t == 7 || t == 8) continue;
        done++;
        int mark = (done == n_slices);
        /* off 相对本 AU 的 data[] 起点解析（a = g_enc.latest，静态稳定） */
        if (a->nal[i].off + a->nal[i].len > a->data_len)
            return -1;   /* 越界防护：AU 元数据损坏，拒发 */
        if (rtp_nalu(c->fd, c->wbuf, &c->seq, ts, mark,
                     a->data + a->nal[i].off, a->nal[i].len) < 0)
            return -1;
    }
    return 0;
}

/* RTSP server 线程：poll(lfd + clients) + 15fps 发送节拍 */
static void *rtsp_thread(void *arg) {
    (void)arg;
    int64_t period_us = 1000000 / (int64_t)(g_cfg.fps > 0 ? g_cfg.fps : 15);
    int64_t next_deadline = now_us();

    while (g_running) {
        int64_t now = now_us();
        long tmo = (long)((next_deadline - now + 999) / 1000);
        if (tmo < 0) tmo = 0;
        if (tmo > 50) tmo = 50;

        struct pollfd pfd[17];
        memset(pfd, 0, sizeof pfd);
        pfd[0].fd = g_rtsp.lfd;
        pfd[0].events = POLLIN;
        for (int i = 0; i < g_rtsp.n_cli; i++) {
            pfd[i + 1].fd = g_rtsp.cli[i].fd;
            pfd[i + 1].events = POLLIN;
        }
        int pr = poll(pfd, (nfds_t)(g_rtsp.n_cli + 1), (int)tmo);
        if (pr > 0 && (pfd[0].revents & (POLLIN | POLLHUP))) {
            struct sockaddr_in ca;
            socklen_t cl = sizeof ca;
            int cfd = accept(g_rtsp.lfd, (struct sockaddr *)&ca, &cl);
            if (cfd >= 0 && g_rtsp.n_cli < g_cfg.max_clients) {
                struct rtsp_cli *c = &g_rtsp.cli[g_rtsp.n_cli++];
                memset(c, 0, sizeof *c);
                c->fd = cfd;
                int np = 1;
                setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &np, sizeof np);
                /* P9.8（A23）：弱 WiFi 客户端突发吸收——加大发送缓冲。 */
                int sndbuf = 262144;
                setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
                int fl = fcntl(cfd, F_GETFL, 0);
                fcntl(cfd, F_SETFL, fl | O_NONBLOCK);
                logc(c, "CONNECT");
            } else if (cfd >= 0) {
                log_line("client limit %d reached, refusing", g_cfg.max_clients);
                close(cfd);
            }
        }
        if (pr > 0) {
            for (int i = 0; i < g_rtsp.n_cli; i++) {
                if (!(pfd[i + 1].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                if (g_rtsp.cli[i].reqlen < sizeof g_rtsp.cli[i].reqbuf - 1) {
                    ssize_t r = read(g_rtsp.cli[i].fd,
                                     g_rtsp.cli[i].reqbuf + g_rtsp.cli[i].reqlen,
                                     sizeof g_rtsp.cli[i].reqbuf - 1 - g_rtsp.cli[i].reqlen);
                    if (r < 0) {
                        if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
                        logc(&g_rtsp.cli[i], "READ_ERR");
                        close(g_rtsp.cli[i].fd);
                        for (int j = i; j < g_rtsp.n_cli - 1; j++)
                            g_rtsp.cli[j] = g_rtsp.cli[j + 1];
                        g_rtsp.n_cli--; i--;
                        continue;
                    }
                    if (r == 0) {
                        logc(&g_rtsp.cli[i], "CLOSED");
                        close(g_rtsp.cli[i].fd);
                        for (int j = i; j < g_rtsp.n_cli - 1; j++)
                            g_rtsp.cli[j] = g_rtsp.cli[j + 1];
                        g_rtsp.n_cli--; i--;
                        continue;
                    }
                    g_rtsp.cli[i].reqlen += (size_t)r;
                    g_rtsp.cli[i].reqbuf[g_rtsp.cli[i].reqlen] = 0;
                }
                if (rtsp_handle_request(&g_rtsp.cli[i]) < 0) { i--; continue; }
            }
        }
        /* 发送节拍：最新 AU 广播所有 playing 客户端 */
        now = now_us();
        if (now >= next_deadline) {
            struct au a;
            if (au_latest(&a) == 0 && a.n > 0) {
                for (int i = 0; i < g_rtsp.n_cli; i++) {
                    struct rtsp_cli *c = &g_rtsp.cli[i];
                    if (!c->playing) continue;
                    if (c->blocked_until && now < c->blocked_until) continue;
                    if (c->join_idr) {
                        /* P9.8（A27，2026-12-13 VPU 竞争事故）：
                         * 根因 = 单 VPU 多 MPP 上下文并发（pipe 录像编码器
                         * 活跃时）rtsp 上下文的 type-5 IDR 被饿死（MPP 1.4.0
                         * 用户态与 4.4.194 内核 rk_vcodec 版本不匹配，
                         * SET_IDR_FRAME 被驱动 unknown ioctl 拒绝；软重启/
                         * 断电均不能规避——竞争确定性复现）。生产配置
                         * GOP=1（VPU 仍每帧出 I-slice，只是 type-1 不是
                         * type-5）→ 关键帧判定用 is_intra（IDR 或非 IDR
                         * I-slice），任一关键帧即可干净加入（非 IDR intra
                         * 前置 SPS/PPS）。超时兜底保留作二次保险：
                         *   <3s 无关键帧  等下一关键帧（GOP=1 下 ≤66ms）；
                         *   3s 无关键帧   请求强制 IDR；
                         *   6s 仍无       强制加入当前帧 + SPS/PPS。 */
                        int64_t waited = now - c->play_us;
                        if (a.is_intra) {
                            if (!a.is_idr)
                                logc(c, "join at non-IDR intra (VPU content- "
                                       "starved stream) - SPS/PPS prefixed");
                            c->join_idr = 0;
                            if (!a.is_idr) c->force_sps = 1;
                        } else if (waited > 6000000) {
                            logc(c, "join timeout 6s (no intra) - force join "
                                   "+ SPS/PPS");
                            c->join_idr = 0;
                            c->force_sps = 1;
                        } else {
                            if (waited > 3000000 && !c->idr_req_sent) {
                                logc(c, "join timeout 3s (no intra) - request "
                                       "MPP forced IDR");
                                request_idr("join 3s client waiting for intra");
                                c->idr_req_sent = 1;
                            }
                            continue;
                        }
                    }
                    if (au_send(c, &a, g_rtsp.rtp_ts) < 0) {
                        c->blocked_until = now + 500000;   /* 按客户端背压 */
                        logc(c, "WRITE_FAIL -> blocked 500ms");
                        continue;
                    }
                    c->sent_au++;
                    g_rtsp.total_sent++;
                }
                g_rtsp.rtp_ts += (uint32_t)(RTP_HZ / (uint32_t)g_cfg.fps);
            }
            next_deadline += period_us;
            if (now - next_deadline > 200000) next_deadline = now;   /* 掉拍重同步 */
        }
    }
    return NULL;
}

static int rtsp_listen_init(void) {
    g_rtsp.lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_rtsp.lfd < 0) return -1;
    int one = 1;
    setsockopt(g_rtsp.lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in la = {0};
    la.sin_family = AF_INET;
    la.sin_addr.s_addr = htonl(INADDR_ANY);
    la.sin_port = htons((uint16_t)g_cfg.port);
    if (bind(g_rtsp.lfd, (struct sockaddr *)&la, sizeof la) != 0) {
        log_line("bind :%d FAIL: %s", g_cfg.port, strerror(errno));
        close(g_rtsp.lfd);
        return -1;
    }
    if (listen(g_rtsp.lfd, 8) != 0) {
        close(g_rtsp.lfd);
        return -1;
    }
    char ipstr[32];
    struct in_addr lip = { local_ip() };
    inet_ntop(AF_INET, &lip, ipstr, sizeof ipstr);
    log_line("RTSP listening: rtsp://%s:%d%s (max_clients=%d)",
             ipstr, g_cfg.port, g_cfg.path, g_cfg.max_clients);
    return 0;
}

/* ============================================================
 * 监控线程（60s 周期日志 + RSS 水位 + 编码停摆判死）
 * ——petrel-pipe deadwatch 同款（MPP 1.4.0 每帧泄漏 -> 自退重启）
 * ============================================================ */

static long self_rss_kb(void) {
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return -1;
    char line[256];
    long kb = -1;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "VmRSS:", 6) == 0) { kb = atol(line + 6); break; }
    }
    fclose(f);
    return kb;
}

/* ntfy 静默告警（限频 60s，非阻塞 2s 超时；失败仅日志，不反压） */
static void ntfy_notify(const char *msg) {
    int64_t now = now_us();
    if (now - g_last_ntfy_us < 60000000) return;
    g_last_ntfy_us = now;
    char body[256];
    snprintf(body, sizeof body, "%s %s", APP, msg);
    char req[1024];
    int n = snprintf(req, sizeof req,
        "POST /%s HTTP/1.1\r\nHost: localhost\r\n"
        "Title: Petrel RTSP\r\nPriority: low\r\n"
        "Content-Length: %d\r\nConnection: close\r\n\r\n%s",
        g_cfg.ntfy_topic, (int)strlen(body), body);
    /* 解析 ntfy_url：http://host[:port]（仅明文 HTTP；非 http:// 前缀
     * 回退 127.0.0.1:8080）。host 为 IP 直接 inet_pton；主机名解析
     * 失败同样回退 127.0.0.1（本地 ntfy 场景最常见） */
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(0x7F000001);   /* 默认 127.0.0.1:8080 */
    sa.sin_port = htons(8080);
    const char *u = g_cfg.ntfy_url;
    if (strncmp(u, "http://", 7) == 0) {
        u += 7;
        int port = 8080;
        const char *slash = strchr(u, '/');
        size_t hostlen = slash ? (size_t)(slash - u) : strlen(u);
        char host[64] = {0};
        if (hostlen >= sizeof host) hostlen = sizeof host - 1;
        memcpy(host, u, hostlen);
        char *colon = strchr(host, ':');
        if (colon) {
            *colon = 0;
            int p = atoi(colon + 1);
            if (p > 0 && p < 65536) port = p;
        }
        struct in_addr ia;
        if (inet_pton(AF_INET, host, &ia) == 1) {
            sa.sin_addr = ia;
        } else {
            struct hostent *he = gethostbyname(host);
            if (he && he->h_addrtype == AF_INET)
                sa.sin_addr = *(struct in_addr *)he->h_addr_list[0];
        }
        sa.sin_port = htons((uint16_t)port);
    } else {
        log_line("ntfy: url 非 http:// 前缀，回退 127.0.0.1:8080");
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;
    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0)
        (void)!write(fd, req, (size_t)n);
    close(fd);
}

static void *monitor_thread(void *arg) {
    (void)arg;
    int64_t cycle_us = (int64_t)g_cfg.log_interval_sec * 1000000;
    int64_t next_log = now_us() + cycle_us;
    while (g_running) {
        sleep(5);
        if (!g_running) break;
        /* 编码停摆判死（同 pipe deadwatch：曾出包但 30s 无包） */
        if (g_enc.frames_enc > 0) {
            int64_t age = now_us() - g_enc.last_pkt_us;
            if (age > 30 * 1000000) {
                log_line("PIPELINE DEAD: no encoded packet for %lld ms"
                         " -> exiting(1) for supervisor restart", (long long)age);
                ntfy_notify("pipeline dead (encode stall), restarting");
                g_pipeline_dead = 1;
                g_running = 0;
                break;
            }
        }
        /* P9.8（A27）：编码器无 IDR 告警 + 强制 IDR。有编码输出但 10s 无
         * IDR = GOP/IDR 机制失效（VPU/MPP 异常，NPU AUTO REBOOT 后实测）；
         * 请求一次强制 IDR 尝试恢复（下一帧 intra），新客户端靠 3s/6s join
         * 兜底。边缘告警：恢复出 IDR 后重新计数。 */
        {
            /* 无 IDR 三级升级自愈（NPU AUTO REBOOT 后 VPU GOP 卡死实测：
             * 每个新 MPP 上下文只出 warmup 1 个 IDR，此后恒 P 帧；
             * MPP_ENC_SET_IDR_FRAME 亦不被 VPU 执行 → 逐级升级）。
             * 恢复出 IDR 后 stage 清零。 */
            static int no_idr_stage = 0;
            int64_t intra_age_ms = 0;
            pthread_mutex_lock(&g_enc.lock);
            if (g_enc.last_intra_us > 0)
                intra_age_ms = (now_us() - g_enc.last_intra_us) / 1000;
            pthread_mutex_unlock(&g_enc.lock);
            if (g_enc.frames_enc > 100 && intra_age_ms > 10000) {
                if (no_idr_stage == 0) {
                    log_line("ENC NO INTRA: last_intra_age=%lld ms (encoder "
                             "emitting no keyframes? VPU/MPP) - L1: request "
                             "forced IDR", (long long)intra_age_ms);
                    ntfy_notify("encoder not emitting keyframes (clients degraded)");
                    request_idr("no-intra 10s watchdog L1");
                    no_idr_stage = 1;
                } else if (no_idr_stage == 1 && intra_age_ms > 25000) {
                    /* L2 仅告警：MPP_ENC_SET_CFG 运行时重配已实测
                     * free():invalid pointer 崩溃（MPP 2020 库与
                     * rk_vcodec 驱动不兼容），不可用。 */
                    log_line("ENC NO INTRA L2: %lld ms, forced-IDR ineffective "
                             "(driver rejects: dmesg unknown vpu ioctl) - "
                             "check VPU context contention / driver version",
                             (long long)intra_age_ms);
                    no_idr_stage = 2;
                } else if (no_idr_stage == 2 && intra_age_ms > 60000) {
                    log_line("ENC NO INTRA L3: %lld ms - encoder emitting no "
                             "keyframes for over a minute; stream undecodable, "
                             "check VPU contention", (long long)intra_age_ms);
                    ntfy_notify("VPU encoder emitting no keyframes (stream undecodable)");
                    no_idr_stage = 3;
                }
            } else {
                if (no_idr_stage >= 2)
                    log_line("ENC INTRA RECOVERED after no-intra escalation "
                             "(age=%lld ms)", (long long)intra_age_ms);
                no_idr_stage = 0;
            }
        }
        /* P9.8（A27，2026-12-13 事故）：media 停摆自愈。
         * 重启后的进程曾出现：编码/合成正常（encode_ok 递增、RSS 爬升）
         * 但 RTSP 发送路径停摆（strace 0 sendto，客户端 0 字节，
         * 控制面 CONNECT/PLAY 仍 200）。检测：有 playing 客户端且
         * total_sent 30s 零增长 -> 判定发送侧停摆，自退由 systemd
         * 拉起（客户端自下一 IDR 重新加入）。 */
        {
            static uint64_t last_sent = 0;
            static int64_t stagnant_since_us = 0;
            int np = 0;
            for (int i = 0; i < g_rtsp.n_cli; i++)
                if (g_rtsp.cli[i].playing) np++;
            uint64_t ts = g_rtsp.total_sent;
            if (np > 0) {
                if (ts != last_sent) { last_sent = ts; stagnant_since_us = 0; }
                else if (stagnant_since_us == 0) {
                    stagnant_since_us = now_us();
                } else if (now_us() - stagnant_since_us > 30 * 1000000) {
                    log_line("MEDIA STALL: %d playing client(s), total_sent=%llu "
                             "unchanged for 30s -> exiting(1) for systemd restart",
                             np, (unsigned long long)ts);
                    ntfy_notify("media send stall (clients starving), restarting");
                    g_pipeline_dead = 1;
                    g_running = 0;
                    break;
                }
            } else {
                last_sent = ts;
                stagnant_since_us = 0;
            }
        }
        /* RSS 水位（MPP 1.4.0 每帧泄漏 ~256B，自退重启回收） */
        long rss = self_rss_kb();
        if (rss > (long)g_cfg.mem_limit_mb * 1024) {
            log_line("MEM LEAK GUARD: RSS=%ld kB > %d MB -> exiting(1) for restart",
                     rss, g_cfg.mem_limit_mb);
            ntfy_notify("memory ceiling hit, self-restart");
            g_mem_leak = 1;
            g_running = 0;
            break;
        }
        if (now_us() < next_log) continue;
        next_log += cycle_us;

        /* cycle60s 周期日志（§4.6 格式） */
        int64_t run_ms = (now_us() - g_start_us) / 1000;
        double fps_out = g_compose_n * 1000.0 / (run_ms > 0 ? run_ms : 1);
        pthread_mutex_lock(&g_sync_lock);
        int hn = g_sync_hist_n;
        for (int i = 0; i < hn; i++) g_sync_hist[i] = g_sync_hist[(g_sync_hist_pos - hn + i + SYNC_HIST_N) % SYNC_HIST_N];
        g_sync_hist_n = 0;
        g_sync_hist_pos = 0;
        pthread_mutex_unlock(&g_sync_lock);
        double davg = 0, dmax = 0, dp99 = 0;
        if (hn > 0) {
            for (int i = 0; i < hn; i++) {
                if ((double)g_sync_hist[i] > dmax) dmax = g_sync_hist[i];
                davg += (double)g_sync_hist[i];
                uint32_t v = g_sync_hist[i];
                int j = i - 1;
                while (j >= 0 && g_sync_hist[j] > v) { g_sync_hist[j + 1] = g_sync_hist[j]; j--; }
                g_sync_hist[j + 1] = v;
            }
            davg /= hn;
            dp99 = (double)g_sync_hist[(int)(hn * 0.99)];
        }
        int n_playing = 0;
        for (int i = 0; i < g_rtsp.n_cli; i++)
            if (g_rtsp.cli[i].playing) n_playing++;
        uint64_t sq0 = 0, sq1 = 0;
        pthread_mutex_lock(&g_src[0].lock); sq0 = g_src[0].seq;
        pthread_mutex_unlock(&g_src[0].lock);
        pthread_mutex_lock(&g_src[1].lock); sq1 = g_src[1].seq;
        pthread_mutex_unlock(&g_src[1].lock);
        log_line("cycle%ds: clients=%d/%d out=%dx%d@%.1ffps bitrate=%dkbps "
                 "rga_blit ok/fail=%llu/%llu blit_avg=%.2fms encode ok/err=%llu/%llu "
                 "sync_diff n=%d avg=%.0fms max=%.0fms p99=%.0fms "
                 "src rgb seq=%llu nir seq=%llu rss=%ldkB",
                 g_cfg.log_interval_sec, n_playing, g_rtsp.n_cli,
                 g_cfg.out_w, g_cfg.out_h, fps_out, g_cfg.bitrate_kbps,
                 (unsigned long long)g_blit_ok, (unsigned long long)g_blit_fail,
                 g_blit_ok ? (double)g_blit_time_us / (double)g_blit_ok / 1000.0 : 0.0,
                 (unsigned long long)g_enc.frames_enc, (unsigned long long)g_enc.enc_err,
                 hn, davg, dmax, dp99,
                 (unsigned long long)sq0, (unsigned long long)sq1, rss);
    }
    return NULL;
}

/* ============================================================
 * 统计 UDS（/run/petrel/rtsp.sock，PRT_STATS 风格，供 sampler 采样）
 * ============================================================ */

static void *stats_uds_thread(void *arg) {
    (void)arg;
    char sockpath[128] = "/run/petrel/rtsp.sock";
    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0) return NULL;
    unlink(sockpath);
    struct sockaddr_un au;
    memset(&au, 0, sizeof au);
    au.sun_family = AF_UNIX;
    snprintf(au.sun_path, sizeof au.sun_path, "%s", sockpath);
    if (bind(lfd, (struct sockaddr *)&au, sizeof au) != 0 || listen(lfd, 4) != 0) {
        log_line("stats uds bind %s FAIL: %s", sockpath, strerror(errno));
        close(lfd);
        return NULL;
    }
    log_line("stats uds listening on %s", sockpath);
    struct timeval tv = { 2, 0 };
    setsockopt(lfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    while (g_running) {
        struct pollfd pf = { lfd, POLLIN, 0 };
        int pr = poll(&pf, 1, 500);
        if (pr <= 0) continue;
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) continue;
        setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        uint8_t hdr[5] = {0};
        size_t have = 0;
        while (have < 5) {
            ssize_t r = recv(cfd, hdr + have, 5 - have, 0);
            if (r <= 0) break;
            have += (size_t)r;
        }
        if (have == 5 && hdr[0] == PRT_STATS) {
            int64_t run_ms = (now_us() - g_start_us) / 1000;
            double fps_out = g_compose_n * 1000.0 / (run_ms > 0 ? run_ms : 1);
            int n_playing = 0;
            for (int i = 0; i < g_rtsp.n_cli; i++)
                if (g_rtsp.cli[i].playing) n_playing++;
            long rss = self_rss_kb();
            uint64_t sq0 = 0, sq1 = 0, ff0 = 0, ff1 = 0;
            pthread_mutex_lock(&g_src[0].lock);
            sq0 = g_src[0].seq; ff0 = g_src[0].consec_fail;
            pthread_mutex_unlock(&g_src[0].lock);
            pthread_mutex_lock(&g_src[1].lock);
            sq1 = g_src[1].seq; ff1 = g_src[1].consec_fail;
            pthread_mutex_unlock(&g_src[1].lock);
            int64_t lidr_age_ms = 0, lintra_age_ms = 0;
            pthread_mutex_lock(&g_enc.lock);
            if (g_enc.last_idr_us > 0)
                lidr_age_ms = (now_us() - g_enc.last_idr_us) / 1000;
            if (g_enc.last_intra_us > 0)
                lintra_age_ms = (now_us() - g_enc.last_intra_us) / 1000;
            pthread_mutex_unlock(&g_enc.lock);
            char payload[1024];
            int plen = snprintf(payload, sizeof payload,
                "{\"ok\":true,\"service\":\"petrel-rtsp\","
                "\"clients\":%d,\"clients_playing\":%d,"
                "\"out_width\":%d,\"out_height\":%d,\"fps\":%d,"
                "\"fps_actual\":%.2f,"
                "\"frames_composed\":%llu,\"blit_ok\":%llu,\"blit_fail\":%llu,"
                "\"encode_ok\":%llu,\"encode_err\":%llu,"
                "\"src_rgb_seq\":%llu,\"src_nir_seq\":%llu,"
                "\"src_rgb_consec_fail\":%llu,\"src_nir_consec_fail\":%llu,"
                "\"rss_kb\":%ld,\"last_idr_age_ms\":%lld,\"last_intra_age_ms\":%lld,\"pipeline_dead\":%s}",
                g_rtsp.n_cli, n_playing,
                g_cfg.out_w, g_cfg.out_h, g_cfg.fps, fps_out,
                (unsigned long long)g_compose_n,
                (unsigned long long)g_blit_ok, (unsigned long long)g_blit_fail,
                (unsigned long long)g_enc.frames_enc, (unsigned long long)g_enc.enc_err,
                (unsigned long long)sq0, (unsigned long long)sq1,
                (unsigned long long)ff0, (unsigned long long)ff1,
                rss, (long long)lidr_age_ms, (long long)lintra_age_ms, g_pipeline_dead ? "true" : "false");
            uint8_t out[5 + 1024];
            out[0] = PRT_STATS;
            out[1] = (plen >> 24) & 0xff; out[2] = (plen >> 16) & 0xff;
            out[3] = (plen >> 8) & 0xff; out[4] = plen & 0xff;
            memcpy(out + 5, payload, (size_t)plen);
            ssize_t off = 0;
            while (off < (ssize_t)(5 + plen)) {
                ssize_t w = send(cfd, out + off, (size_t)(5 + plen - off), 0);
                if (w <= 0) break;
                off += w;
            }
        }
        close(cfd);
    }
    close(lfd);
    unlink(sockpath);
    return NULL;
}

/* ============================================================
 * main：初始化 + 合成/编码节拍
 * ============================================================ */

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    setvbuf(stdout, NULL, _IONBF, 0);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);
    srand((unsigned)now_us());
    g_start_us = now_us();

    /* --- 配置 --- */
    const char *cfg_path = "/opt/petrel/config/config.local.yaml";
    cconfig_t *cfg = cconfig_load(cfg_path);
    if (!cfg)
        log_line("config %s load FAIL（使用全默认值继续）", cfg_path);
    g_cfg.port = (int)cconfig_geti(cfg, "rtsp.port", 8554);
    snprintf(g_cfg.path, sizeof g_cfg.path, "%s",
             cconfig_get(cfg, "rtsp.path", "/combined"));
    g_cfg.fps = (int)cconfig_geti(cfg, "rtsp.fps", 15);
    g_cfg.out_w = (int)cconfig_geti(cfg, "rtsp.out_width", 640);
    g_cfg.out_h = (int)cconfig_geti(cfg, "rtsp.out_height", 960);
    g_cfg.bitrate_kbps = (int)cconfig_geti(cfg, "rtsp.bitrate_kbps", 2000);
    g_cfg.gop = (int)cconfig_geti(cfg, "rtsp.gop", 30);
    g_cfg.max_sync_diff_ms = (int)cconfig_geti(cfg, "rtsp.max_sync_diff_ms", 100);
    g_cfg.max_clients = (int)cconfig_geti(cfg, "rtsp.max_clients", 4);
    g_cfg.log_interval_sec = (int)cconfig_geti(cfg, "rtsp.log_interval_sec", 60);
    g_cfg.src_w = cconfig_geti(cfg, "capture.width", 640);
    g_cfg.src_h = cconfig_geti(cfg, "capture.height", 480);
    g_cfg.stall_ms = (int)cconfig_geti(cfg, "rtsp.stall_ms", 3000);
    snprintf(g_cfg.ntfy_topic, sizeof g_cfg.ntfy_topic, "%s",
             cconfig_get(cfg, "ntfy.topic", "petrel-nvr"));
    snprintf(g_cfg.ntfy_url, sizeof g_cfg.ntfy_url, "%s",
             cconfig_get(cfg, "ntfy.url", "http://127.0.0.1:8080"));
    g_cfg.mem_limit_mb = (int)cconfig_geti(cfg, "rtsp.mem_limit_mb", 300);
    snprintf(g_cfg.compositor, sizeof g_cfg.compositor, "%s",
             cconfig_get(cfg, "rtsp.compositor", "rga"));
    g_cfg.cpu_compose = (strcmp(g_cfg.compositor, "cpu") == 0);
    if (cfg) cconfig_free(cfg);
    if (g_cfg.cpu_compose)
        log_line("WARN: compositor=cpu —— A19 A/B 对照测试模式（生产禁用，"
                 "CPU 软合成 ~50x 慢，RTSP 将欠帧）");

    if (g_cfg.out_w % 2 || g_cfg.out_h % 2 || g_cfg.out_w < 16 || g_cfg.out_h < 16) {
        log_line("FATAL: out %dx%d 非法（须偶数 >=16）", g_cfg.out_w, g_cfg.out_h);
        return 2;
    }
    if (g_cfg.out_h / 2 != g_cfg.src_h)
        log_line("WARN: out_h/2=%d != src_h=%ld（非 1:1 拼接，RGA 缩放）",
                 g_cfg.out_h / 2, (long)g_cfg.src_h);

    log_line("%s starting: out=%dx%d@%d CBR %dkbps GOP%d port=%d path=%s "
             "src=%ldx%ld stall=%dms",
             APP, g_cfg.out_w, g_cfg.out_h, g_cfg.fps, g_cfg.bitrate_kbps,
             g_cfg.gop, g_cfg.port, g_cfg.path, g_cfg.src_w, g_cfg.src_h,
             g_cfg.stall_ms);

    /* --- RGA 合成器（自检先于一切 MPP，hwpipe 铁律） --- */
    if (comp_init() != 0) return 3;

    /* --- 源帧缓存（双槽 DMA：c_RkRgaGetAllocBuffer 需 RGA 已 init；
     * DMA 源 blit 用——本板 sysmem 源实测不可用） --- */
    size_t src_sz = (size_t)g_cfg.src_w * g_cfg.src_h * 3 / 2;
    for (int i = 0; i < 2; i++) {
        struct src *s = &g_src[i];
        snprintf(s->cam, sizeof s->cam, "%s", i == 0 ? "rgb" : "nir");
        pthread_mutex_init(&s->lock, NULL);
        s->buf_sz = src_sz;
        s->latest = 0;
        for (int k = 0; k < 2; k++) {
            if (c_RkRgaGetAllocBuffer(&s->bo[k], g_cfg.src_w, g_cfg.src_h, 12) != 0) {
                log_line("src %s slot%d DMA alloc FAIL", s->cam, k);
                return 2;
            }
            c_RkRgaGetMmap(&s->bo[k]);
            c_RkRgaGetBufferFd(&s->bo[k], &s->fd[k]);
            if (s->fd[k] < 0 || !s->bo[k].ptr) { log_line("src slot fd/mmap FAIL"); return 2; }
        }
        log_line("src %s ready: 2 DMA slots (fd=%d/%d)", s->cam, s->fd[0], s->fd[1]);
    }
    if (comp_selfcheck() != 0) return 4;

    /* --- MPP 编码器（init 失败走显式 destroy 后 exit——hwpipe 同款，
     * 不触发 R6 静态析构路径） --- */
    if (enc_init() != 0) {
        if (g_enc.ctx) {
            mpp_destroy(g_enc.ctx);
            g_enc.ctx = NULL;
        }
        return 5;
    }

    /* --- 编码预热：黑帧编码拿 SPS/PPS（SDP sprop 需在 DESCRIBE 前就绪；
     * RTSP 监听在 warmup 后才启动） --- */
    log_line("warmup: encoding 3 black frames for SPS/PPS...");
    for (int i = 0; i < 3; i++) {
        half_black(i % 2, 0);
        half_black(i % 2, 1);
        enc_one(i % 2, 0, 0);
    }
    if (!g_enc.sps_len || !g_enc.pps_len) {
        log_line("FATAL: SPS/PPS 未产出（sps=%zu pps=%zu）",
                 g_enc.sps_len, g_enc.pps_len);
        mpp_destroy(g_enc.ctx);
        return 6;
    }
    log_line("SPS/PPS ready: sps=%zuB pps=%zuB", g_enc.sps_len, g_enc.pps_len);
    build_sdp();

    /* --- RTSP 监听（SPS/PPS 就绪后才对外） --- */
    if (rtsp_listen_init() != 0) return 7;

    pthread_t pull_th[2], rtsp_th, mon_th, stats_th;
    static struct pull_arg pa[2];   /* 静态：&pa[i] 各自稳定，线程启动前不释放 */
    for (int i = 0; i < 2; i++) {
        pa[i].idx = i;
        if (pthread_create(&pull_th[i], NULL, pull_thread, &pa[i]) != 0) {
            log_line("pull thread %s create FAIL", g_src[i].cam);
            return 8;
        }
    }
    if (pthread_create(&rtsp_th, NULL, rtsp_thread, NULL) != 0) return 8;
    if (pthread_create(&mon_th, NULL, monitor_thread, NULL) != 0) return 8;
    if (pthread_create(&stats_th, NULL, stats_uds_thread, NULL) != 0) return 8;
    log_line("all threads up, compose loop start");

    /* --- 合成+编码节拍（15fps；probe1：blit 1.25ms + enc 9.1ms，
     * 66ms 预算裕度 ~6x） --- */
    int64_t period_us = 1000000 / (int64_t)g_cfg.fps;
    int64_t next = now_us() + period_us;

    while (g_running) {
        /* 1) 取两路 latest + stale 判定。
         * 锁内做 blit：RGA 同步读 latest，读完整路解锁——拉帧线程的
         * 下一帧写另一槽（双槽轮转，见 pull_thread 发布逻辑），两线程
         * 永不同时读写同一 buffer。锁窗口 = blit ~1.3ms，15fps 拉帧
         * （66ms/次）无饥饿。 */
        struct src *r = &g_src[0], *n = &g_src[1];
        static int rgb_was_lost = 0, nir_was_lost = 0;   /* 跳变日志 */
        int rgb_lost = 0, nir_lost = 0;
        uint64_t sq_r = 0, sq_n = 0;
        uint64_t ts_r_ns = 0, ts_n_ns = 0;   /* 真实采集时刻（sync_diff 用） */

        /* 2) 合成（每半区：同一次持锁内做 stale 判定 + RGA 同步 blit——
         * 锁内读 latest 槽 index 并 blit，读完整段才解锁，与拉帧线程的
         * 持锁发布互斥；stale 判定与 blit 同锁窗口，消除"判定到 blit 之间
         * latest 槽被换"的竞态。锁窗口 = blit ~1.3ms，15fps 拉帧 66ms/次
         * 无饥饿。） */
        int slot = g_comp.slot;
        g_comp.slot = (g_comp.slot + 1) % 2;
        {
            int rc = 0;
            int64_t t0 = now_us();   /* 单帧合成计时（两半区，A19 证据②） */
            pthread_mutex_lock(&r->lock);
            if (r->have) {
                uint64_t age = (uint64_t)(now_us() - (int64_t)r->last_ok_us);
                if (age <= (uint64_t)g_cfg.stall_ms * 1000) {
                    rc = compose_half(slot, 0, r, r->latest);   /* 持锁 blit 当前 latest 槽 */
                    sq_r = r->seq;
                    ts_r_ns = r->ts_rt_ns;
                } else {
                    rgb_lost = 1;
                }
            } else {
                rgb_lost = 1;
            }
            pthread_mutex_unlock(&r->lock);
            pthread_mutex_lock(&n->lock);
            if (n->have) {
                uint64_t age = (uint64_t)(now_us() - (int64_t)n->last_ok_us);
                if (age <= (uint64_t)g_cfg.stall_ms * 1000) {
                    rc |= compose_half(slot, 1, n, n->latest);
                    sq_n = n->seq;
                    ts_n_ns = n->ts_rt_ns;
                } else {
                    nir_lost = 1;
                }
            } else {
                nir_lost = 1;
            }
            pthread_mutex_unlock(&n->lock);
            g_blit_time_us += (uint64_t)(now_us() - t0);
            /* 源状态跳变日志（健康<->丢失各一次；持续期间不刷屏，
             * 持续时长由 cycle60s 的 src_*_seq 冻结体现） */
            if (rgb_lost && !rgb_was_lost)
                log_line("rgb SIGNAL LOST -> top half degraded (black + overlay)");
            if (!rgb_lost && rgb_was_lost)
                log_line("rgb RECOVERED -> top half restored");
            if (nir_lost && !nir_was_lost)
                log_line("nir SIGNAL LOST -> bottom half degraded (black + overlay)");
            if (!nir_lost && nir_was_lost)
                log_line("nir RECOVERED -> bottom half restored");
            rgb_was_lost = rgb_lost;
            nir_was_lost = nir_lost;
            if (rgb_lost) half_black(slot, 0);
            if (nir_lost) half_black(slot, 1);
            if (rc != 0) {
                g_blit_fail++;
                log_line("compose blit fail slot=%d rc=%d", slot, rc);
                goto pace;   /* 失败帧跳过编码，保持节拍（不热循环） */
            }
            g_blit_ok++;
        }

        /* 3) 编码（E1：enc_one 内 mpp_frame_set_buffer 切到当前 slot） */
        enc_one(slot, sq_r, sq_n);
        g_compose_n++;

        /* 4) sync_diff 采样（两路 latest 的真实采集时刻差 |Δts| ms；
         * 两路 pipe 各自 DQBUF 时刻，同钟域 CLOCK_REALTIME） */
        if (ts_r_ns && ts_n_ns) {
            uint64_t d = ts_r_ns >= ts_n_ns ? ts_r_ns - ts_n_ns : ts_n_ns - ts_r_ns;
            uint32_t dms = (uint32_t)(d / 1000000);
            if (dms > 60000) dms = 60000;   /* 饱和防时钟跳变污染统计 */
            pthread_mutex_lock(&g_sync_lock);
            g_sync_hist[g_sync_hist_pos] = dms;
            g_sync_hist_pos = (g_sync_hist_pos + 1) % SYNC_HIST_N;
            if (g_sync_hist_n < SYNC_HIST_N) g_sync_hist_n++;
            pthread_mutex_unlock(&g_sync_lock);
            /* P9.8 (PRD 16.8/16.9 A28): 连续超差告警。双源健康时
             * sync_diff 上界由帧率失配决定（RGB 16fps 帧距 62ms + USB
             * 抖动）；持续超 max_sync_diff_ms 说明两路采集异常——边缘
             * 告警：连续 >=30 帧(2s)超差打一次 WARN，恢复清零。不触发
             * 降级（降级仅由 stall_ms 单源丢失驱动，PRD 16.5）。 */
            if (dms > (uint32_t)g_cfg.max_sync_diff_ms) {
                if (++g_sync_over_run >= 30) {
                    log_line("SYNC DIFF over %dms for >=2s (d=%ums) - "
                             "sources desync (no degradation; stall_ms only)",
                             g_cfg.max_sync_diff_ms, (unsigned)dms);
                    g_sync_over_run = 0;
                }
            } else if (g_sync_over_run) {
                g_sync_over_run = 0;
            }
        }

        /* 5) pacing */
        pace:
        next += period_us;
        int64_t remain = next - now_us();
        if (remain < 1000) {
            next = now_us() + period_us;     /* 掉拍重同步 */
            remain = next - now_us();
        }
        if (remain > 0) {
            struct timespec ts = { (time_t)(remain / 1000000),
                                   (long)(remain % 1000000) * 1000 };
            nanosleep(&ts, NULL);
        }
    }

    /* --- 收尾：join 全部线程 -> _exit（R6：MPP 静态析构 abort，不 exit；
     * 与 petrel-pipe 语义一致——长驻进程靠 _exit，内核回收资源；
     * 不做显式 mpp_destroy：P8.2 实证显式 uninit 用于避免僵尸线程，
     * 本进程退出路径同 petrel-pipe 的 hwpipe_uninit 可选；此处保守
     * 只 join 用户线程后 _exit，systemd 超时 SIGKILL 兜底） --- */
    for (int i = 0; i < 2; i++) pthread_join(pull_th[i], NULL);
    pthread_join(rtsp_th, NULL);
    pthread_join(mon_th, NULL);
    pthread_join(stats_th, NULL);
    if (g_rtsp.lfd >= 0) close(g_rtsp.lfd);
    log_line("shutting down: composed=%llu blit ok/fail=%llu/%llu "
             "enc ok/err=%llu/%llu total_sent_au=%llu",
             (unsigned long long)g_compose_n,
             (unsigned long long)g_blit_ok, (unsigned long long)g_blit_fail,
             (unsigned long long)g_enc.frames_enc, (unsigned long long)g_enc.enc_err,
             (unsigned long long)g_rtsp.total_sent);
    fflush(stderr);
    _exit((g_pipeline_dead || g_mem_leak) ? 1 : 0);
}
