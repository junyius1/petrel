/*
 * recorder — P3 录像（fragmented MP4 流式 copy-mux）
 *
 * 机制（A09 判据依据，PRD §4.3）：
 *   start_rec:  mkdir -p <root>/<cam>/<YYYY-MM-DD>/
 *               文件名 <cam>_<event>_<UTC>.mp4.incomplete
 *               匿名 pipe + fork ffmpeg：
 *                 ffmpeg -f h264 -framerate <fps> -i pipe:0 -an -c:v copy
 *                        -movflags frag_keyframe+empty_moov+default_base_moof
 *                        -f mp4 <name>.mp4.incomplete
 *               父进程先写 SPS/PPS，随后每编码包写入 pipe。
 *   feed:       编码包写入 pipe（frag MP4 随进随封装，moof 增量落盘）。
 *   stop_rec:   关闭 pipe 写端（ffmpeg 收 EOF 写尾段退出）→ rename 去 .incomplete。
 *   kill -9：   内核关闭父进程 pipe 写端 → ffmpeg 收 EOF 自行 finalize，
 *               已写入片段完整可播（R7 缓解措施，A09 恢复判据）。
 *   启动清理：   扫 <root>/<cam>/<day>/ 含 ".incomplete" 的残留：
 *               若 <name>.incomplete.pid 指向活进程 → kill；删残留文件。
 *
 * 为何 pipe 而非 raw 文件：ffmpeg 的 -f h264 文件 demuxer 不 tail 追加中的文件
 *   （实测在打开时的文件尾即判定输入结束、立即退出，输出仅 0 内容头）；
 *   pipe 是流式 mux 的标准做法（同 RTSP→mp4）。
 * 为何 frag：普通 MP4 的 moov 在文件尾，kill -9 后不可播放；frag MP4 每段
 *   自带 moof，异常退出后已写入部分仍完整可播。
 */
#ifndef PETREL_RECORDER_H
#define PETREL_RECORDER_H

#include <pthread.h>
#include <stddef.h>

/* V1.3 预缓冲包槽上限：30fps x ~17s（远超 5s 目标；真实保留时长由
 * pb_target 字节上限决定，槽数只是结构上限）。槽是栈上固定数组
 * （recorder_t 为 main 的栈变量）：3 数组 x 8B x 512 ≈ 12KB/路，安全。
 * 包数据独立 malloc（仅有效包占用），驱逐时逐包 free。 */
#define PB_MAX_PKTS 512
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <sys/types.h>

typedef struct {
    int      active;
    int      broken;           /* ffmpeg 已死、pipe 写失败（stop 前 feed 静音） */
    int      pipe_w;           /* pipe 写端（feed 写编码包）；-1 = 无 */
    pid_t    ffmpeg_pid;
    char     mp4_path[300];    /* .../<name>.mp4.incomplete */
    uint64_t bytes_raw;        /* 写入 pipe 的总字节（含 SPS/PPS） */
    time_t   start_unix;
    int      fps;
    /* V1.3 事件预缓冲（2026-12-18）：事件前 N 秒 H.264 编码包 RAM 环形缓冲。
     * 不重编码、不存原始 NV12；start_rec 时从环内**最老的 IDR** 起 flush
     * （Annex-B NAL 扫描 type 5）—— 取"最老"而非"最新"IDR 是为了最大化
     * 事件前预卷（up to N 秒），真正"不丢事件开头"；若只要 1 个 GOP 预卷
     * 改成取最新 IDR 即可（一行）。录像起点恒 = 关键帧。
     * 正确性要点（实现见 recorder.c pb_*）：
     *   - 全部环操作持 r->lock（与 UDS 线程 start/stop 的数据一致性）；
     *   - 只按整包写入/整包丢弃（pb_rec 记包边界），绝不在包中间截断；
     *   - flush 序列 = SPS/PPS（enc_hdr 补写）+ 自最老 IDR 起的连续编码包
     *     （DTS 单调，ffmpeg -framerate 按包序号重建时间基，frag 时间基
     *     自 0 起，与无预缓冲行为一致）；
     *   - 环为空 / 无 IDR（编码器刚起、GOP 未满一个）-> 不 flush，
     *     与旧行为完全一致（向后兼容）；
     *   - frag MP4：empty_moov 在流头（start_rec 现有行为），
     *     frag_keyframe 首 moof 对齐 flush 的第一帧 = IDR。 */
    /* 预缓冲包数组：固定槽位环，每包独立 malloc 副本（避免字节环回绕
     * 簿记）。实际数据量由 pb_target（字节上限）约束，驱逐时逐包 free。 */
    uint8_t  *pb_pkts[PB_MAX_PKTS];  /* 每包数据（malloc）；NULL = 空槽 */
    size_t    pb_pkt_len[PB_MAX_PKTS];
    uint8_t   pb_pkt_idr[PB_MAX_PKTS];
    int       pb_head;               /* 最老包槽下标（回绕于 PB_MAX_PKTS） */
    int       pb_count;              /* 有效包数 */
    size_t    pb_bytes;              /* 当前有效字节 */
    size_t    pb_target;             /* 字节上限 ≈ prebuffer_sec * bps_max/8 */
    int       pb_enabled;
    /* P9.6a（2026-12-11）：保护 active/pipe_w/ffmpeg_pid/mp4_path。
     * 并发方：主线程（feed 回调 recorder_feed、SIGTERM 收尾 recorder_stop）
     * 与 UDS 服务线程（START/STOP_REC）。stop 内含最多 5s waitpid——
     * 持锁时长毫秒级（EAGAIN 写）到秒级（stop），见 .c 注释。 */
    pthread_mutex_t lock;
} recorder_t;

void recorder_reset(recorder_t *r);

/* P9.6a：外部读状态（mp4_path/active 等）须持锁；UDS STOP_REC 应答读
 * bytes_raw/start_unix 与主线程 feed 并发，需此锁保一致性。 */
void recorder_lock(recorder_t *r);
void recorder_unlock(recorder_t *r);

/* 扫描清理上次未正常收尾的录像（detail 输出记录）。 */
int  recorder_cleanup_incomplete(const char *root, const char *cam,
                                 char *detail, size_t detail_sz);

/* V1.3 预缓冲初始化：target_bytes = 0 禁用；>= 4096 启用（约 N 秒，
 * N 由调用方按码率折算，见 main.c）。必须在任何 recorder_feed 前调用。 */
void recorder_prebuffer_init(recorder_t *r, size_t target_bytes);

/* start_rec 内部调用（已持锁 + active + SPS/PPS 已写）：flush 环内自最老
 * IDR 起的包到流。返回 flush 包数（0 = 未 flush，与旧行为一致）。 */
int  recorder_prebuffer_flush(recorder_t *r);

/* 启动录像。event_id 缺省 "rec"；fps = 编码帧率（-framerate，时间基）；
 * hdr/hdr_sz = SPS/PPS（MPP 首帧已发过、录像未开始时被丢弃，必须补写到流头）。
 * 失败 -1（active 不变）。 */
int  recorder_start(recorder_t *r, const char *root, const char *cam,
                    const char *event_id, int fps,
                    const uint8_t *hdr, size_t hdr_sz);

/* 追加一个编码包（未录制时忽略；ffmpeg 已死时记 broken 并停止写）。 */
void recorder_feed(recorder_t *r, const uint8_t *data, size_t len);

/* 停止录像：关 pipe 写端（EOF）→ 等 ffmpeg 退出（最多 5s）→ rename。
 * final 输出正式路径。 */
int  recorder_stop(recorder_t *r, char *final, size_t final_sz);

#endif
