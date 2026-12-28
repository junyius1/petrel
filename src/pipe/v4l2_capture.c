#include "v4l2_capture.h"
#include "cconfig.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <linux/videodev2.h>

#define MJPG_FOURCC v4l2_fourcc('M','J','P','G')

static const char *APP = "v4l2cap";

static void ts_now(struct timespec *ts) { clock_gettime(CLOCK_MONOTONIC, ts); }
static double ts_diff_ms(const struct timespec *a, const struct timespec *b) {
    return (double)(b->tv_sec - a->tv_sec) * 1000.0 + (double)(b->tv_nsec - a->tv_nsec) / 1e6;
}

/* ---------- 能力探测 ---------- */

int v4l2_probe(const char *devpath, uint32_t width, uint32_t height,
               uint32_t fps, char *detail, size_t detail_sz) {
    if (!detail) detail_sz = 0;
    int fd = open(devpath, O_RDONLY);
    if (fd < 0) {
        if (detail) snprintf(detail, detail_sz, "open %s: %s", devpath, strerror(errno));
        return -1;
    }

    struct v4l2_format fmt = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    if (ioctl(fd, VIDIOC_G_FMT, &fmt) != 0) {
        if (detail) snprintf(detail, detail_sz, "G_FMT: %s", strerror(errno));
        close(fd); return -2;
    }

    int have_mjpg_wh = 0, have_fps = 0, have_fmt_ok = 0;
    char mjpg_line[128] = "(none)", fps_line[128] = "(none)";

    /* 遍历所有格式，确认 MJPG 存在（capability 允许 G_FMT 返回当前格式） */
    struct v4l2_fmtdesc fdsc = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    while (ioctl(fd, VIDIOC_ENUM_FMT, &fdsc) == 0) {
        if (fdsc.pixelformat == MJPG_FOURCC) { have_fmt_ok = 1; break; }
        fdsc.index++;
    }

    for (unsigned i = 0; i < 64; i++) {
        struct v4l2_frmsizeenum fs = { .index = i, .pixel_format = MJPG_FOURCC };
        if (ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fs) != 0) break;
        uint32_t w, h;
        if (fs.type == V4L2_FRMSIZE_TYPE_DISCRETE) { w = fs.discrete.width; h = fs.discrete.height; }
        else if (fs.type == V4L2_FRMSIZE_TYPE_STEPWISE) { w = fs.stepwise.min_width; h = fs.stepwise.min_height; }
        else continue;
        if (w == width && h == height) {
            have_mjpg_wh = 1;
            snprintf(mjpg_line, sizeof mjpg_line, "%ux%u MJPG", w, h);
        }
    }
    if (!have_mjpg_wh && detail_sz) snprintf(mjpg_line, sizeof mjpg_line, "(no %ux%u MJPG)", width, height);

    for (unsigned i = 0; i < 32; i++) {
        struct v4l2_frmivalenum iv;
        memset(&iv, 0, sizeof iv);
        iv.index = i; iv.pixel_format = MJPG_FOURCC; iv.width = width; iv.height = height;
        if (ioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &iv) != 0) break;
        if (iv.type != V4L2_FRMIVAL_TYPE_DISCRETE) continue;
        if (iv.discrete.numerator == 0) continue;
        double f = (double)iv.discrete.denominator / (double)iv.discrete.numerator;
        if (f > 0 && f <= (double)fps + 0.01 && f >= (double)fps - 0.5) {
            have_fps = 1;
            snprintf(fps_line, sizeof fps_line, "%.2f fps", f);
        }
    }
    if (!have_fps && detail_sz) snprintf(fps_line, sizeof fps_line, "(no <= %.0u fps)", (unsigned)fps);

    close(fd);
    if (detail) snprintf(detail, detail_sz, "fmt=%s %s | size=%s | rate=%s",
                         have_fmt_ok ? "MJPG-ok" : "NO-MJPG",
                         (fmt.fmt.pix.width ? "cur=" : ""),
                         mjpg_line, fps_line);

    if (!have_fmt_ok || !have_mjpg_wh || !have_fps) return -3;
    return 0;
}

/* ---------- 打开 / 关闭 ---------- */

