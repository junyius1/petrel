/*
 * uds_server — petrel-pipe 的 Unix domain socket 服务
 *
 * 帧协议见 common/proto.h：[1B type][4B BE length][payload]
 * P1: PRT_STATS / PRT_PING（JSON 应答）
 * P3: PRT_SET_BOXES（JSON 请求 -> JSON 应答；写 hwpipe 框队列）
 *     PRT_REQUEST_FRAME（JSON 请求 -> 裸 NV12 二进制应答，非 JSON）
 * V1.1: PRT_REQUEST_OVERLAY（绘框后 NV12 + 双时间戳；RTSP 源）
 *
 * P9.6a（2026-12-11）线程化：本文件由 main.c 的 uds_thread 独立线程调用
 * （原单线程 poll 模型下 UDS 与 feed 同线程，双路同时拉帧时 UDS 饿死
 * ——Probe-3 实测 RGB 8.4fps / NIR 0.5fps）。线程化后与主线程并发：
 *   - 访问 hwpipe 共享状态（set_boxes / latest_nv12 / latest_overlay_nv12
 *     / enc_hdr / stats 计数）必须持 hwpipe_lock（锁内仅 memcpy/计数读，
 *     无阻塞 I/O）；
 *   - recorder 访问（start/stop/feed）走 recorder 自身锁；
 *   - **不得同时持有两把锁**（锁序约定见 hwpipe.h：hwpipe 锁外才能碰
 *     recorder——start_rec 先锁内取 SPS/PPS，锁外再 recorder_start）。
 * v4l2_cap_t 的读（fd/timestamp/计数）对主线程写是良性竞态：最坏一次
 * 时间戳撕裂导致 rtsp 配对降一档，无崩溃路径（见 v4l2_capture.h 注）。
 * recv 带 5s SO_RCVTIMEO：慢死客户端不得挂住整个 UDS 服务线程。
 */
#include "uds_server.h"

#include <errno.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "common/proto.h"
#include "hwpipe.h"

#define HDR_LEN 5
#define MAX_PAYLOAD (1u << 20)

struct uds_server {
    int lfd;
    char sockpath[160];
    uint64_t requests;
};

/* JSON 应答（extra_json 形如 ",\"k\":v" 或 NULL） */
static void reply_json(int cfd, int type, int ok, const char *err,
                       const char *extra_json) {
    char payload[2048];
    if (ok) {
        /* extra_json 约定以 ',' 开头（如 ",\"k\":v"）；无 extra 时不得留尾逗号
         * （"{"ok":true,}" 是非法 JSON，曾使 PING 应答不可解析） */
        if (extra_json && extra_json[0])
            snprintf(payload, sizeof payload, "{\"ok\":true%s}", extra_json);
        else
            snprintf(payload, sizeof payload, "{\"ok\":true}");
    } else {
        snprintf(payload, sizeof payload, "{\"ok\":false,\"error\":\"%s\"}",
                 err ? err : "unknown");
    }
    uint32_t len = (uint32_t)strlen(payload);
    uint8_t hdr[HDR_LEN];
    hdr[0] = (uint8_t)type;
    hdr[1] = (len >> 24) & 0xff; hdr[2] = (len >> 16) & 0xff;
    hdr[3] = (len >> 8) & 0xff;  hdr[4] = len & 0xff;
    send(cfd, hdr, HDR_LEN, 0);
    send(cfd, payload, len, 0);
}

/* 二进制应答（request_frame 的裸 NV12） */
static void reply_raw(int cfd, int type, const void *data, size_t len) {
    uint8_t hdr[HDR_LEN];
    hdr[0] = (uint8_t)type;
    hdr[1] = (len >> 24) & 0xff; hdr[2] = (len >> 16) & 0xff;
    hdr[3] = (len >> 8) & 0xff;  hdr[4] = len & 0xff;
    size_t off = 0;
    if (send(cfd, hdr, HDR_LEN, 0) != HDR_LEN) return;
    while (off < len) {
        ssize_t n = send(cfd, (const char *)data + off, len - off, 0);
        if (n <= 0) return;
        off += (size_t)n;
    }
}

