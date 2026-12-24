#include "recorder.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define APP "recorder"

void recorder_reset(recorder_t *r) {
    memset(r, 0, sizeof *r);
    r->pipe_w = -1;
    r->pb_enabled = 0;
    if (pthread_mutex_init(&r->lock, NULL) != 0) {
        /* 锁初始化失败 = 无法安全并发；记 broken 让 feed/stop 直接失败，
         * 单线程语义仍可用（start 会因 broken 检查被拒——见 start 实现）。 */
        r->broken = 1;
    }
}

/* V1.3 事件预缓冲（2026-12-18）：事件前 N 秒 H.264 编码包 RAM 环形缓冲。
 * 不重编码、不存原始 NV12。target_bytes = prebuffer_sec * bps_max/8，
 * 主线程 recorder_feed 持续写入最近 N 秒编码包；start_rec 时从**最老 IDR**
 * 起 flush（录像起点 = 关键帧，事件开头不丢画面；取最老 = 最大预卷，
 * 若只要 1 个 GOP 预卷改 flush 为"找最新 IDR"即可）。
 * 正确性要点（逐条对应实现）：
 *   - 数据一致性：全部环操作持 r->lock（主线程 feed 写入 vs UDS 线程
 *     start_rec flush 天然串行，无撕裂读）；
 *   - IDR/SPS-PPS 关联：flush 序列 = SPS/PPS（start_rec 现有 enc_hdr
 *     补写）+ 自最老 IDR 起的连续编码包；IDR 由 Annex-B NAL 扫描判定
 *     （type 5）。MPP 若把参数集内嵌首 IDR，与显式补写重复 —— ffmpeg
 *     容忍参数集重声明（最坏 = 流头多一份同内容 SPS/PPS）；
 *   - PTS/DTS 连续：flush 后实时包按编码顺序续接（DTS 单调）；ffmpeg
 *     -framerate 按包序号重建时间基，每个 frag 文件独立起 0，与无预
 *     缓冲行为一致；
 *   - frag MP4 结构：empty_moov 在流头（现有行为），frag_keyframe 首
 *     moof 对齐 flush 第一帧 = IDR；
 *   - 向后兼容：环空 / 无 IDR（编码器刚起、GOP 未满一个）-> 不 flush。
 * 内存：固定槽位数组（栈上 ~120KB/路，2 路 <256KB）+ 每包独立 malloc
 * 副本（仅有效包占用，字节量受 target 约束）。分配失败静默禁用。 */
void recorder_prebuffer_init(recorder_t *r, size_t target_bytes) {
    if (!r) return;
    /* 先清旧（重入安全） */
    for (int i = 0; i < PB_MAX_PKTS; i++) {
        if (r->pb_pkts[i]) { free(r->pb_pkts[i]); r->pb_pkts[i] = NULL; }
    }
    r->pb_head = 0; r->pb_count = 0; r->pb_bytes = 0;
    r->pb_target = target_bytes;
    r->pb_enabled = (target_bytes >= 4096) ? 1 : 0;
}

/* 前向声明（定义见下；recorder_prebuffer_flush 需先引用） */
static int recorder_feed_all(recorder_t *r, const uint8_t *data, size_t len);

/* Annex-B NAL 扫描：包内是否存在 IDR slice（NAL type 5）。
 * 误报（slice 数据里偶然出现 00 00 01 + type5 字节）最坏 = 预卷起点
 * 偏晚几帧，仍落在合法 NAL 边界内 -> 安全方向。 */
static int nal_has_idr(const uint8_t *d, size_t n) {
    size_t i = 0;
    while (i + 4 <= n) {
        if (d[i] == 0 && d[i+1] == 0 && d[i+2] == 1) {
            if ((d[i+3] & 0x1f) == 5) return 1;
            i += 3;                    /* 跳到 NAL header 后继续扫 */
        } else {
            i++;
        }
    }
    return 0;
}

/* 追加一个编码包（**调用者已持 r->lock**）。整包存、整包驱逐，
 * 绝不在包中间截断（H.264 包不可拆）。字节超 target 时从最老端驱逐。 */