/* 配置化 V4L2 控制下发（2026-12-06）：
 * 芯片默认 exposure_auto_priority=1；同链路 A/B 实测 AEP=1 → ~26.6 fps，
 * AEP=0 → ~28.8 fps（PRD §2.2 修订）。V4L2 控制不跨进程持久——重启/USB
 * 重枚举后复位，故每次 open（含重连）重下发。
 * 注意：早期"15.7 fps vs 29 fps"的归因有误——15.7 实为 USB 线接松所致
 *（与 AEP 无关），见 PRD §2.2 实测修订。
 * 配置键支持两种形式：
 *   0x........（hex ID）：直用该 V4L2 控制 ID（本方案主路径）。
 *   普通名：VIDIOC_QUERY_EXT_CTRL 按名解析（仅对 int/menu 类控制有效）。
 * 为何不统一按名：4.4 内核（本机 4.4.194）VIDIOC_QUERY_EXT_CTRL 按名查询
 * ① 不接受 bool 类控制（AEP 即 bool → EINVAL），② 返回的是人类可读名
 * "Exposure, Auto Priority" 而非 programmatic 名，匹配不可靠；老
 * VIDIOC_QUERYCTRL 扫描更漏掉 AEP。而按 ID 的 QUERY_EXT_CTRL / G_CTRL /
 * S_CTRL 在两台 EP17 相机上实测全部工作（2026-12-06 ctrlprobe）。
 * V4L2_CID_EXPOSURE_AUTO_PRIORITY = 0x009a0903 属标准用户控制区，跨芯片
 * 稳定（本设备头文件未定义该宏，故配置直接写 ID）。
 * 单个控制缺失/失败只告警——另一相机可能没有该控制，不能因此拒开。 */
struct apply_ctx { int fd; const char *cam; int n_ok; int n_fail; };

static void apply_one(const char *name, const char *val, void *user) {
    struct apply_ctx *ax = (struct apply_ctx *)user;
    unsigned int cid;
    if (name[0] == '0' && (name[1] == 'x' || name[1] == 'X')) {
        cid = (unsigned int)strtoul(name, NULL, 16);      /* hex ID 直用 */
    } else {
        struct v4l2_query_ext_ctrl qc;
        memset(&qc, 0, sizeof qc);
        snprintf(qc.name, sizeof qc.name, "%s", name);
        if (ioctl(ax->fd, VIDIOC_QUERY_EXT_CTRL, &qc) != 0) {
            fprintf(stderr, "v4l2cap: [%s] control '%s' unavailable: %s\n",
                    ax->cam, name, strerror(errno));
            ax->n_fail++;
            return;
        }
        cid = qc.id;
    }
    /* 老内核(4.4)头没有 VIDIOC_S_EXT_CTRL（单数）；逐个下发用始终存在的
     * 遗留单数 VIDIOC_S_CTRL / VIDIOC_G_CTRL（v4l2_control{ id, value }），
     * 跨内核最可移植。查询用 VIDIOC_QUERY_EXT_CTRL（按名解析，老内核亦有）。 */
    struct v4l2_control sc = { .id = cid,
                               .value = (uint32_t)strtol(val, NULL, 0) };  /* base 0：同 cconfig */
    if (ioctl(ax->fd, VIDIOC_S_CTRL, &sc) != 0) {
        fprintf(stderr, "v4l2cap: [%s] set %s=%s FAILED: %s\n",
                ax->cam, name, val, strerror(errno));
        ax->n_fail++;
        return;
    }
    /* 读回确认（芯片可能裁剪取值） */
    struct v4l2_control gc = { .id = cid };
    int rb_ok = 0;
    if (ioctl(ax->fd, VIDIOC_G_CTRL, &gc) == 0) {
        rb_ok = 1;
        if (gc.value != sc.value) {
            fprintf(stderr, "v4l2cap: [%s] %s set=%u readback=%u MISMATCH\n",
                    ax->cam, name, (unsigned)sc.value, (unsigned)gc.value);
        }
    }
    if (rb_ok && gc.value == sc.value)
        fprintf(stderr, "v4l2cap: [%s] %s=%u applied\n",
                ax->cam, name, (unsigned)sc.value);
    ax->n_ok++;
}

/* 释放已 mmap 的 V4L2 缓冲（幂等）。
 * P8（2026-12-07 长稳）：mmap 映射持有 video 节点——open 失败路径只 close(fd)
 * 不 munmap 时，泄漏的映射令同路径后续所有 open 的 S_FMT 永远 EBUSY，
 * 重连循环被**自己**锁死（实测 run#2/#3 各累积 8/16 个残留映射后无法恢复，
 * 最终需 USB 重绑定/断电）。任何 REQBUFS 之后的失败路径必须经此释放。 */
