/* ============================================================================
 * probe2.c — V1.1 RTSP Probe-2：最小 RTSP server（RTSP_DESIGN.md §3.2）
 *
 * 验证目标：自研 RTSP（TCP INTERLEAVED + RFC 6184 H.264 payload）能否被
 * ffprobe / VLC / tinyCam / S10+ 手机正常拉流。
 *
 * 协议面（最小但完整的 RTSP/1.0）：
 *   OPTIONS / DESCRIBE / SETUP / PLAY / PAUSE / TEARDOWN
 *   + GET_PARAMETER / SET_PARAMETER（部分客户端会发，200 空回）
 *   CSeq 逐请求回显；Session 从 DESCRIBE 起分配；SETUP 回显 Transport
 *   （interleaved + client_port + server_port）。
 *
 * RTP 面（RFC 6184）：
 *   - channel 0x00，interleaved 帧 $ ch seq(16) len(16) payload
 *   - 单 NALU ≤ 1398B → 单包；> 1398B → FU-A 分片
 *   - 每 AU（access unit）一个 RTP 时间戳，90kHz 钟，15fps → 步进 3600
 *   - AU 末包 M 位置 1；SSRC 固定
 *   - IDR AU 前置缓存的 SPS/PPS（mid-join 关键帧恢复，生产同款行为）
 *   - SDP 带 sprop-parameter-sets（SPS/PPS base64），双保险
 *
 * 源：Annex-B H.264 文件（probe1 输出），15fps 定速回放，文件尾循环
 * （RTP 时间戳保持单调，不回卷——客户端看到的是内容循环）。
 *
 * 编译（设备端）：
 *   gcc -Wall -O2 probe2.c -o probe2 -lpthread
 * 用法： ./probe2 <stream.h264> [port]      默认 8554
 * ==========================================================================*/
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <time.h>
#include <signal.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <fcntl.h>

#define DEFAULT_PORT 8554
#define FPS          15
#define RTP_HZ       90000
#define TS_STEP      (RTP_HZ / FPS)          /* 3600 */
#define FRAME_US     (1000000 / FPS)         /* 66667 */
#define MAX_CLIENTS  8
#define FRAG_MAX     1398                    /* RTP payload 上限（留头开销） */
#define SSRC         0x50455452u             /* "PETR" */
#define MAX_NALU     4096
#define MAX_AU_NAL   8

static uint8_t *file_buf;
static size_t  file_len;
typedef struct { const uint8_t *p; size_t len; int type; } nalu_t;
static nalu_t  nals[MAX_NALU];
static int     n_nals;
typedef struct { int idx[MAX_AU_NAL]; int n; int is_idr; } au_t;
static au_t   *aus;
static int     n_aus;
static uint8_t  sps[512], pps[512];
static size_t  sps_len = 0, pps_len = 0;

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* ---------- Annex-B 解析 ---------- */
static int load_and_parse(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror("fopen stream"); return -1; }
    fseek(f, 0, SEEK_END);
    file_len = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    file_buf = malloc(file_len + 16);
    if (fread(file_buf, 1, file_len, f) != file_len) { fclose(f); return -1; }
    fclose(f);

    /* 收集 start code 后各 NALU 的 [off,len) */
    size_t off = 0;
    while (off + 4 < file_len) {
        int sc = 0;
        if (file_buf[off] == 0 && file_buf[off+1] == 0 && file_buf[off+2] == 1)
            sc = 3;
        else if (file_buf[off] == 0 && file_buf[off+1] == 0 &&
                 file_buf[off+2] == 0 && file_buf[off+3] == 1)
            sc = 4;
        if (!sc) { off++; continue; }
        size_t start = off + sc;
        /* 找下一个 start code */
        size_t nxt = start;
        int sc_found = 0;
        /* 用 nxt+2（3字节 start code 的最小窗口）扫描到文件尾。旧版条件 nxt+3
         * 会让最后一个 NALU 被截断 3 字节 → 每个 loop wrap 重发一个损坏 slice
         * （解码报 bytestream -5）。扫完无 start code 时该 NALU 延伸到 file_len。 */
        while (nxt + 2 < file_len) {
            if (file_buf[nxt] == 0 && file_buf[nxt+1] == 0 &&
                (file_buf[nxt+2] == 1 ||
                 (file_buf[nxt+2] == 0 && nxt + 4 < file_len && file_buf[nxt+3] == 1))) {
                sc_found = 1;
                break;
            }
            nxt++;
        }
        if (!sc_found)
            nxt = file_len;   /* 该 NALU 一直到文件尾 */
        if (n_nals < MAX_NALU && nxt > start) {
            nals[n_nals].p = file_buf + start;
            nals[n_nals].len = nxt - start;
            nals[n_nals].type = file_buf[start] & 0x1F;
            n_nals++;
        }
        off = nxt;
        if (nxt + 3 >= file_len) break;
    }

    /* 组 AU：slice(1/5) 起新 AU；紧贴其前的 7/8 附着；6/9 等丢弃 */
    aus = calloc((size_t)(n_nals + 1) * 2, sizeof(au_t));
    int pend7 = -1, pend8 = -1;
    for (int i = 0; i < n_nals; i++) {
        int t = nals[i].type;
        if (t == 7) { pend7 = i; if (!sps_len && nals[i].len <= sizeof sps) {
                memcpy(sps, nals[i].p, nals[i].len); sps_len = nals[i].len; } continue; }
        if (t == 8) { pend8 = i; if (!pps_len && nals[i].len <= sizeof pps) {
                memcpy(pps, nals[i].p, nals[i].len); pps_len = nals[i].len; } continue; }
        if (t == 1 || t == 5) {
            if (n_aus < n_nals * 2) {
                aus[n_aus].is_idr = (t == 5);
                if (pend7 >= 0) aus[n_aus].idx[aus[n_aus].n++] = pend7;
                if (pend8 >= 0) aus[n_aus].idx[aus[n_aus].n++] = pend8;
                aus[n_aus].idx[aus[n_aus].n++] = i;
                n_aus++;
            }
            pend7 = pend8 = -1;
            continue;
        }
        /* SEI/AUD/其他：丢弃（probe 最小面） */
    }
    return (n_aus > 0 && sps_len && pps_len) ? 0 : -1;
}