static void pb_append(recorder_t *r, const uint8_t *data, size_t len) {
    if (!r->pb_enabled || !data || len == 0) return;
    int guard = PB_MAX_PKTS + 2;
    while (r->pb_count > 0 && guard-- > 0 &&
           (r->pb_count >= PB_MAX_PKTS || r->pb_bytes + len > r->pb_target)) {
        int h = r->pb_head;
        free(r->pb_pkts[h]);
        r->pb_pkts[h] = NULL;
        r->pb_bytes -= r->pb_pkt_len[h];
        r->pb_head = (r->pb_head + 1) % PB_MAX_PKTS;
        r->pb_count--;
    }
    if (r->pb_count >= PB_MAX_PKTS || r->pb_bytes + len > r->pb_target)
        return;   /* 单包超 target（异常大帧）：丢弃本包 */
    int slot = (r->pb_head + r->pb_count) % PB_MAX_PKTS;
    uint8_t *buf = (uint8_t *)malloc(len);
    if (!buf) { r->pb_enabled = 0; return; }   /* OOM：静默禁用预缓冲 */
    memcpy(buf, data, len);
    r->pb_pkts[slot] = buf;
    r->pb_pkt_len[slot] = len;
    r->pb_pkt_idr[slot] = (uint8_t)nal_has_idr(data, len);
    r->pb_count++;
    r->pb_bytes += len;
}

/* 清空环并 free 所有包（flush 后）。**调用者已持锁**。 */
static void pb_clear(recorder_t *r) {
    for (int i = 0; i < PB_MAX_PKTS; i++) {
        if (r->pb_pkts[i]) { free(r->pb_pkts[i]); r->pb_pkts[i] = NULL; }
    }
    r->pb_head = 0; r->pb_count = 0; r->pb_bytes = 0;
}

/* start_rec 内调用（**已持锁 + active + SPS/PPS 已写**）：从环内**最老
 * IDR** 起把预缓冲包 flush 到 ffmpeg pipe。无 IDR / 环空 -> 不 flush
 *（向后兼容）。flush 后清环（避免下次 start 复用陈旧数据）。
 * 返回 flush 的包数（0 = 未 flush）。 */
int recorder_prebuffer_flush(recorder_t *r) {
    if (!r || !r->pb_enabled || r->pb_count == 0) return 0;
    int start = -1;
    for (int i = 0; i < r->pb_count; i++) {
        int slot = (r->pb_head + i) % PB_MAX_PKTS;
        if (r->pb_pkt_idr[slot]) { start = i; break; }
    }
    if (start < 0) { pb_clear(r); return 0; }   /* 无 IDR：不 flush，清环 */
    int n = 0;
    for (int i = start; i < r->pb_count; i++) {
        int slot = (r->pb_head + i) % PB_MAX_PKTS;
        if (recorder_feed_all(r, r->pb_pkts[slot], r->pb_pkt_len[slot]) != 0) {
            r->broken = 1;
            pb_clear(r);
            return n;
        }
        n++;
    }
    pb_clear(r);
    return n;
}

void recorder_lock(recorder_t *r)   { if (r) pthread_mutex_lock(&r->lock); }
void recorder_unlock(recorder_t *r) { if (r) pthread_mutex_unlock(&r->lock); }

/* 清理 <root>/<cam>/<day>/ 下含 ".incomplete" 的残留录像（+ <name>.incomplete.pid）。
 * 若 pid 文件指向活进程 → SIGTERM。detail 记录动作。 */
int recorder_cleanup_incomplete(const char *root, const char *cam,
                                char *detail, size_t detail_sz) {
    if (!detail) detail = (char *)"";
    detail[0] = 0;
    char camdir[400];
    snprintf(camdir, sizeof camdir, "%s/%s", root, cam);
    DIR *dcam = opendir(camdir);
    if (!dcam) return 0;   /* 无录像目录，无清理 */
    struct dirent *de;
    int cleaned = 0, killed = 0;
    while ((de = readdir(dcam))) {
        if (de->d_name[0] == '.') continue;
        /* 日期目录：YYYY-MM-DD */
        size_t l = strlen(de->d_name);
        if (l != 10 || de->d_name[4] != '-' || de->d_name[7] != '-') continue;
        char ddir[600];
        snprintf(ddir, sizeof ddir, "%s/%s", camdir, de->d_name);
        DIR *dd = opendir(ddir);
        if (!dd) continue;
        struct dirent *fe;
        while ((fe = readdir(dd))) {
            if (strstr(fe->d_name, ".incomplete") == NULL) continue;
            char mp4[700], pidf[760];
            snprintf(mp4, sizeof mp4, "%s/%s", ddir, fe->d_name);
            /* pid 文件：<name>.incomplete.pid（与 .mp4.incomplete 同名） */
            snprintf(pidf, sizeof pidf, "%s.pid", mp4);
            FILE *fp = fopen(pidf, "r");
            if (fp) {
                long pid = 0;
                if (fscanf(fp, "%ld", &pid) == 1 && pid > 0) {
                    if (kill((pid_t)pid, 0) == 0) {
                        kill((pid_t)pid, SIGTERM);
                        killed++;
                    }
                }
                fclose(fp);
            }
            unlink(mp4);
            unlink(pidf);
            cleaned++;
        }
        closedir(dd);
    }
    closedir(dcam);
    snprintf(detail, detail_sz, "incomplete cleaned=%d stale_ffmpeg_killed=%d",
             cleaned, killed);
    return cleaned;
}

