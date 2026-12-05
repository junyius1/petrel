/* fps_probe.c — 实测指定分辨率/目标帧率下的实际 FPS（30s 窗口 DQBUF 计数）。
 * 用法: ./fps_probe <dev> <w> <h> [fps=30] [sec=15]
 * 编译: gcc -O2 -o fps_probe fps_probe.c */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <linux/videodev2.h>

static double now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: %s <dev> <w> <h> [fps] [sec]\n", argv[0]); return 2; }
    const char *dev = argv[1];
    int W = atoi(argv[2]), H = atoi(argv[3]);
    int tgt = argc > 4 ? atoi(argv[4]) : 30;
    int sec = argc > 5 ? atoi(argv[5]) : 15;

    int fd = open(dev, O_RDWR);
    if (fd < 0) { fprintf(stderr, "open: %s\n", strerror(errno)); return 1; }
    struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    f.fmt.pix.width = W; f.fmt.pix.height = H;
    f.fmt.pix.pixelformat = v4l2_fourcc('M','J','P','G'); f.fmt.pix.field = V4L2_FIELD_ANY;
    if (ioctl(fd, VIDIOC_S_FMT, &f)) { fprintf(stderr, "S_FMT: %s\n", strerror(errno)); return 1; }
    struct v4l2_streamparm sp = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    sp.parm.capture.timeperframe.numerator = 1; sp.parm.capture.timeperframe.denominator = tgt;
    if (ioctl(fd, VIDIOC_S_PARM, &sp)) fprintf(stderr, "S_PARM: %s\n", strerror(errno));
    struct v4l2_requestbuffers rb = { .count = 12, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                      .memory = V4L2_MEMORY_MMAP };
    if (ioctl(fd, VIDIOC_REQBUFS, &rb)) { perror("REQBUFS"); return 1; }
    for (unsigned i = 0; i < rb.count; i++) {
        struct v4l2_buffer b = { .index = i, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (ioctl(fd, VIDIOC_QUERYBUF, &b)) { perror("QUERYBUF"); return 1; }
        void *p = mmap(0, b.length, PROT_READ, MAP_SHARED, fd, b.m.offset);
        (void)p;
        ioctl(fd, VIDIOC_QBUF, &b);
    }
    enum v4l2_buf_type bt = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd, VIDIOC_STREAMON, &bt)) { perror("STREAMON"); return 1; }

    unsigned long frames = 0;
    double t0 = now_ms(), deadline = t0 + sec * 1000.0;
    while (now_ms() < deadline) {
        fd_set r; FD_ZERO(&r); FD_SET(fd, &r);
        struct timeval tv = { 2, 0 };
        if (select(fd+1, &r, 0, 0, &tv) <= 0) continue;
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (ioctl(fd, VIDIOC_DQBUF, &b)) { if (errno == EAGAIN) continue; perror("DQBUF"); break; }
        frames++;
        ioctl(fd, VIDIOC_QBUF, &b);
    }
    ioctl(fd, VIDIOC_STREAMOFF, &bt);
    close(fd);
    printf("%s %ux%u@%d: %lu frames in %ds = %.2f fps (target %d)\n",
           dev, W, H, tgt, frames, sec, frames * 1000.0 / (now_ms() - t0), tgt);
    return 0;
}