/* ---------- SDP ---------- */
static void b64(const uint8_t *in, size_t len, char *out) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = in[i] << 16;
        if (i + 1 < len) v |= in[i+1] << 8;
        if (i + 2 < len) v |= in[i+2];
        out[o++] = T[(v >> 18) & 63];
        out[o++] = T[(v >> 12) & 63];
        out[o++] = (i + 1 < len) ? T[(v >> 6) & 63] : '=';
        out[o++] = (i + 2 < len) ? T[v & 63] : '=';
    }
    out[o] = 0;
}

static char sdp[2048];
static void build_sdp(const char *ip) {
    char sps_b[768], pps_b[768];
    b64(sps, sps_len, sps_b);
    b64(pps, pps_len, pps_b);
    snprintf(sdp, sizeof sdp,
        "v=0\r\n"
        "o=- 0 0 IN IP4 %s\r\n"
        "s=Petrel RTSP (probe2)\r\n"
        "t=0 0\r\n"
        "c=IN IP4 %s\r\n"
        "b=AS:2000\r\n"
        "m=video 0 RTP/AVP 96\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 packetization-mode=1; profile-level-id=64c028; "
        "sprop-parameter-sets=%s,%s\r\n"
        "a=range:npt=0.000-\r\n"
        "a=control:track1\r\n",
        ip, ip, sps_b, pps_b);
}

static uint32_t local_ip(void) {
    static const char *ifs[] = { "wlan0", "eth0", "wlan1", "eno1", "eno1822", NULL };
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq ifr;
    for (int i = 0; ifs[i]; i++) {
        strncpy(ifr.ifr_name, ifs[i], IFNAMSIZ - 1);
        if (ioctl(fd, SIOCGIFADDR, &ifr) == 0) {
            uint32_t ip = ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr;
            close(fd);
            if (ntohl(ip) >= 0x01000000) return ip;
        }
    }
    close(fd);
    return htonl(0x7F000001);
}

