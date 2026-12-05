#include "uds_server.h"

#include <errno.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "common/proto.h"

#define HDR_LEN 5
#define MAX_PAYLOAD (1u << 20)

struct uds_server {
    int lfd;
    char sockpath[160];
    uint64_t requests;
};

/* 构造 response：{ok:true, ...extra} 或 {ok:false,error:...} */
static void reply(uds_server_t *s, int cfd, int type, int ok, const char *err,
                  const char *extra_json) {
    char payload[2048];
    if (ok) {
        snprintf(payload, sizeof payload, "{\"ok\":true,%s}",
                 extra_json ? extra_json + 1 : "");// extra_json 形如 ",\"k\":v" 或 NULL
    } else {
        snprintf(payload, sizeof payload, "{\"ok\":false,\"error\":\"%s\"}", err ? err : "unknown");
    }
    uint32_t len = (uint32_t)strlen(payload);
    uint8_t hdr[HDR_LEN];
    hdr[0] = (uint8_t)type;
    hdr[1] = (len >> 24) & 0xff; hdr[2] = (len >> 16) & 0xff;
    hdr[3] = (len >> 8) & 0xff;  hdr[4] = len & 0xff;
    (void)s;
    send(cfd, hdr, HDR_LEN, 0);
    send(cfd, payload, len, 0);
}

static long cfg_ms(const cconfig_t *cfg, const char *key, long def) {
    return cfg ? cconfig_geti(cfg, key, def) : def;
}

int uds_server_handle(uds_server_t *s, const v4l2_cap_t *cap, const char *cam,
                      long reconnect_interval_ms, const cconfig_t *cfg) {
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

    /* 读 payload（P1 只消费 stats/ping，payload 可为空） */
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
        (void)buf;   /* P1：忽略请求 payload */
        free(buf);
    }

    s->requests++;

    switch (type) {
    case PRT_PING: {
        reply(s, cfd, PRT_PING, 1, NULL, NULL);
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
        snprintf(extra, sizeof extra,
            ",\"cam\":\"%s\",\"running\":%s,\"status\":\"%s\","
            "\"frames_captured\":%llu,\"frames_dropped\":%llu,"
            "\"reconnects\":%llu,\"errors\":%llu,"
            "\"fps_avg\":%.2f,\"last_frame_age_ms\":%ld,"
            "\"watchdog_ms\":%d,\"reconnect_interval_ms\":%ld,"
            "\"width\":%u,\"height\":%u,\"fps_target\":%u,"
            "\"devpath\":\"%s\"",
            cam, running ? "true" : "false", status,
            (unsigned long long)cap->frames_captured,
            (unsigned long long)cap->frames_dropped,
            (unsigned long long)cap->reconnects,
            (unsigned long long)cap->errors,
            v4l2_cap_fps(cap), age,
            cap->watchdog_ms, reconnect_interval_ms,
            cap->width, cap->height, (uint32_t)cfg_ms(cfg, "capture.fps", 30),
            cap->devpath);
        reply(s, cfd, PRT_STATS, 1, NULL, extra);
        break;
    }
    default: {
        char msg[64]; snprintf(msg, sizeof msg, "unsupported type %d", type);
        reply(s, cfd, type, 0, msg, NULL);
        break;
    }
    }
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