static void cap_release_bufs(v4l2_cap_t *cap) {
    for (int i = 0; i < V4L2_MAX_BUFS; i++) {
        if (cap->bufs[i].ptr && cap->bufs[i].ptr != MAP_FAILED)
            munmap(cap->bufs[i].ptr, cap->bufs[i].len);
        cap->bufs[i].ptr = NULL; cap->bufs[i].queued = 0;
    }
    cap->bufsz = 0;
    cap->base = NULL;
    /* 上一帧 MJPG 副本（帧定格看门狗）：close/失败路径统一释放，防重连泄漏 */
    free(cap->prev_frame);
    cap->prev_frame = NULL;
    cap->prev_frame_len = 0;
}

int v4l2_cap_open(v4l2_cap_t *cap, const cconfig_t *cfg) {
    int fd = open(cap->devpath, O_RDWR | O_NONBLOCK);
    if (fd < 0) { fprintf(stderr, "%s: open %s: %s\n", APP, cap->devpath, strerror(errno)); return -1; }


    struct v4l2_format fmt = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                               .fmt.pix.width = cap->width, .fmt.pix.height = cap->height,
                               .fmt.pix.pixelformat = MJPG_FOURCC, .fmt.pix.field = V4L2_FIELD_ANY };
    if (ioctl(fd, VIDIOC_S_FMT, &fmt) != 0) {
        fprintf(stderr, "%s: S_FMT: %s\n", APP, strerror(errno)); close(fd); return -1;
    }

    struct v4l2_streamparm sp = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    if (ioctl(fd, VIDIOC_G_PARM, &sp) == 0) {
        /* timeperframe = 秒/帧：30 fps => 1/30 s → numerator=1, denominator=30 */
        sp.parm.capture.timeperframe.numerator = 1;
        sp.parm.capture.timeperframe.denominator = cap->fps;
        ioctl(fd, VIDIOC_S_PARM, &sp);
    }

    /* 配置化控制下发（AEP 等）：S_FMT/S_PARM 之后（部分驱动会重置控制），
     * REQBUFS/STREAMON 之前。断连重连走同一路径 → 控制自动重下发。 */
    {
        char prefix[48];
        snprintf(prefix, sizeof prefix, "cameras.%s.controls", cap->cam);
        struct apply_ctx ax = { .fd = fd, .cam = cap->cam };
        int n = cconfig_foreach_prefix(cfg, prefix, apply_one, &ax);
        fprintf(stderr, "v4l2cap: [%s] controls: %d configured, %d ok, %d fail\n",
                cap->cam, n, ax.n_ok, ax.n_fail);
    }

    struct v4l2_requestbuffers rb = { .count = cap->nbuf,
                                      .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                      .memory = V4L2_MEMORY_MMAP };
    if (ioctl(fd, VIDIOC_REQBUFS, &rb) != 0) {
        fprintf(stderr, "%s: REQBUFS %u: %s\n", APP, cap->nbuf, strerror(errno)); close(fd); return -1;
    }
    cap->bufsz = 0;
    cap->base = NULL;
    for (unsigned i = 0; i < rb.count && i < V4L2_MAX_BUFS; i++) {
        struct v4l2_buffer b = { .index = i, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (ioctl(fd, VIDIOC_QUERYBUF, &b) != 0) {
            fprintf(stderr, "%s: QUERYBUF %u: %s\n", APP, i, strerror(errno));
            cap_release_bufs(cap); close(fd); return -1;
        }
        cap->bufs[i].idx = (int)i;
        cap->bufs[i].len = b.length;
        if (cap->bufsz < b.length) cap->bufsz = b.length;
        cap->bufs[i].ptr = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
        cap->bufs[i].queued = 0;
        if (cap->bufs[i].ptr == MAP_FAILED) {
            fprintf(stderr, "%s: mmap %u: %s\n", APP, i, strerror(errno));
            cap_release_bufs(cap); close(fd); return -1;
        }
    }
    for (unsigned i = 0; i < rb.count && i < V4L2_MAX_BUFS; i++) {
        struct v4l2_buffer b = { .index = i, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (ioctl(fd, VIDIOC_QBUF, &b) != 0) {
            fprintf(stderr, "%s: QBUF %u: %s\n", APP, i, strerror(errno));
            cap_release_bufs(cap); close(fd); return -1;
        }
        cap->bufs[i].queued = 1;
    }

    enum v4l2_buf_type bt = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_STREAMON, &bt) != 0) {
        fprintf(stderr, "%s: STREAMON: %s\n", APP, strerror(errno));
        cap_release_bufs(cap); close(fd); return -1;
    }

    cap->fd = fd;
    /* 累计统计（frames_captured/frames_dropped/reconnects/errors）跨重连保留；
     * 仅重置本段状态：首帧未到、段起点时间（fps 按段起算）、首帧锚点
     * （帧定格看门狗：开段瞬间 t_last_distinct=t_open，首帧到达即更新） */
    cap->have_last = 0;
    ts_now(&cap->t_open);
    cap->t_last_distinct = cap->t_open;
    return 0;
}