/* ---------- 客户端 ---------- */
struct client {
    int fd;
    int playing;
    char session[16];
    uint16_t seq;          /* RTP seq（interleaved seq 复用同值） */
    char reqbuf[8192];
    size_t reqlen;         /* 已收到的请求字节（攒到 \r\n\r\n） */
    uint8_t wbuf[FRAG_MAX + 24];   /* RTP 组包缓冲（每客户端独立） */
    uint64_t sent_au;          /* 已发送 AU 计数（诊断） */
    int64_t blocked_until;     /* 背压：il_write EAGAIN 到限后，到该时间戳前
                                * 跳过该客户端（只影响它自己）—— 2026-12-11
                                * 多客户端实测：慢客户端停读时旧逻辑整帧
                                * 发送循环被 20ms 自旋卡死，拖垮所有客户端 */
    int join_idr;              /* 多客户端广播：刚 PLAY，等发送循环到下一个
                                * IDR 才投送（新客户端加入不重置全局游标，
                                * 已在播客户端 GOP 连续不破坏；对齐生产
                                * petrel-rtsp 语义） */
};
static struct client cli[MAX_CLIENTS];
static int n_cli = 0;
/* 发送游标（全局：handle_request 的 PLAY 跳 IDR，main 节拍推进） */
static int      g_listen_port = DEFAULT_PORT;
static uint64_t g_total_sent = 0;   /* 全局累计发送 AU 数（诊断：ffprobe 运行时是否增长） */
static int      g_cur_au = 0;
static uint32_t g_rtp_ts = 0;
static int64_t  g_next_deadline = 0;

static void logc(const struct client *c, const char *what) {
    char ip[64] = "?";
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    socklen_t sl = sizeof sa;
    if (getpeername(c->fd, (struct sockaddr *)&sa, &sl) == 0)
        inet_ntop(AF_INET, &sa.sin_addr, ip, sizeof ip);
    fprintf(stderr, "[rtsp] %s from %s:%d (cli#%ld)\n", what, ip,
            (int)ntohs(sa.sin_port), (long)(c - cli));
    fflush(stderr);
}

static int rtsp_respond(int fd, int code, const char *status,
                        const char *session, const char *transport,
                        int cseq, const char *extra_hdrs,
                        const char *body, size_t blen) {
    char out[3072];
    int o = snprintf(out, sizeof out,
        "RTSP/1.0 %d %s\r\nServer: petrel-rtsp-probe2\r\n"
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
                      "Content-Type: application/sdp\r\nContent-Length: %zu\r\n\r\n", blen);
        memcpy(out + o, body, blen);
        o += (int)blen;
    } else {
        o += snprintf(out + o, sizeof out - o, "\r\n");
    }
    {   /* 诊断：原始响应 dump（找 ffprobe 放弃根因） */
        FILE *df = fopen("/tmp/petrel-probe2/wire.log", "a");
        if (df) {
            fprintf(df, "=== RESP %d %s (cseq=%d) ===\n%.*s---END---\n",
                    code, status, cseq, o, out);
            fclose(df);
        }
    }
    int total = o; const char *wp = out;
    while (total > 0) {
        int w = (int)write(fd, wp, (size_t)total);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        wp += w; total -= w;
    }
    return 0;
}

/* 解析一行 header（大小写不敏感），返回 value 指针或 NULL */
static const char *hdr_get(const char *buf, size_t len, const char *key) {
    size_t klen = strlen(key);
    for (size_t i = 0; i + klen + 2 < len; i++) {
        if (strncasecmp(buf + i, key, klen) == 0 && buf[i+klen] == ':') {
            i += klen + 1;
            while (i < len && (buf[i] == ' ' || buf[i] == '\t')) i++;
            return buf + i;   /* 到行尾，调用方自己截 */
        }
    }
    return NULL;
}

