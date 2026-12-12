/*
 * hwpipe — 全硬件视频管线（P3）：MPP MJPEG 解码 -> RGA NV16->NV12 ->
 * RGA 绿框 -> MPP H.264 硬编（E1 零拷贝 import RGA fd）。
 *
 * 每帧一次 feed()：解码一帧 MJPG；若解码器就绪，转换+画框+编码一帧。
 *
 * 线程模型（P9.6a，2026-12-11）：feed 由主线程调用；UDS 服务线程（main.c
 * uds_thread）经 hwpipe_lock/hwpipe_unlock + 下列"需持锁"函数访问。
 * 锁序约定：任何调用**不得同时持有** hwpipe 锁与 recorder 锁（feed 先锁内
 * 取包、锁外才 recorder_feed；UDS 先锁内取 enc_hdr、锁外才 recorder_start）。
 *
 * 已实证基础（hwpipe_live_probe.c / hwpipe_probe.c，HARDWARE_COMPATIBILITY.md §14）：
 *   - MPP MJPEG 解码输出 NV16 (MPP_FMT_YUV422SP)，DRM buffer
 *   - RGA NV16->NV12 blit 2.9ms；4 段 RGBA->NV12 画真绿框 6.5ms
 *     （本板 librga RGBA->NV12 逐字节直通：NV12.B=V, G=Y, R=U）
 *   - mpp_buffer_import(MPP_BUFFER_TYPE_EXT_DMA, rga_fd) 直进编码器（零拷贝）
 *   - 编码器成熟模式：一次 put_frame + 恰好一次 get_packet（&packet 传址）。
 *     切勿 while(!eos) 循环取包（eos 仅流结束为真，中途永久阻塞）。
 *   - MPP 1.4.0 退出期 buffer 告警会 abort（R6，§14.7.2）：daemon 长驻，
 *     仅 SIGTERM 时走 _exit(0) 路径（ffmpeg 子进程 SIGTERM 先于本进程）。
 */
#ifndef PETREL_HWPIPE_H
#define PETREL_HWPIPE_H

#include <stdint.h>
#include <sys/types.h>
#include <pthread.h>

#define HWPIPE_MAX_BOXES 16

typedef struct {
    int x, y, w, h;      /* 1024x768 像素坐标 */
    uint64_t expire_ms;  /* 0 = 常驻 */
} hwpipe_box_t;

typedef struct hwpipe hwpipe_t;

/* P9.6a（2026-12-11）：主线程（feed/DQBUF）与 UDS 服务线程共享一把互斥锁，
 * 保护 feed 的 RGA csc/画框/编码段与 down_bo/nv12_bo 的读取（request_frame
 * / request_overlay memcpy）。锁内严禁阻塞 I/O（见 main.c uds_thread 注释）。
 * 声明必须位于 hwpipe_t typedef 之后（参数列表内引用 struct tag 会新建
 * 局部类型，见 C11 §6.7.2.3）。 */
void hwpipe_lock(hwpipe_t *p);
void hwpipe_unlock(hwpipe_t *p);

/* 初始化（解码器/编码器/RGA NV12 缓冲/绿框自检）。失败 NULL 并打印原因。
 * box_color: RGBA word，逐字节直通到 NV12 的 (B,G,R)（绿 = 0xFF2C9615）。
 * bitrate_kbps/fps 来自 config。 */
hwpipe_t *hwpipe_init(int w, int h, uint32_t box_color, int bitrate_kbps,
                      int fps, uint64_t *selfcheck_yuv);
void      hwpipe_uninit(hwpipe_t *p);

/* 喂入一帧 MJPG（V4L2 DMA 缓冲，调用方保证本次调用期间有效）。
 * 返回 1 = 本帧完成解码+转换+画框+编码出包；0 = 解码中/排队；-1 = 硬错误。 */
int  hwpipe_feed(hwpipe_t *p, const uint8_t *mjpg, size_t mjpg_sz);

/* 设置全部检测框（整体替换）。ttl_ms 内保持，过期清除。
 * 调用者必须持有 hwpipe_lock（UDS 线程）或处于主线程 feed 上下文。 */
void hwpipe_set_boxes(hwpipe_t *p, const hwpipe_box_t *boxes, int n, uint64_t ttl_ms);
/* 当前未过期框数（stats 用）。 */
int  hwpipe_n_boxes(const hwpipe_t *p);
int  hwpipe_active_boxes(const hwpipe_t *p);   /* TTL 内、实际会绘制的框数 */

/* 编码包回调（copy-mux 写入）。user 透传。 */
typedef void (*hwpipe_packet_cb)(const uint8_t *data, size_t len, void *user);
void hwpipe_set_packet_cb(hwpipe_t *p, hwpipe_packet_cb cb, void *user);

/* 编码器 SPS/PPS 头（enc_get_hdr 时缓存；recorder start 补写 raw 开头用）。
 * 返回字节数；尚未产出时 0。
 * 调用者必须持有 hwpipe_lock（UDS 线程）或处于主线程 feed 上下文。 */
size_t hwpipe_enc_hdr(const hwpipe_t *p, uint8_t *dst, size_t dst_sz);
/* 最近一帧**绘框后**的 640x480 NV12（request_overlay 用；见 .c 注释）。
 * 返回 0 成功；-1 不支持的采集分辨率 / 尚无编码帧。
 * 调用者必须持有 hwpipe_lock（UDS 线程）或处于主线程 feed 上下文。 */
int  hwpipe_latest_overlay_nv12(const hwpipe_t *p, uint8_t *dst, size_t dst_sz);

/* 最近一帧**未画框** 640x480 NV12（request_frame 用；见 .c 注释）。
 * 调用者必须持有 hwpipe_lock（UDS 线程）或处于主线程 feed 上下文。
 * 返回 0 成功，-1 尚无解码帧。NV12：Y w*h + UV (w/2)*(h/2) 交错。 */
int  hwpipe_latest_nv12(const hwpipe_t *p, uint8_t *dst, size_t dst_sz);

/* 最近一帧的 NV12 宽度（request_frame 降采样源尺寸，= 采集分辨率）。 */
int  hwpipe_width(const hwpipe_t *p);
int  hwpipe_height(const hwpipe_t *p);

/* 统计：累计帧数 / 解码-转换-编码平均耗时（ms）。 */
uint64_t hwpipe_frames_encoded(const hwpipe_t *p);
void     hwpipe_stage_ms(const hwpipe_t *p, double *dec, double *rga, double *enc);

/* P8 健康监控（2026-12-07 长稳：解码/转换持续失败时编码帧率静默归零，
 * 统计全绿但录像链路已死 10 小时无人知晓）：
 *   feed_consec_fail — 连续 hwpipe_feed 失败次数（成功产出清零）
 *   last_encode_ms   — 最近一次编码出包时刻（monotonic ms；0 = 尚未出包） */
uint64_t hwpipe_feed_consec_fail(const hwpipe_t *p);
uint64_t hwpipe_last_encode_ms(const hwpipe_t *p);
uint64_t hwpipe_draw_ok(const hwpipe_t *p);
uint64_t hwpipe_draw_fail(const hwpipe_t *p);
uint64_t hwpipe_ts_draw_ok(const hwpipe_t *p);
uint64_t hwpipe_ts_draw_fail(const hwpipe_t *p);

#endif