/* 完整写入 pipe 写端（EAGAIN 轮询重试；EPIPE/其它错误 = ffmpeg 已死）。 */
static int recorder_feed_all(recorder_t *r, const uint8_t *data, size_t len);

int recorder_start(recorder_t *r, const char *root, const char *cam,
                   const char *event_id, int fps,
                   const uint8_t *hdr, size_t hdr_sz) {
    pthread_mutex_lock(&r->lock);
    if (r->active || r->broken) {
        /* 自愈（2026-12-24 现场）：broken = 上个 ffmpeg 已死（EPIPE，如磁盘
         * 写满期间），但此前 broken 无清除路径（recorder_stop 只在
         * active 时执行）——录像 finalize 后（active=0）detector 事件继续，
         * 此后每次 start_rec 都被 broken 永久**静默**拒绝：本地无
         * .incomplete、live 镜像无料可传、录像静默丢失（nir 16:55-17:44
         * 实证，仅重启 pipe 才恢复）。这里清死态（收僵尸 ffmpeg、关
         * pipe 写端）后重评：active（仍在录）继续拒绝，broken 单独不再
         * 阻塞。 */
        if (!r->active && r->broken) {
            if (r->pipe_w >= 0) { close(r->pipe_w); r->pipe_w = -1; }
            if (r->ffmpeg_pid > 0) {
                int st;
                while (waitpid(r->ffmpeg_pid, &st, WNOHANG) > 0) {}
                r->ffmpeg_pid = 0;
            }
            fprintf(stderr, "%s: recorder self-heal: broken cleared "
                    "(stale ffmpeg reaped)\n", APP);
            r->broken = 0;
        }
        if (r->active || r->broken) {
            fprintf(stderr, "%s: recorder_start rejected "
                    "(active=%d broken=%d)\n", APP, r->active, r->broken);
            pthread_mutex_unlock(&r->lock);
            return -1;
        }
    }
    if (!event_id || !*event_id) event_id = "rec";
    if (fps <= 0) fps = 30;

    char dir[400];
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    char day[16];
    strftime(day, sizeof day, "%Y-%m-%d", &tmv);
    snprintf(dir, sizeof dir, "%s/%s/%s", root, cam, day);
    if (mkdir(root, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "%s: mkdir %s: %s\n", APP, root, strerror(errno));
        pthread_mutex_unlock(&r->lock);
        return -1;
    }
    /* 中间目录 <root>/<cam> 必须先建 */
    char camdir[440];
    snprintf(camdir, sizeof camdir, "%s/%s", root, cam);
    if (mkdir(camdir, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "%s: mkdir %s: %s\n", APP, camdir, strerror(errno));
        pthread_mutex_unlock(&r->lock);
        return -1;
    }
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "%s: mkdir %s: %s\n", APP, dir, strerror(errno));
        pthread_mutex_unlock(&r->lock);
        return -1;
    }
    snprintf(r->mp4_path, sizeof r->mp4_path, "%s/%s_%s_%ld.mp4.incomplete",
             dir, cam, event_id, (long)now);
    r->fps = fps;
    r->bytes_raw = 0;
    r->broken = 0;

    /* 匿名 pipe：父进程写端 -> ffmpeg stdin（流式 mux）。
     * kill -9 时内核关闭写端，ffmpeg 收 EOF 自行 finalize frag 尾段。 */
    int pfd[2];
    if (pipe(pfd) != 0) {
        fprintf(stderr, "%s: pipe: %s\n", APP, strerror(errno));
        pthread_mutex_unlock(&r->lock);
        return -1;
    }
    if (fcntl(pfd[0], F_SETFL, O_NONBLOCK) != 0) {
        fprintf(stderr, "%s: fcntl O_NONBLOCK: %s\n", APP, strerror(errno));
        close(pfd[0]); close(pfd[1]);
        pthread_mutex_unlock(&r->lock);
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "%s: fork: %s\n", APP, strerror(errno));
        close(pfd[0]); close(pfd[1]);
        pthread_mutex_unlock(&r->lock);
        return -1;
    }
    if (pid == 0) {
        /* 子进程（ffmpeg）：stdin=pipe 读端；其余 -> /dev/null */
        close(pfd[1]);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); }
        dup2(pfd[0], STDIN_FILENO);
        close(pfd[0]);
        char fps_s[16]; snprintf(fps_s, sizeof fps_s, "%d", fps);
        /* -f h264 + pipe:0 = 流式裸 H.264；-framerate 定时间基（MPP 包无 pts）；
         * -f mp4 显式（输出名 .incomplete 无法靠扩展名猜格式）；
         * frag 三件套：首空 moov + 关键帧分段 + 基础 moof（A09 可恢复性）。 */
        execlp("ffmpeg", "ffmpeg",
               "-v", "error", "-y",
               "-f", "h264", "-framerate", fps_s, "-i", "pipe:0",
               "-an", "-c:v", "copy",
               "-movflags", "frag_keyframe+empty_moov+default_base_moof",
               "-f", "mp4", r->mp4_path, (char *)NULL);
        _exit(127);   /* execlp 失败 */
    }
    close(pfd[0]);    /* 父进程不需要读端 */
    r->pipe_w = pfd[1];
    r->ffmpeg_pid = pid;
    r->start_unix = now;

    /* SPS/PPS 必须落在流头（MPP 编码器在首帧已发过；若 start_rec 晚于首帧，
     * 流里没有 SPS/PPS，ffmpeg 报 non-existing PPS 无法识别流）。
     * feed_all 检查 active —— 先置位，失败路径复原。 */
    r->active = 1;
    if (hdr && hdr_sz) {
        if (recorder_feed_all(r, hdr, hdr_sz) != 0) {
            fprintf(stderr, "%s: write SPS/PPS failed\n", APP);
            close(r->pipe_w); r->pipe_w = -1;
            kill(pid, SIGTERM);
            int st; waitpid(pid, &st, 0);
            r->ffmpeg_pid = 0;
            unlink(r->mp4_path);
            r->active = 0;
            pthread_mutex_unlock(&r->lock);
            return -1;
        }
    }
    /* V1.3 事件预缓冲 flush：SPS/PPS 之后、实时包续接之前，把环内自最老
     * IDR 起的编码包写入流（录像起点 = 关键帧 + 事件前 ~N 秒预卷）。
     * 环空/无 IDR 时 flush=0 包，行为与旧版完全一致。flush 期间主线程
     * feed 阻塞在 r->lock 上（UDS 线程持锁）= 串行，实时包不会插进
     * flush 序列中间（时序一致性）。 */
    int pb_n = recorder_prebuffer_flush(r);
    if (pb_n > 0)
        fprintf(stderr, "%s: prebuffer flushed %d pkts (event pre-roll)\n",
                APP, pb_n);

    /* 写 pid 文件（崩溃恢复用：重启后按它判断残留 ffmpeg 是否活体） */
    char pidf[760];
    snprintf(pidf, sizeof pidf, "%s.pid", r->mp4_path);
    FILE *fp = fopen(pidf, "w");
    if (fp) { fprintf(fp, "%ld\n", (long)pid); fclose(fp); }
    /* r->active 已在 SPS/PPS 写入前置位；成功也解锁（统一"返回即解锁"语义，
     * UDS 线程随后自行 recorder_lock 读 mp4_path 组装应答）。 */
    pthread_mutex_unlock(&r->lock);
    return 0;
}