static int handle_request(struct client *c) {
    /* 请求完整？ */
    char *eol = strstr(c->reqbuf, "\r\n\r\n");
    if (!eol) return 0;
    size_t hlen = (size_t)(eol - c->reqbuf) + 4;
    {   /* 诊断：原始请求 dump */
        FILE *df = fopen("/tmp/petrel-probe2/wire.log", "a");
        if (df) {
            fprintf(df, "=== REQ ===\n%.*s---ENDREQ---\n",
                    (int)hlen, c->reqbuf);
            fclose(df);
        }
    }
    /* 方法 + URL */
    char method[32] = {0}, url[256] = {0};
    sscanf(c->reqbuf, "%31s %255s", method, url);
    int cseq = 0;
    const char *cv = hdr_get(c->reqbuf, hlen, "CSeq");
    if (cv) cseq = atoi(cv);
    logc(c, method);

    if (strcmp(method, "OPTIONS") == 0) {
        rtsp_respond(c->fd, 200, "OK", c->session[0] ? c->session : NULL, NULL,
                     cseq, NULL, NULL, 0);
    } else if (strcmp(method, "DESCRIBE") == 0) {
        if (!c->session[0]) {
            snprintf(c->session, sizeof c->session, "%08x",
                     (unsigned)(rand() ^ (unsigned)now_us()));
        }
        rtsp_respond(c->fd, 200, "OK", c->session, NULL, cseq, NULL, sdp, strlen(sdp));
    } else if (strcmp(method, "SETUP") == 0) {
        if (!c->session[0])
            snprintf(c->session, sizeof c->session, "%08x",
                     (unsigned)(rand() ^ (unsigned)now_us()));
        const char *tv = hdr_get(c->reqbuf, hlen, "Transport");
        if (!tv || !strstr(tv, "interleaved=")) {
            /* 本 server 仅支持 TCP INTERLEAVED（PRD 设计决策，无 UDP 路径）。
             * 461 是标准回退信号：ffmpeg/VLC 收到后会用下一传输（tcp）
             * 重试 SETUP；tinyCam 等默认即 interleaved，不走此分支。 */
            logc(c, "SETUP(no-interleaved) -> 461");
            rtsp_respond(c->fd, 461, "Unsupported Transport", c->session, NULL,
                         cseq, NULL, NULL, 0);
            return 0;
        }
        {
            /* RFC 2326 §10.8：客户端未给 client_port 时 server 必须分配
             * 合法端口（端口 0 非法——严格客户端 ffmpeg 会 EPERM 拒绝）。
             * 对齐 live554/gstreamer：client_port 取客户端值（若给），
             * 否则用监听端口；server_port 恒为监听端口（interleaved 走
             * 同一条 TCP，值仅为满足协议校验）。
             * 注意：先截到行尾再搜（tv 是 reqbuf 内指针，直接 strstr 会
             * 越界搜到后续 header）。 */
            char tval[256] = {0};
            size_t tl = 0;
            while (tl < sizeof tval - 1 && tv[tl] && tv[tl] != '\r' && tv[tl] != '\n') {
                tval[tl] = tv[tl];
                tl++;
            }
            tval[tl] = 0;
            int base = g_listen_port;
            const char *cp = strstr(tval, "client_port=");
            if (cp) {
                int v = atoi(cp + 12);
                if (v >= 1024 && v < 65535) base = v;
            }
            char tr[256];
            snprintf(tr, sizeof tr, "RTP/AVP/TCP;unicast;interleaved=0-1;"
                     "client_port=%d-%d;server_port=%d-%d",
                     base, base + 1, g_listen_port, g_listen_port + 1);
            rtsp_respond(c->fd, 200, "OK", c->session, tr, cseq, NULL, NULL, 0);
        }
    } else if (strcmp(method, "PLAY") == 0) {
          /* 多客户端广播（对齐生产语义）：同一 AU 投给所有 playing 客户端。
           * 2026-12-11 tinyCam 手机实测：app 同时开两条 RTSP 连接（预览+播放器），
           * 旧"单播放器限制"对第二条回 454 -> 播放器收不到数据 -> 黑白闪烁。
           * 新客户端置 join_idr：发送循环到下一个 IDR 才投送（不重置全局游标，
           * 不破坏已在播客户端的 GOP 连续；PLAY 后必须从关键帧起送，否则无
           * SPS/PPS 上下文解码器起不来）。 */
          c->playing = 1;
          c->join_idr = 1;
          if (aus[g_cur_au].is_idr)
              logc(c, "PLAY -> 200 (at IDR)");
          else
              logc(c, "PLAY -> 200 (join at next IDR)");
        /* RFC 2326 §10.8：PLAY 成功应答 = 200 OK（非 201/非 "Playing"）。
         * FFmpeg 严格校验 status_code==RTSP_STATUS_OK(200)；201 会被
         * ff_rtsp_averror 映射为 -1 -> "Operation not permitted"。 */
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
        close(c->fd);
        for (int i = c + 1 - cli; i < n_cli - 1; i++) cli[i] = cli[i+1];
        n_cli--;
        return -1;   /* 标记移除 */
    } else if (strcmp(method, "GET_PARAMETER") == 0 ||
               strcmp(method, "SET_PARAMETER") == 0) {
        rtsp_respond(c->fd, 200, "OK", c->session[0] ? c->session : NULL, NULL,
                     cseq, NULL, NULL, 0);
    } else {
        rtsp_respond(c->fd, 501, "Not Implemented", NULL, NULL, cseq, NULL, NULL, 0);
    }
    /* 清掉已处理请求，保留残余 */
    size_t rem = c->reqlen - hlen;
    if (rem) memmove(c->reqbuf, c->reqbuf + hlen, rem);
    c->reqlen = rem;
    return 0;
}

