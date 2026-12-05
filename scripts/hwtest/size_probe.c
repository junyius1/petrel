/* size_probe.c — 抓 N 帧 MJPG，输出每帧 bytesused 统计（判断 USB 带宽压力）。
 * 用法: ./size_probe <dev> <w> <h> [n=20]
 * 编译: gcc -O2 -o size_probe size_probe.c */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <linux/videodev2.h>

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: %s <dev> <w> <h> [n]\n", argv[0]); return 2; }
    const char *dev = argv[1];
    int W = atoi(argv[2]), H = atoi(argv[3]);
    int n = argc > 4 ? atoi(argv[4]) : 20;

    int fd = open(dev, O_RDWR);
    if (fd < 0) { fprintf(stderr, "open: %s\n", strerror(errno)); return 1; }
    struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    f.fmt.pix.width = W; f.fmt.pix.height = H;
    f.fmt.pix.pixelformat = v4l2_fourcc('M','J','P','G'); f.fmt.pix.field = V4L2_FIELD_ANY;
    if (ioctl(fd, VIDIOC_S_FMT, &f)) { perror("S_FMT"); return 1; }
    struct v4l2_streamparm sp = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    sp.parm.capture.timeperframe.numerator = 1; sp.parm.capture.timeperframe.denominator = 30;
    ioctl(fd, VIDIOC_S_PARM, &sp);
    struct v4l2_requestbuffers rb = { .count = 8, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                      .memory = V4L2_MEMORY_MMAP };
    if (ioctl(fd, VIDIOC_REQBUFS, &rb)) { perror("REQBUFS"); return 1; }
    size_t maxlen = 0;
    void *ptrs[8] = {0};
    for (unsigned i = 0; i < rb.count; i++) {
        struct v4l2_buffer b = { .index = i, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
                                 .memory = V4L2_MEMORY_MMAP };
        if (ioctl(fd, VIDIOC_QUERYBUF, &b)) { perror("QUERYBUF"); return 1; }
        ptrs[i] = mmap(0, b.length, PROT_READ, MAP_SHARED, fd, b.m.offset);
        if (b.length > maxlen) maxlen = b.length;
        ioctl(fd, VIDIOC_QBUF, &b);
    }
    enum v4l2_buf_type bt = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    ioctl(fd, VIDIOC_STREAMON, &bt);
    unsigned long total = 0, mn = 0xFFFFFFFF, mx = 0;
    for (int i = 0; i < n; i++) {
        fd_set r; FD_ZERO(&r); FD_SET(fd, &r);
        struct timeval tv = { 5, 0 };
        if (select(fd+1, &r, 0, 0, &tv) <= 0) { fprintf(stderr, "frame %d timeout\n", i); break; }
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (ioctl(fd, VIDIOC_DQBUF, &b)) { perror("DQBUF"); break; }
        if (i == 0) mn = b.bytesused;
        if (b.bytesused < mn) mn = b.bytesused;
        if (b.bytesused > mx) mx = b.bytesused;
        total += b.bytesused;
        ioctl(fd, VIDIOC_QBUF, &b);
    }
    ioctl(fd, VIDIOC_STREAMOFF, &bt);
    close(fd);
    printf("%s %ux%u: %d frames, avg=%lu bytes (min=%lu max=%lu), %lu Mbps needed @30fps\n",
           dev, W, H, n, total ? total/n : 0, mn, mx,
           (unsigned long)((total/(n?n:1)) * 30 * 8 / 1000000));
    return 0;
}