/* 从 JSON 提取 "key":number（容忍 ":" 后空白）。失败 0。 */
static int json_num(const char *s, const char *key, long *out) {
    char pat[64];
    snprintf(pat, sizeof pat, "\"%s\":", key);
    const char *k = strstr(s, pat);
    if (!k) return 0;
    k += strlen(pat);
    while (*k == ' ' || *k == '\t') k++;
    char *end = NULL;
    long v = strtol(k, &end, 10);
    if (end == k) return 0;
    *out = v;
    return 1;
}

/* "boxes":[{...},{...}] 解析（JSON，键序不敏感，容忍 ":" 后空白；
 * 忽略非 x/y/w/h 键如 conf）。返回框数；无 "boxes" 键返回 -1。 */
static int parse_boxes(const char *s, hwpipe_box_t *out, int maxn) {
    const char *k = strstr(s, "\"boxes\":");
    if (!k) return -1;
    k += strlen("\"boxes\":");
    while (*k == ' ' || *k == '\t') k++;
    if (*k != '[') return -1;
    k++;
    int n = 0;
    while (*k && n < maxn) {
        while (*k && *k != '{') k++;
        if (!*k) break;
        k++;   /* '{' */
        int x = 0, y = 0, w = 0, h = 0;
        while (*k && *k != '}') {
            while (*k && *k != '"') k++;
            if (!*k) break;
            k++;
            char key[16];
            int kn = 0;
            while (*k && *k != '"' && kn < (int)sizeof key - 1) key[kn++] = *k++;
            key[kn] = 0;
            while (*k && *k != ':') k++;
            if (*k == ':') k++;
            while (*k == ' ' || *k == '\t') k++;
            long v = 0;
            if (*k >= '0' || *k == '-') v = strtol(k, (char **)&k, 10);
            if (strcmp(key, "x") == 0)       x = (int)v;
            else if (strcmp(key, "y") == 0)  y = (int)v;
            else if (strcmp(key, "w") == 0)  w = (int)v;
            else if (strcmp(key, "h") == 0)  h = (int)v;
            /* 其它键（如 conf）：值已读，忽略 */
        }
        if (*k == '}') k++;
        out[n].x = x; out[n].y = y; out[n].w = w; out[n].h = h;
        out[n].expire_ms = 0;
        n++;
        /* 跨到下一对象或数组尾（原实现遇 "},{" 序列只解析第一个框） */
        while (*k && *k != ',' && *k != ']') k++;
        if (*k == ']') break;
        if (*k == ',') k++;
    }
    return n;
}

