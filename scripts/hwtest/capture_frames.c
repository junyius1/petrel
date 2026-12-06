/* capture_frames.c — 抓 N 帧 MJPG 原样落盘（校准/评测用）。
 * 用法: ./capture_frames <dev> <w> <h> <fps> <count> <outdir>
 * 输出: <outdir>/f_0000.mjpg ... 编译: gcc -O2 -o capture_frames capture_frames.c */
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
#include <sys/stat.h>
#include <poll.h>
#include <linux/videodev2.h>

#define NBUF 4

static int xioctl(int fd, int req, void *arg) {
    int r; do { r = ioctl(fd, req, arg); } while (r == -1 && errno == EINTR);
    return r;
}

int main(int argc, char **argv) {
    if (argc < 7) { fprintf(stderr, "usage: %s <dev> <w> <h> <fps> <count> <outdir>\n", argv[0]); return 2; }
    const char *dev = argv[1];
    int W = atoi(argv[2]), H = atoi(argv[3]), fps = atoi(argv[4]), count = atoi(argv[5]);
    const char *outdir = argv[6];
    mkdir(outdir, 0755);

    int fd = open(dev, O_RDWR);
    if (fd < 0) { fprintf(stderr, "open: %s\n", strerror(errno)); return 1; }

    struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    f.fmt.pix.width = W; f.fmt.pix.height = H;
    f.fmt.pix.pixelformat = v4l2_fourcc('M','J','P','G');
    f.fmt.pix.field = V4L2_FIELD_ANY;
    if (xioctl(fd, VIDIOC_S_FMT, &f) < 0) { fprintf(stderr, "S_FMT: %s\n", strerror(errno)); return 1; }

    struct v4l2_streamparm sp = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    sp.parm.capture.timeperframe.numerator = 1;
    sp.parm.capture.timeperframe.denominator = fps;
    xioctl(fd, VIDIOC_S_PARM, &sp);

    struct v4l2_requestbuffers rb = { .count = NBUF, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    if (xioctl(fd, VIDIOC_REQBUFS, &rb) < 0) { fprintf(stderr, "REQBUFS: %s\n", strerror(errno)); return 1; }

    void *ptrs[NBUF] = {0}; size_t lens[NBUF] = {0};
    for (int i = 0; i < NBUF; i++) {
        struct v4l2_buffer b = { .index = i, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (xioctl(fd, VIDIOC_QUERYBUF, &b) < 0) { fprintf(stderr, "QUERYBUF %d: %s\n", i, strerror(errno)); return 1; }
        ptrs[i] = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
        lens[i] = b.length;
        if (ptrs[i] == MAP_FAILED) { fprintf(stderr, "mmap %d: %s\n", i, strerror(errno)); return 1; }
        xioctl(fd, VIDIOC_QBUF, &b);
    }
    enum v4l2_buf_type bt = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(fd, VIDIOC_STREAMON, &bt) < 0) { fprintf(stderr, "STREAMON: %s\n", strerror(errno)); return 1; }

    int saved = 0, idx = 0, max = count * 4;   /* 隔帧存，最多处理 4x 帧 */
    while (saved < count && max-- > 0) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        if (poll(&pfd, 1, 2000) <= 0) continue;
        struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
        if (xioctl(fd, VIDIOC_DQBUF, &b) < 0) { if (errno == EAGAIN) continue; fprintf(stderr, "DQBUF: %s\n", strerror(errno)); break; }
        if (idx++ % 2 == 0) {   /* 隔帧存，保证场景多样性 */
            char path[512];
            snprintf(path, sizeof path, "%s/f_%04d.mjpg", outdir, saved);
            FILE *fp = fopen(path, "wb");
            if (fp) { fwrite(ptrs[b.index], 1, b.bytesused, fp); fclose(fp); }
            saved++;
        }
        xioctl(fd, VIDIOC_QBUF, &b);
    }

    xioctl(fd, VIDIOC_STREAMOFF, &bt);
    close(fd);
    printf("saved %d frames from %s %dx%d\n", saved, dev, W, H);
    return saved > 0 ? 0 : 1;
}