/* 完整写入 pipe 写端（EAGAIN 轮询重试；EPIPE/其它错误 = ffmpeg 已死）。
 * P9.6a：**调用者必须已持有 r->lock**。EAGAIN 的 usleep(1000) 在锁内执行
 * （毫秒级，可接受——64KB pipe 缓冲 + 2Mbps/30fps 流量，ffmpeg 慢的概率
 * 极低；UDS 拉帧等待上限由 SO_RCVTIMEO 兜底）。 */
static int recorder_feed_all(recorder_t *r, const uint8_t *data, size_t len) {
    if (!r->active || r->pipe_w < 0 || !data || !len) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(r->pipe_w, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                usleep(1000);      /* ffmpeg 消费中，稍等再写 */
                continue;
            }
            r->broken = 1;         /* EPIPE 等：ffmpeg 已退出 */
            return -1;
        }
        off += (size_t)n;
    }
    r->bytes_raw += len;
    return 0;
}

void recorder_feed(recorder_t *r, const uint8_t *data, size_t len) {
    if (!r || !data || !len) return;
    pthread_mutex_lock(&r->lock);
    /* V1.3：恒把编码包追入预缓冲环（无论是否在录像）—— 环 = "最近 N 秒"。
     * 预缓冲核心：事件前的包先攒在 RAM，start_rec 时再 flush。与 pipe
     * 写入解耦：active=0 / broken 时环仍保持最新，供下次 start_rec 取用。 */
    if (r->pb_enabled) pb_append(r, data, len);
    if (r->active && !r->broken) {
        if (recorder_feed_all(r, data, len) != 0)
            r->broken = 1;
    }
    pthread_mutex_unlock(&r->lock);
}