/* ---------- RTP ---------- */
/* 写一个 interleaved 帧；返回 0 ok / -1 失败
 * RFC 2326 §10.12 帧头 = '$'(1) + channel(1) + length(2, 网络序) = 4 字节。
 * 注意: RTP 序列号已在 RTP 头(hdr[2..3])内, interleaved 头里**不得**再带
 * seq —— 旧版多写了 2 字节 iseq, 严格客户端(FFmpeg/VLC)按 4 字节头解析时
 * 把 iseq 误当 length → 整条流帧错位 → 0 解码包。custom verify 曾按 6 字节
 * 自洽解析, 造成假 PASS。 */
static int il_write(int fd, const uint8_t *pkt, int len) {
    uint8_t buf[FRAG_MAX + 16];
    if (len > FRAG_MAX) { errno = EINVAL; return -1; }
    buf[0] = '$'; buf[1] = 0x00;                       /* chan 0 = RTP */
    buf[2] = (uint8_t)(len >> 8); buf[3] = (uint8_t)(len & 0xFF);
    memcpy(buf + 4, pkt, (size_t)len);
    int total = len + 4; const uint8_t *bp = buf;
    int64_t spin_until = now_us() + 20000;   /* EAGAIN 限时 20ms 后放弃 */
    while (total > 0) {
        int w = (int)write(fd, bp, (size_t)total);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                /* 客户端停读、TCP 窗口满：绝不无限紧循环（会卡死主循环、
                 * 停发一切）。限时重试，超时返回 -1 -> 上层 drop 该客户端
                 * （背压丢帧，不挂死 —— 生产同款语义）。 */
                if (now_us() > spin_until) return -1;
                continue;
            }
            return -1;
        }
        bp += w; total -= w;
    }
    return 0;
}

/* 一个 NALU → 1 个 RTP 包（短）或 FU-A 多包（长）。
 * 返回发送包数，-1 失败。 */