int uds_server_handle(uds_server_t *s, const v4l2_cap_t *cap, const char *cam,
                      long reconnect_interval_ms, const cconfig_t *cfg,
                      hwpipe_t *pipe, recorder_t *rec, int pipeline_dead) {
    struct sockaddr_un addr; socklen_t alen = sizeof addr;
    int cfd = accept(s->lfd, (struct sockaddr *)&addr, &alen);
    if (cfd < 0) return 0;

    /* 读帧头 */
    uint8_t hdr[HDR_LEN];
    size_t got = 0;
    while (got < HDR_LEN) {
        ssize_t r = recv(cfd, hdr + got, HDR_LEN - got, 0);
        if (r <= 0) { close(cfd); return 0; }
        got += (size_t)r;
    }
    int type = hdr[0];
    uint32_t len = ((uint32_t)hdr[1] << 24) | ((uint32_t)hdr[2] << 16) |
                   ((uint32_t)hdr[3] << 8) | (uint32_t)hdr[4];
    if (len > MAX_PAYLOAD) { close(cfd); return -1; }

    /* 读 payload（P3 起 set_boxes/request_frame 需要） */
    char *buf = NULL;
    if (len > 0) {
        buf = (char *)malloc(len + 1);
        if (!buf) { close(cfd); return -1; }
        got = 0;
        while (got < (size_t)len) {
            ssize_t r = recv(cfd, buf + got, len - got, 0);
            if (r <= 0) { free(buf); close(cfd); return 0; }
            got += (size_t)r;
        }
        buf[len] = 0;
    }

    s->requests++;

    switch (type) {
    case PRT_PING: {
        reply_json(cfd, PRT_PING, 1, NULL, NULL);
        break;
    }
    case PRT_STATS: {
        char extra[1024];
        long age = v4l2_cap_last_frame_age_ms(cap);
        int running = cap->fd >= 0;
        const char *status;
        if (!running)                    status = "reconnecting";
        else if (age < 0)                status = "awaiting-first-frame";
        else if (age > cap->watchdog_ms) status = "stale";
        else                             status = "open";
        double dec_ms = 0, rga_ms = 0, enc_ms = 0;
        uint64_t enc_frames = 0, dec_frames = cap->frames_captured;
        int nboxes = 0;
        /* P8 管线健康（2026-12-07 长稳）：解码持续失败时 captured 照涨
         * （fps 虚高）、编码归零，旧字段全绿掩盖故障。这两个字段让故障
         * 在 stats 上显形，供 detector/ctrl/运维判断录像链路是否可用。 */
        uint64_t feed_fail = 0, enc_age_ms = 0, draw_ok = 0, draw_fail = 0;
        uint64_t ts_ok = 0, ts_fail = 0;
        if (pipe) {
            /* P9.6a：hwpipe 计数/阶段耗时读与主线程 feed 并发 -> 持锁
             * 取一致快照（纯计数读，无阻塞 I/O）。 */
            hwpipe_lock(pipe);
            hwpipe_stage_ms(pipe, &dec_ms, &rga_ms, &enc_ms);
            enc_frames = hwpipe_frames_encoded(pipe);
            nboxes = hwpipe_active_boxes(pipe);
            feed_fail = hwpipe_feed_consec_fail(pipe);
            draw_ok = hwpipe_draw_ok(pipe);
            draw_fail = hwpipe_draw_fail(pipe);
            ts_ok = hwpipe_ts_draw_ok(pipe);
            ts_fail = hwpipe_ts_draw_fail(pipe);
            {
                struct timespec mts;
                clock_gettime(CLOCK_MONOTONIC, &mts);
                uint64_t mnow = (uint64_t)(mts.tv_sec * 1000 +
                                           mts.tv_nsec / 1e6);
                uint64_t last = hwpipe_last_encode_ms(pipe);
                enc_age_ms = last ? (mnow > last ? mnow - last : 0) : 0;
            }
            hwpipe_unlock(pipe);
        }
        /* 帧定格看门狗可观测：距上次“内容不同帧”的秒数（本段已打开时）。
         * 健康相机 ≈0；驱动定格时随时间增长——复位/排障一眼可见。 */
        long still_sec = -1;
        if (cap->t_open.tv_sec != 0) {
            struct timespec mts2;
            clock_gettime(CLOCK_MONOTONIC, &mts2);
            still_sec = (long)(mts2.tv_sec - cap->t_last_distinct.tv_sec);
            if (still_sec < 0) still_sec = 0;
        }
        snprintf(extra, sizeof extra,
            ",\"cam\":\"%s\",\"running\":%s,\"status\":\"%s\","
            "\"frames_captured\":%llu,\"frames_dropped\":%llu,"
            "\"reconnects\":%llu,\"errors\":%llu,\"usb_resets\":%llu,\"still_sec\":%ld,"
            "\"fps_avg\":%.2f,\"last_frame_age_ms\":%ld,"
            "\"watchdog_ms\":%d,\"reconnect_interval_ms\":%ld,"
            "\"width\":%u,\"height\":%u,\"fps_target\":%u,"
            "\"devpath\":\"%s\","
            "\"frames_encoded\":%llu,\"frames_decoded_hw\":%llu,"
            "\"stage_ms\":{\"decode\":%.2f,\"rga\":%.2f,\"encode\":%.2f},"
            "\"boxes_active\":%d,\"pipeline\":\"%s\","
                "\"feed_consec_fail\":%llu,\"last_encode_age_ms\":%llu,\"draw_ok\":%llu,\"draw_fail\":%llu,\"ts_draw_ok\":%llu,\"ts_draw_fail\":%llu,\"pipeline_dead\":%s",
            cam, running ? "true" : "false", status,
            (unsigned long long)cap->frames_captured,
            (unsigned long long)cap->frames_dropped,
            (unsigned long long)cap->reconnects,
            (unsigned long long)cap->errors,
            (unsigned long long)cap->usb_resets,
            still_sec,
            v4l2_cap_fps(cap), age,
            cap->watchdog_ms, reconnect_interval_ms,
            cap->width, cap->height,
            (uint32_t)(cfg ? cconfig_geti(cfg, "capture.fps", 30) : 30),
            cap->devpath,
            (unsigned long long)enc_frames,
            (unsigned long long)dec_frames,
            dec_ms, rga_ms, enc_ms, nboxes,
            pipe ? "on" : "off",
            (unsigned long long)feed_fail,
            (unsigned long long)enc_age_ms,
            (unsigned long long)draw_ok,
              (unsigned long long)draw_fail,
              (unsigned long long)ts_ok,
              (unsigned long long)ts_fail,
            pipeline_dead ? "true" : "false");
        reply_json(cfd, PRT_STATS, 1, NULL, extra);
        break;
    }
    case PRT_SET_BOXES: {
        if (!pipe) {
            reply_json(cfd, PRT_SET_BOXES, 0, "pipeline off", NULL);
            break;
        }
        hwpipe_box_t boxes[HWPIPE_MAX_BOXES];
        long ttl = 1000;
        int n = -1;
        if (buf) {
            json_num(buf, "ttl_ms", &ttl);
            n = parse_boxes(buf, boxes, HWPIPE_MAX_BOXES);
        }
        if (n < 0) {
            reply_json(cfd, PRT_SET_BOXES, 0, "bad payload", NULL);
            break;
        }
        /* P9.6a：boxes[] 写与主线程 feed 的画框读并发 -> 持锁。 */
        hwpipe_lock(pipe);
        hwpipe_set_boxes(pipe, boxes, n, (uint64_t)ttl);
        hwpipe_unlock(pipe);
        char extra[64];
        snprintf(extra, sizeof extra, ",\"boxes\":%d,\"ttl_ms\":%ld", n, ttl);
        reply_json(cfd, PRT_SET_BOXES, 1, NULL, extra);
        break;
    }
    case PRT_REQUEST_FRAME: {
        if (!pipe) {
            reply_json(cfd, PRT_REQUEST_FRAME, 0, "pipeline off", NULL);
            break;
        }
        long want_w = 640, want_h = 480;
        if (buf) {
            json_num(buf, "width", &want_w);
            json_num(buf, "height", &want_h);
        }
        if (want_w != 640 || want_h != 480) {
            reply_json(cfd, PRT_REQUEST_FRAME, 0, "only 640x480 supported", NULL);
            break;
        }
        /* P8.4（2026-12-09 缺陷 #4）：拒绝过期帧。相机断流（USB 掉线/
         * udev by-id 符号链接丢失，实测 21min 盲区）时，hwpipe 缓存的
         * "最后一帧"会一直被返回，detector 对死帧"幽灵识人"（200 条
         * 日志坐标 100% 相同）-> 事件永不结束、录像永不 finalize。
         * 判据与主循环重连看门狗同阈值：fd<0（未打开）、age<0（尚无
         * 帧）、age>watchdog_ms（帧过期）均拒绝，错误串含 "frame stale"
         * 供 detector 识别（detector 侧容错 10s 后按"无人"收尾事件）。 */
        long fage = v4l2_cap_last_frame_age_ms(cap);
        if (cap->fd < 0 || fage < 0 || fage > cap->watchdog_ms) {
            char ferr[96];
            snprintf(ferr, sizeof ferr, "frame stale: age=%ldms fd=%d",
                     fage, (int)cap->fd);
            reply_json(cfd, PRT_REQUEST_FRAME, 0, ferr, NULL);
            break;
        }
        static uint8_t nv12_buf[640 * 480 * 3 / 2];
        /* P9.6a：down_bo 读与主线程 feed 的写并发 -> 持锁（~460KB memcpy，
         * 锁内无阻塞 I/O）。 */
        hwpipe_lock(pipe);
        if (hwpipe_latest_nv12(pipe, nv12_buf, sizeof nv12_buf) != 0) {
            hwpipe_unlock(pipe);
            reply_json(cfd, PRT_REQUEST_FRAME, 0, "no frame yet", NULL);
            break;
        }
        hwpipe_unlock(pipe);
        reply_raw(cfd, PRT_REQUEST_FRAME, nv12_buf, sizeof nv12_buf);
        break;
    }
    case PRT_REQUEST_OVERLAY: {
        /* V1.1 RTSP（Probe-3/P9.6）：拉**绘框后** 640x480 NV12。
         * 应答 = 16B 头（u64be ts_v4l2_ns + u64be ts_realtime_ns）+ 460800B NV12。
         * 双时间戳：ts_v4l2 = 驱动硬件采集时刻（帧身份）；ts_realtime =
         * DQBUF 返回的主机 CLOCK_REALTIME（与 rtsp 同钟域，算端到端延迟）。
         * stale 拒绝语义同 REQUEST_FRAME（相机断流时不得回喂死帧）。 */
        if (!pipe) {
            reply_json(cfd, PRT_REQUEST_OVERLAY, 0, "pipeline off", NULL);
            break;
        }
        long fage = v4l2_cap_last_frame_age_ms(cap);
        if (cap->fd < 0 || fage < 0 || fage > cap->watchdog_ms) {
            char ferr[96];
            snprintf(ferr, sizeof ferr, "frame stale: age=%ldms fd=%d",
                     fage, (int)cap->fd);
            reply_json(cfd, PRT_REQUEST_OVERLAY, 0, ferr, NULL);
            break;
        }
        static uint8_t ov_buf[16 + 640 * 480 * 3 / 2];
        /* P9.6a：nv12_bo（绘框后）读与主线程 feed 的写并发 -> 持锁
         * （~460KB memcpy，锁内无阻塞 I/O）。时间戳读取见 .c 头注：良性竞态。 */
        hwpipe_lock(pipe);
        if (hwpipe_latest_overlay_nv12(pipe, ov_buf + 16,
                                       sizeof ov_buf - 16) != 0) {
            hwpipe_unlock(pipe);
            reply_json(cfd, PRT_REQUEST_OVERLAY, 0, "no overlay frame yet", NULL);
            break;
        }
        hwpipe_unlock(pipe);
        /* ns 直存（tv_sec*1e9 + tv_nsec，u64 可容纳 ~584 年） */
        uint64_t tv = (uint64_t)cap->t_v4l2_frame.tv_sec * 1000000000ULL +
                      (uint64_t)cap->t_v4l2_frame.tv_nsec;
        uint64_t tr = (uint64_t)cap->t_rt_frame.tv_sec * 1000000000ULL +
                      (uint64_t)cap->t_rt_frame.tv_nsec;
        ov_buf[0] = (tv >> 56) & 0xff; ov_buf[1] = (tv >> 48) & 0xff;
        ov_buf[2] = (tv >> 40) & 0xff; ov_buf[3] = (tv >> 32) & 0xff;
        ov_buf[4] = (tv >> 24) & 0xff; ov_buf[5] = (tv >> 16) & 0xff;
        ov_buf[6] = (tv >> 8) & 0xff;   ov_buf[7] = tv & 0xff;
        ov_buf[8] = (tr >> 56) & 0xff; ov_buf[9] = (tr >> 48) & 0xff;
        ov_buf[10] = (tr >> 40) & 0xff; ov_buf[11] = (tr >> 32) & 0xff;
        ov_buf[12] = (tr >> 24) & 0xff; ov_buf[13] = (tr >> 16) & 0xff;
        ov_buf[14] = (tr >> 8) & 0xff;  ov_buf[15] = tr & 0xff;
        reply_raw(cfd, PRT_REQUEST_OVERLAY, ov_buf, sizeof ov_buf);
        break;
    }
    case PRT_START_REC: {
        if (!rec) {
            reply_json(cfd, PRT_START_REC, 0, "recorder unavailable", NULL);
            break;
        }
        /* P9.6a：active 状态读与主线程 feed/stop 并发 -> 持 recorder 锁取
         * 快照（recorder_start 内部再持锁重查，双重保障）。 */
        recorder_lock(rec);
        int rec_active = rec->active;
        recorder_unlock(rec);
        if (rec_active) {
            reply_json(cfd, PRT_START_REC, 0, "already recording", NULL);
            break;
        }
        const char *rec_root = cfg ? cconfig_get(cfg, "recording.dir",
                                                 "/opt/petrel/data/recordings") : "/opt/petrel/data/recordings";
        char event[32] = "rec";
        if (buf) {
            /* 容忍 "event" 冒号后空白（协议允许 JSON 任意排版；生产用 proto.py
             * compact，但 UDS 应健壮） */
            const char *e = strstr(buf, "\"event\"");
            if (e) {
                e += strlen("\"event\"");
                while (*e == ' ' || *e == ':' || *e == '\t') e++;
                if (*e == '"') e++;
                int en = 0;
                while (*e && *e != '"' && en < (int)sizeof event - 1) event[en++] = *e++;
                event[en] = 0;
            }
        }
        /* SPS/PPS：MPP 首帧已发过；若 start_rec 晚于首帧，raw 开头必须补写。
         * P9.6a：enc_hdr 与主线程 feed 并发 -> 先持 hwpipe 锁取 SPS/PPS，
         * **锁外**再调 recorder_start（持 recorder 锁）——严禁同时持两锁
         * （锁序约定见 .c 头注 / hwpipe.h）。 */
        uint8_t sps[256];
        size_t sps_sz = 0;
        if (pipe) {
            hwpipe_lock(pipe);
            sps_sz = hwpipe_enc_hdr(pipe, sps, sizeof sps);
            hwpipe_unlock(pipe);
        }
        long enc_fps = cfg ? cconfig_geti(cfg, "pipeline.encode.fps", 30) : 30;
        if (recorder_start(rec, rec_root, cam, event, (int)enc_fps, sps, sps_sz) != 0) {
            reply_json(cfd, PRT_START_REC, 0, "recorder_start failed", NULL);
            break;
        }
        char extra[400];
        recorder_lock(rec);
        snprintf(extra, sizeof extra, ",\"file\":\"%s\"", rec->mp4_path);
        recorder_unlock(rec);
        reply_json(cfd, PRT_START_REC, 1, NULL, extra);
        break;
    }
    case PRT_STOP_REC: {
        if (!rec) {
            reply_json(cfd, PRT_STOP_REC, 0, "recorder unavailable", NULL);
            break;
        }
        /* P9.6a：active 状态读持 recorder 锁取快照（stop 内部再重查）。 */
        recorder_lock(rec);
        int rec_active2 = rec->active;
        recorder_unlock(rec);
        if (!rec_active2) {
            reply_json(cfd, PRT_STOP_REC, 0, "not recording", NULL);
            break;
        }
        char final[400] = {0};
        int sret = recorder_stop(rec, final, sizeof final);
        if (sret < 0) {
            reply_json(cfd, PRT_STOP_REC, 0, "recorder_stop failed", NULL);
            break;
        }
        char extra[560];
        /* sret==1 = 零字节空录像（编码链路失效期间），已删除，标注 empty。
         * P9.6a：bytes_raw/start_unix 与主线程 feed 并发 -> 持锁读
         * （stop 返回后已解锁，start_unix 未被清零）。 */
        recorder_lock(rec);
        snprintf(extra, sizeof extra,
                 ",\"file\":\"%s\",\"bytes\":%llu,\"duration_ms\":%lld,\"empty\":%s",
                 final, (unsigned long long)rec->bytes_raw,
                 (long long)((time(NULL) - rec->start_unix) * 1000),
                 sret == 1 ? "true" : "false");
        recorder_unlock(rec);
        reply_json(cfd, PRT_STOP_REC, 1, NULL, extra);
        break;
    }
    default: {
        char msg[64];
        snprintf(msg, sizeof msg, "unsupported type %d", type);
        reply_json(cfd, type, 0, msg, NULL);
        break;
    }
    }
    free(buf);
    close(cfd);
    return 0;
}