void v4l2_cap_close(v4l2_cap_t *cap) {
    if (cap->fd >= 0) {
        enum v4l2_buf_type bt = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(cap->fd, VIDIOC_STREAMOFF, &bt);   /* 尽力而为 */
        close(cap->fd);
        cap->fd = -1;
    }
    cap_release_bufs(cap);
}

/* ---------- DQBUF ---------- */

int v4l2_cap_dqbuf(v4l2_cap_t *cap) {
    if (cap->fd < 0) return -1;
    struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    if (ioctl(cap->fd, VIDIOC_DQBUF, &b) != 0) {
        if (errno == EAGAIN) return -2;
        fprintf(stderr, "%s: DQBUF: %s\n", APP, strerror(errno));
        cap->errors++;
        return -1;                       /* 硬错误 → 重连 */
    }
    cap->frames_captured++;
    ts_now(&cap->t_last_frame);
    /* 帧定格看门狗：MJPG 域字节比对（未压缩，memcmp 最便宜）。
     * 健康相机逐帧字节不同（2026-12-28 实证：NIR 615KB 帧 30/30 differs，
     * 传感器读出噪声 + MJPG 熵编码使其字节级必然不同）；驱动定格 = 重发
     * 同一帧缓存 → 字节相同 → t_last_distinct 冻结，main.c 据此在
     * no_frame_reset_sec 后升级 USB 复位。首帧（无 prev）= 内容变化。 */
    if (b.length > 0) {
        int distinct = 1;
        if (cap->prev_frame && cap->prev_frame_len == b.length) {
            /* 帧长恒定（EP17 实测逐帧同长）：原地比对+复用缓冲，免逐帧分配 */
            distinct = (memcmp(cap->prev_frame, cap->bufs[b.index].ptr,
                               b.length) != 0);
            memcpy(cap->prev_frame, cap->bufs[b.index].ptr, b.length);
        } else {
            cap->prev_frame = (char *)realloc(cap->prev_frame, b.length);
            if (cap->prev_frame) {
                memcpy(cap->prev_frame, cap->bufs[b.index].ptr, b.length);
                cap->prev_frame_len = b.length;
            } else {
                cap->prev_frame_len = 0;   /* OOM：保守不触发 */
            }
        }
        if (distinct)
            cap->t_last_distinct = cap->t_last_frame;
    }
    cap->have_last = 1;
    cap->latest_idx = b.index;
    /* V1.1：双时间戳（V4L2 硬件 ts + 主机 REALTIME，PRT_REQUEST_OVERLAY 用）。
     * b.timestamp 是 struct timeval（tv_sec + tv_usec，微秒）-> 转 timespec ns。 */
    cap->t_v4l2_frame.tv_sec = (long)(b.timestamp.tv_sec);
    cap->t_v4l2_frame.tv_nsec = (long)(b.timestamp.tv_usec * 1000);
    {
        struct timespec rt;
        clock_gettime(CLOCK_REALTIME, &rt);
        cap->t_rt_frame = rt;
    }

    /* P3：DQBUF 与 QBUF 之间交给消费侧（hwpipe 解码）。
     * 背压：busy 超限（>1）时跳过本帧（留在驱动队列 → V4L2 自然丢帧），
     * 保证解码不追不上时不无限积压。 */
    if (cap->frame_sink && b.length > 0) {
        if (cap->frame_sink_busy > 1) {
            cap->frames_dropped++;
        } else {
            cap->frame_sink_busy++;
            cap->frame_sink(cap->frame_sink_user, cap->bufs[b.index].ptr, b.length);
            cap->frame_sink_busy--;
        }
    }

    if (ioctl(cap->fd, VIDIOC_QBUF, &b) != 0) {
        fprintf(stderr, "%s: re-QBUF: %s\n", APP, strerror(errno));
        cap->errors++;
        return -1;
    }
    return 0;
}

int v4l2_cap_watchdog(v4l2_cap_t *cap) {
    if (cap->fd < 0 || !cap->have_last) return 0;      /* 未运行/首帧未到不算断连 */
    struct timespec now; ts_now(&now);
    return ts_diff_ms(&cap->t_last_frame, &now) > (double)cap->watchdog_ms;
}

