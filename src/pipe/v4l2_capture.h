/*
 * v4l2_capture — 单路 MJPG 采集（P1）
 *
 * - by-id 设备路径（禁止 /dev/videoN）
 * - 能力探测：格式/分辨率/帧率白名单
 * - MMAP 环形缓冲（nbuf 个 DMA 缓冲）
 * - 断连重连：DQBUF 硬错误 或 看门狗（无帧超时）→ close/reopen 循环
 * - 统计：帧数/丢帧/重连/错误/FPS/最近帧年龄/USB 带宽
 *
 * 单线程 poll 模型：poll(video_fd 可读 | UDS)；DQBUF 处理采集，UDS 处理 stats/ping。
 * 本模块 P1 只把帧留在环形缓冲内（供 P3 接入硬件管线），不落盘。
 */
#ifndef PETREL_V4L2_CAPTURE_H
#define PETREL_V4L2_CAPTURE_H

#include <stdint.h>
#include <sys/types.h>
#include <time.h>

#include "cconfig.h"

#define V4L2_MAX_BUFS 16

typedef struct {
    char  devpath[256];        /* by-id 全路径 */
    char  cam[16];             /* 相机名 rgb/nir（定位 cameras.<cam>.controls 配置段） */
    uint32_t width, height;
    uint32_t fps;
    int     nbuf;

    int    fd;                 /* <0 = 未打开 */
    void  *base;               /* MMAP 基址 */
    size_t bufsz;
    struct {
        int  idx;
        void *ptr;
        size_t len;
        int   queued;
    } bufs[V4L2_MAX_BUFS];

    /* 统计 */
    uint64_t frames_captured;
    uint64_t frames_dropped;   /* 环形缓冲满时覆盖旧帧 */
    uint64_t reconnects;
    uint64_t errors;
    uint64_t usb_resets;       /* UVC 僵尸 USB 复位次数（main.c 维护，stats 可观测） */
    struct timespec t_open;    /* 本段连接起始 */
    struct timespec t_last_frame;
    int    have_last;
    /* 帧定格看门狗：与"上一帧"字节比对（MJPG 未压缩域，2026-12-28 实证：
     * 健康相机 MJPG 帧帧字节不同——传感器噪声；驱动定格 = 重发同一帧缓存
     * → 字节逐帧相同）。t_last_distinct 仅在内容变化时更新（首帧=段起点），
     * 无不同帧 ≥ no_frame_reset_sec 由 main.c 升级 USB 复位。 */
    struct timespec t_last_distinct;
    char  *prev_frame;         /* 上一帧 MJPG 内容副本（heap；close/release 释放） */
    size_t prev_frame_len;
    /* V1.1 Probe-3：最近一帧的双时间戳（PRT_REQUEST_OVERLAY 应答头）。
     * t_v4l2_frame = v4l2_buffer.timestamp（驱动硬件时间戳，帧采集时刻）；
     * t_rt_frame   = DQBUF 返回时刻的 CLOCK_REALTIME（主机墙钟，与 detector/
     * rtsp 同一时钟域，可直接算 RTT/配对延迟）。 */
    struct timespec t_v4l2_frame;
    struct timespec t_rt_frame;

    /* 看门狗：超过该毫秒数无新帧视为断连 */
    int    watchdog_ms;

    /* 最新帧槽（环形）：P3 从此取帧；P1 仅暴露统计 */
    int    latest_idx;

    /* P3 帧钩子：DQBUF 与 QBUF 之间回调（解码侧）。NULL = 不消费。
     * 契约：回调不得长阻塞（> 1 帧间隔）——hwpipe_feed 是阻塞解码，
     * 主循环用 frame_sink_busy 背压（busy 超限时 DQBUF 跳过，帧留在
     * 驱动队列，由 V4L2 侧自然丢帧）。 */
    void (*frame_sink)(void *user, const void *data, size_t len);
    void *frame_sink_user;
    int   frame_sink_busy;      /* 主循环维护：正在消费中的帧数 */
} v4l2_cap_t;

/*
 * 能力探测（只读，不启动采集）。
 * 返回 0 = 找到 width×height MJPG 且 fps 在白名单内；
 * 非 0 = 不满足（detail 输出缺失项）。probe 字符串输出到 detail（buf 足够大）。
 */
int v4l2_probe(const char *devpath, uint32_t width, uint32_t height,
               uint32_t fps, char *detail, size_t detail_sz);

/* 打开设备 + 配置 MMAP + STREAMON。失败返回 -1。
 * cfg 用于 cameras.<cam>.controls.<name> 控制段（可为 NULL = 不下发控制）。 */
int  v4l2_cap_open(v4l2_cap_t *cap, const cconfig_t *cfg);
/* 停止采集并关闭 fd（幂等）。 */
void v4l2_cap_close(v4l2_cap_t *cap);

/*
 * 一次 DQBUF/QUEUE 处理（非阻塞，poll 已确认可读）。
 * 返回：0 = 取到一帧；-1 = 硬错误（应重连）；-2 = 无帧（EAGAIN，正常）。
 */
int  v4l2_cap_dqbuf(v4l2_cap_t *cap);

/* 看门狗检查：距最近帧超过 watchdog_ms 返回 1（应重连），否则 0。 */
int  v4l2_cap_watchdog(v4l2_cap_t *cap);

/* 计算当前段 FPS（基于 frames_captured 增量，调用方维护上次值；此处给会话平均）。 */
double v4l2_cap_fps(const v4l2_cap_t *cap);

/* 最近帧年龄（ms）；无帧返回 -1。 */
long v4l2_cap_last_frame_age_ms(const v4l2_cap_t *cap);

/* USB 带宽检查：读 by-id 设备及其父级 hub 的 bwalloc/bwused（µframe 单位），
 * 输出到 detail。找不到设备返回 -1。 */
int v4l2_usb_bw_report(const char *devpath, char *detail, size_t detail_sz);

/* 由 by-id 路径解析该相机的 USB 设备 sysfs 目录
 * （/sys/bus/usb/devices/<portpath>，如 .../4-1）。成功 0，失败 -1
 * （设备未接 / 无 sysfs 映射）。UVC 僵尸 USB 复位（main.c 看门狗）用。 */
int v4l2_cap_usb_sysdir(const char *devpath, char *out, size_t outsz);

#endif
