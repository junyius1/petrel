#include "recorder.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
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
}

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
    if (r->active) return -1;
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
        return -1;
    }
    /* 中间目录 <root>/<cam> 必须先建 */
    char camdir[440];
    snprintf(camdir, sizeof camdir, "%s/%s", root, cam);
    if (mkdir(camdir, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "%s: mkdir %s: %s\n", APP, camdir, strerror(errno));
        return -1;
    }
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "%s: mkdir %s: %s\n", APP, dir, strerror(errno));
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
        return -1;
    }
    if (fcntl(pfd[0], F_SETFL, O_NONBLOCK) != 0) {
        fprintf(stderr, "%s: fcntl O_NONBLOCK: %s\n", APP, strerror(errno));
        close(pfd[0]); close(pfd[1]);
        return -1;
    }

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "%s: fork: %s\n", APP, strerror(errno));
        close(pfd[0]); close(pfd[1]);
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
            return -1;
        }
    }

    /* 写 pid 文件（崩溃恢复用：重启后按它判断残留 ffmpeg 是否活体） */
    char pidf[760];
    snprintf(pidf, sizeof pidf, "%s.pid", r->mp4_path);
    FILE *fp = fopen(pidf, "w");
    if (fp) { fprintf(fp, "%ld\n", (long)pid); fclose(fp); }
    /* r->active 已在 SPS/PPS 写入前置位 */
    return 0;
}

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
    if (!r->active || r->broken) return;
    if (recorder_feed_all(r, data, len) != 0)
        r->broken = 1;
}

int recorder_stop(recorder_t *r, char *final, size_t final_sz) {
    if (!r->active) return -1;
    /* 关写端 -> ffmpeg 收 EOF，写尾部 moof 后自行退出（正常收尾路径） */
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
        return 1;
    }
    r->active = 0;
    return 0;
}