double v4l2_cap_fps(const v4l2_cap_t *cap) {
    if (cap->fd < 0 || cap->frames_captured == 0) return 0.0;
    struct timespec now; ts_now(&now);
    double ms = ts_diff_ms(&cap->t_open, &now);
    return ms > 0 ? cap->frames_captured * 1000.0 / ms : 0.0;
}

long v4l2_cap_last_frame_age_ms(const v4l2_cap_t *cap) {
    if (!cap->have_last) return -1;
    struct timespec now; ts_now(&now);
    return (long)ts_diff_ms(&cap->t_last_frame, &now);
}

/* ---------- USB 带宽 ---------- */

/* by-id 符号链接（-> /dev/videoN）-> /sys/class/video4linux/videoN/device 真实路径
 * （.../usb<BUS>/<PORT>/<PORT>:<IF>）-> USB 设备 sysfs 目录 /sys/bus/usb/devices/<PORTPATH>。
 * PORTPATH = 路径中最后一个含 ':' 的 token（接口）冒号前部分（如 5-1 / 1-1.2）。
 * 注意：glibc FORTIFY 的 __realpath_chk 要求 resolved 缓冲 >= PATH_MAX(4096)，
 * 否则即使实际路径很短也会 abort。失败返回 -1（设备未接/无 sysfs）。 */
int v4l2_cap_usb_sysdir(const char *devpath, char *out, size_t outsz) {
    char real[4096], node[4200];
    if (realpath(devpath, real) == NULL) return -1;
    const char *base = strrchr(real, '/');
    base = base ? base + 1 : real;
    if (strncmp(base, "video", 5) != 0) return -1;
    snprintf(node, sizeof node, "/sys/class/video4linux/%s/device", base);
    if (realpath(node, real) == NULL) return -1;
    /* 最后一个含 ':' 的 token 形如 5-1:1.0；冒号前 = 设备端口路径 5-1 */
    char *copy = strdup(real);
    if (!copy) return -1;
    char portpath[96] = {0};
    char *tok = strtok(copy, "/");
    char *last_iface = NULL;
    while (tok) {
        if (strchr(tok, ':')) last_iface = tok;
        tok = strtok(NULL, "/");
    }
    if (last_iface) {
        /* last_iface 指向 copy 内部，必须在 free(copy) 前解析冒号位置 */
        char *colon = strchr(last_iface, ':');
        size_t n = (size_t)(colon - last_iface);
        if (n > 0 && n < sizeof portpath) {
            memcpy(portpath, last_iface, n);
            portpath[n] = 0;
        }
    }
    free(copy);
    if (!portpath[0]) return -1;
    snprintf(out, outsz, "/sys/bus/usb/devices/%s", portpath);
    return 0;
}

int v4l2_usb_bw_report(const char *devpath, char *detail, size_t detail_sz) {
    char sysdir[256];
    if (detail) detail[0] = 0;
    if (v4l2_cap_usb_sysdir(devpath, sysdir, sizeof sysdir) != 0) {
        if (detail) snprintf(detail, detail_sz,
            "(usb sysfs not found for %s; bandwidth evidence = A01/A02 frame count)", devpath);
        return -1;
    }
    char path[400];
    const char *fields[] = { "idVendor", "idProduct", "idSerial", "speed",
                             "bwalloc", "bwused", "urbnum", "maxchild" };
    char vals[8][64];
    for (int i = 0; i < 8; i++) {
        snprintf(path, sizeof path, "%s/%s", sysdir, fields[i]);
        vals[i][0] = 0;
        FILE *f = fopen(path, "r");
        if (f) { if (fscanf(f, "%63s", vals[i]) != 1) vals[i][0] = 0; fclose(f); }
    }
    if (!vals[0][0]) {
        if (detail) snprintf(detail, detail_sz, "(%s has no idVendor)", sysdir);
        return -1;
    }
    /* 本 4.4 内核未暴露 bwalloc/bwused（端点级文件为空/缺失）——如实标注，
     * USB 带宽是否满足由 A01/A02 的 40s 双路帧计数实证。 */
    if (detail) snprintf(detail, detail_sz,
        "  sysdir=%s vid=%s pid=%s serial=%s speed=%sMbps\n"
        "  bw_alloc=%s bw_used=%s  (kernel 4.4 exposes no bw stats; "
        "bandwidth proven by A01/A02 frame counts)",
        sysdir, vals[0], vals[1], vals[2], vals[3],
        vals[4][0] ? vals[4] : "n/a", vals[5][0] ? vals[5] : "n/a");
    return 0;
}