int recorder_stop(recorder_t *r, char *final, size_t final_sz) {
    pthread_mutex_lock(&r->lock);
    if (!r->active) {
        pthread_mutex_unlock(&r->lock);
        return -1;
    }
    /* 关写端 -> ffmpeg 收 EOF，写尾部 moof 后自行退出（正常收尾路径）。
     * P9.6a：全程持锁——stop 含最多 5s waitpid（持锁秒级，仅 SIGTERM 收尾
     * / UDS STOP_REC 触发，非热路径）。主线程 feed 的 on_packet 在此窗口
     * 阻塞在 recorder 锁上 = 等价于旧单线程模型里的"主循环里 stop"，
     * 无死锁（feed 此时不持 hwpipe 锁——hwpipe 锁与 recorder 锁锁序
     * 约定见 hwpipe.h）。 */
    if (r->pipe_w >= 0) { close(r->pipe_w); r->pipe_w = -1; }
    if (r->ffmpeg_pid > 0) {
        int st;
        for (int i = 0; i < 50; i++) {
            if (waitpid(r->ffmpeg_pid, &st, WNOHANG) == r->ffmpeg_pid) break;
            usleep(100 * 1000);
        }
        if (kill(r->ffmpeg_pid, 0) == 0) {
            kill(r->ffmpeg_pid, SIGTERM);   /* 兜底：EOF 后仍不退出 */
            (void)waitpid(r->ffmpeg_pid, &st, 0);
        }
        r->ffmpeg_pid = 0;
    }
    /* 正式路径 = 去掉 .incomplete；rename 完成即"落盘收尾"（PRD §4.3） */
    char finalp[400];
    const char *INCOMPLETE = ".incomplete";
    size_t lsuf = strlen(INCOMPLETE);   /* 11 */
    size_t l = strlen(r->mp4_path);
    if (l > lsuf && strcmp(r->mp4_path + l - lsuf, INCOMPLETE) == 0)
        snprintf(finalp, sizeof finalp, "%.*s", (int)(l - lsuf), r->mp4_path);
    else
        snprintf(finalp, sizeof finalp, "%s", r->mp4_path);
    if (rename(r->mp4_path, finalp) != 0 && errno != ENOENT) {
        fprintf(stderr, "%s: rename %s -> %s: %s\n",
                APP, r->mp4_path, finalp, strerror(errno));
    }
    if (final && final_sz)
        snprintf(final, final_sz, "%s", finalp);
    /* 清 pid 文件 */
    char pidf[760];
    snprintf(pidf, sizeof pidf, "%s.pid", r->mp4_path);
    unlink(pidf);
    /* P8（2026-12-07 长稳）：零字节录像 = 编码链路失效期间的"空事件录像"。
     * 不删则留 0 字节 .mp4 孤儿（ctrl 按设计忽略，故障在录像目录里不可见）。
     * 直接 unlink，返回 1 供 UDS 应答标注 empty。 */
    struct stat stf;
    if (stat(finalp, &stf) == 0 && stf.st_size == 0) {
        fprintf(stderr, "%s: EMPTY recording removed: %s\n", APP, finalp);
        unlink(finalp);
        r->active = 0;
        pthread_mutex_unlock(&r->lock);
        return 1;
    }
    r->active = 0;
    pthread_mutex_unlock(&r->lock);
    return 0;
}