static int rtp_nalu(int fd, uint8_t *wbuf, uint16_t *seq, uint32_t ts, int mark,
                    const uint8_t *p, size_t len) {
    int sent = 0;
    /* 单包路径：12B 头 + NALU 必须 <= FRAG_MAX（il_write 上限）。
     * 旧判据 len<=FRAG_MAX 越界 EINVAL；FU-A chunk 上限同理错
     *（2026-12-11 彩条流 2041B slice 实测：全流 WRITE_FAIL；灰度
     * 测试流 817B/AU 从未触发，bug 潜伏）。 */
    if (len <= (size_t)(FRAG_MAX - 12)) {
        uint8_t hdr[12];
        hdr[0] = 0x80;                                            /* V=2 CC=0 */
        hdr[1] = (uint8_t)(mark << 7 | 96);                       /* M | PT=96 */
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
    /* FU-A */
    uint8_t fi = (uint8_t)((p[0] & 0xE0) | 28);
    size_t off = 1;
    int first = 1;
    while (off < len || first) {
        size_t chunk = len - off;
        if (chunk > (size_t)(FRAG_MAX - 14)) chunk = FRAG_MAX - 14;   /* 14B FU-A 头 */
        int last = (off + chunk >= len);
        uint8_t hdr[14];
        hdr[0] = 0x80;                                            /* V=2 CC=0 */
        hdr[1] = (uint8_t)(mark << 7 | 96);                       /* M | PT=96 */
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
        (*seq)++; sent++;
        off += chunk;
        first = 0;
    }
    return sent;
}

/* 发一个 AU 给客户端；-1 表示该客户端已废 */
static int au_send(struct client *c, const au_t *a, uint32_t ts) {
    if (a->is_idr) {
        if (rtp_nalu(c->fd, c->wbuf, &c->seq, ts, 0, sps, sps_len) < 0) return -1;
        if (rtp_nalu(c->fd, c->wbuf, &c->seq, ts, 0, pps, pps_len) < 0) return -1;
    }
    int n_slices = 0;
    for (int i = 0; i < a->n; i++)
        if (nals[a->idx[i]].type != 7 && nals[a->idx[i]].type != 8) n_slices++;
    int done = 0;
    for (int i = 0; i < a->n; i++) {
        int t = nals[a->idx[i]].type;
        if (t == 7 || t == 8) continue;   /* IDR 已用缓存前置 */
        done++;
        int mark = (done == n_slices);
        if (rtp_nalu(c->fd, c->wbuf, &c->seq, ts, mark,
                     nals[a->idx[i]].p, nals[a->idx[i]].len) < 0)
            return -1;
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *path = (argc > 1) ? argv[1] : "/tmp/petrel-probe1/out.h264";
    int port = (argc > 2) ? atoi(argv[2]) : DEFAULT_PORT;
    setvbuf(stderr, NULL, _IONBF, 0);
    signal(SIGPIPE, SIG_IGN);
    srand((unsigned)now_us());

    if (load_and_parse(path) != 0) {
        fprintf(stderr, "[rtsp] stream parse FAIL: %s (nals=%d aus=%d sps=%zu pps=%zu)\n",
                path, n_nals, n_aus, sps_len, pps_len);
        return 2;
    }
    uint32_t lip = local_ip();
    build_sdp(inet_ntoa(*(struct in_addr *)&lip));
    int n_idr = 0;
    for (int i = 0; i < n_aus; i++) if (aus[i].is_idr) n_idr++;
    fprintf(stderr,
        "[rtsp] loaded %s: %zu B, nals=%d aus=%d (idr=%d), sps=%zuB pps=%zuB\n",
        path, file_len, n_nals, n_aus, n_idr, sps_len, pps_len);
    fprintf(stderr,
        "[rtsp] ready: rtsp://%s:%d/combined  (loop @%d fps, %d AUs)\n",
        inet_ntoa(*(struct in_addr *)&lip), port, FPS, n_aus);
    fflush(stderr);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in la = {0};
    la.sin_family = AF_INET;
    la.sin_addr.s_addr = htonl(INADDR_ANY);
    la.sin_port = htons((uint16_t)port);
    if (bind(lfd, (struct sockaddr *)&la, sizeof la) != 0 || listen(lfd, 8) != 0) {
        perror("bind/listen");
        return 3;
    }

    g_listen_port = port;
    g_cur_au = 0;
    g_rtp_ts = 0;
    g_next_deadline = now_us();

    for (;;) {
        int64_t now = now_us();
        long tmo = (g_next_deadline - now + 999) / 1000;
        if (tmo < 0) tmo = 0;
        if (tmo > 50) tmo = 50;

        struct pollfd pfd[MAX_CLIENTS + 1];
        memset(pfd, 0, sizeof pfd);   /* 清零：防 stale revents 让同轮新 accept
                                        * 的 fd 被误 read（EAGAIN 竞态，见复盘） */
        pfd[0].fd = lfd; pfd[0].events = POLLIN;
        for (int i = 0; i < n_cli; i++) {
            pfd[i+1].fd = cli[i].fd;
            pfd[i+1].events = POLLIN;
            pfd[i+1].revents = 0;
        }
        pfd[0].revents = 0;
        int pr = poll(pfd, (nfds_t)(n_cli + 1), (int)tmo);
        if (pr > 0 && (pfd[0].revents & (POLLIN | POLLHUP))) {
            struct sockaddr_in ca;
            socklen_t cl = sizeof ca;
            int cfd = accept(lfd, (struct sockaddr *)&ca, &cl);
            if (cfd >= 0 && n_cli < MAX_CLIENTS) {
                struct client *c = &cli[n_cli++];
                memset(c, 0, sizeof *c);
                c->fd = cfd;
                int np = 1;
                setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &np, sizeof np);
                /* 非阻塞：客户端不读时 write 返回 EAGAIN -> au_send 报错 ->
                 * 主动断开（drop 该客户端，绝不阻塞主循环/其他连接）——
                 * 生产"背压丢帧不挂死"同款 */
                int fl = fcntl(cfd, F_GETFL, 0);
                fcntl(cfd, F_SETFL, fl | O_NONBLOCK);
                logc(c, "CONNECT");
            } else if (cfd >= 0) {
                close(cfd);
            }
        }
        if (pr > 0) {
            for (int i = 0; i < n_cli; i++) {
                if (!(pfd[i+1].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                if (cli[i].reqlen < sizeof cli[i].reqbuf - 1) {
                    ssize_t r = read(cli[i].fd, cli[i].reqbuf + cli[i].reqlen,
                                     sizeof cli[i].reqbuf - 1 - cli[i].reqlen);
                    if (r < 0) {
                        if (errno == EAGAIN || errno == EWOULDBLOCK)
                            continue;   /* 非阻塞、暂无数据 —— 不是断开！ */
                        logc(&cli[i], "READ_ERR");
                        close(cli[i].fd);
                        for (int j = i; j < n_cli - 1; j++) cli[j] = cli[j+1];
                        n_cli--; i--;
                        continue;
                    }
                    if (r == 0) {
                        logc(&cli[i], "CLOSED");
                        /* 观测：断开时 dump 未解析的残余请求缓冲
                         * （区分"零字节断开" vs "有请求但没解析完"）。 */
                        if (cli[i].reqlen > 0) {
                            FILE *df = fopen("/tmp/petrel-probe2/wire.log", "a");
                            if (df) {
                                fprintf(df, "=== CLOSED leftover reqlen=%zu ===\n%.*s---\n",
                                        cli[i].reqlen, (int)cli[i].reqlen,
                                        cli[i].reqbuf);
                                fclose(df);
                            }
                        }
                        close(cli[i].fd);
                        for (int j = i; j < n_cli - 1; j++) cli[j] = cli[j+1];
                        n_cli--; i--;
                        continue;
                    }
                    cli[i].reqlen += (size_t)r;
                    cli[i].reqbuf[cli[i].reqlen] = 0;
                    /* 观测（手机兼容排查，只读不改协议）：每次 read 的前
                     * 256B hexdump 进 wire.log —— 定位"CONNECT 后零请求"
                     * 客户端到底发了什么（LF-only? 私有协议? 纯噪音?）。 */
                    {
                        FILE *df = fopen("/tmp/petrel-probe2/wire.log", "a");
                        if (df) {
                            size_t n = (size_t)r < 256 ? (size_t)r : 256;
                            const uint8_t *hp = (const uint8_t *)(cli[i].reqbuf
                                        + cli[i].reqlen - (size_t)r);
                            fprintf(df, "=== READ r=%zd hex ===\n", r);
                            for (size_t k = 0; k < n; k++)
                                fprintf(df, "%02x", hp[k]);
                            fprintf(df, "\n---\n");
                            fclose(df);
                        }
                    }
                }
                if (handle_request(&cli[i]) < 0) { i--; continue; }
            }
        }
        /* 发送节拍 */
        now = now_us();
        if (now >= g_next_deadline && n_aus > 0) {
            const au_t *a = &aus[g_cur_au];
            for (int i = 0; i < n_cli; i++) {
                if (!cli[i].playing) continue;
                if (cli[i].blocked_until && now < cli[i].blocked_until)
                    continue;   /* 该客户端 TCP 窗口满，本帧跳过（不影响他人）*/
                if (cli[i].join_idr) {
                    if (!a->is_idr) continue;   /* 等下一个 IDR 再投送 */
                    cli[i].join_idr = 0;
                }
                if (au_send(&cli[i], a, g_rtp_ts) < 0) {
                    /* 背压：仅该客户端停发 ~500ms（约 7-8 帧）后重试；
                     * 客户端活着时 TCP 窗口会恢复（丢几帧而已），不必踢掉
                     * 重连。真正断连由 read 侧 r==0/READ_ERR 兜底。 */
                    cli[i].blocked_until = now + 500000;
                    logc(&cli[i], "WRITE_FAIL -> blocked 500ms");
                    continue;
                }
                cli[i].sent_au++;
                g_total_sent++;
            }
            if ((g_cur_au % 15) == 0) {   /* ~1s 心跳（发送循环之后采样） */
                char hb[160] = {0};
                int o = 0;
                for (int i = 0; i < n_cli; i++)
                    o += snprintf(hb + o, sizeof hb - o, " cli%d[play=%d,sent=%llu]",
                                  i, cli[i].playing, (unsigned long long)cli[i].sent_au);
                fprintf(stderr, "[rtsp] HEARTBEAT au=%d total_sent=%llu%s\n",
                        g_cur_au, (unsigned long long)g_total_sent, hb);
                fflush(stderr);
            }
            g_cur_au = (g_cur_au + 1) % n_aus;
            g_rtp_ts += TS_STEP;
            g_next_deadline += FRAME_US;
            if (now - g_next_deadline > 200000) g_next_deadline = now;  /* 掉拍重同步 */
        }
    }
}
