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