uds_server_t *uds_server_start(const char *sockpath) {
    uds_server_t *s = (uds_server_t *)calloc(1, sizeof *s);
    if (!s) return NULL;
    s->lfd = -1;
    snprintf(s->sockpath, sizeof s->sockpath, "%s", sockpath);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { free(s); return NULL; }
    /* P9.6a：客户端 recv 超时（listen fd 的 sockopt 被 accept 继承）。
     * uds_thread 是独立线程，一个慢死客户端不得挂住服务线程（挂住 =
     * 本路所有 UDS 业务停摆：stats/ping/rec 全死）。5s 对生产客户端
     * （本机 loopback，RTT <1ms）绰绰有余。 */
    struct timeval rcvto = { 5, 0 };
    struct timeval sndto = { 5, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcvto, sizeof rcvto);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sndto, sizeof sndto);
    unlink(sockpath);
    struct sockaddr_un addr; memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", sockpath);
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        fprintf(stderr, "uds: bind %s: %s\n", sockpath, strerror(errno));
        close(fd); free(s); return NULL;
    }
    if (listen(fd, 4) != 0) { close(fd); free(s); return NULL; }
    s->lfd = fd;
    return s;
}

void uds_server_stop(uds_server_t *s) {
    if (!s) return;
    if (s->lfd >= 0) close(s->lfd);
    unlink(s->sockpath);
    free(s);
}

int uds_server_fd(const uds_server_t *s) { return s ? s->lfd : -1; }
