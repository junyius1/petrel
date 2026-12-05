/* parm_probe.c — 对指定 v4l2 设备 S_FMT+S_PARM(30fps) 后回读 G_PARM，
 * 打印驱动实际协商帧率。用法: ./parm_probe <devpath> <w> <h>
 * 编译: gcc -O2 -o parm_probe parm_probe.c */
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <linux/videodev2.h>

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: %s <dev> <w> <h>\n", argv[0]); return 2; }
    const char *dev = argv[1];
    int W = atoi(argv[2]), H = atoi(argv[3]);
    int fd = open(dev, O_RDWR);
    if (fd < 0) { fprintf(stderr, "open %s: %s\n", dev, strerror(errno)); return 1; }

    struct v4l2_format f = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    f.fmt.pix.width = W; f.fmt.pix.height = H;
    f.fmt.pix.pixelformat = v4l2_fourcc('M','J','P','G');
    f.fmt.pix.field = V4L2_FIELD_ANY;
    if (ioctl(fd, VIDIOC_S_FMT, &f) != 0)
        fprintf(stderr, "S_FMT: %s\n", strerror(errno));

    struct v4l2_format f2 = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    ioctl(fd, VIDIOC_G_FMT, &f2);

    struct v4l2_streamparm sp = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    sp.parm.capture.timeperframe.numerator = 1;
    sp.parm.capture.timeperframe.denominator = 30;
    if (ioctl(fd, VIDIOC_S_PARM, &sp) != 0)
        fprintf(stderr, "S_PARM: %s\n", strerror(errno));

    struct v4l2_streamparm sp2 = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
    ioctl(fd, VIDIOC_G_PARM, &sp2);
    close(fd);

    unsigned n = sp2.parm.capture.timeperframe.numerator;
    unsigned d = sp2.parm.capture.timeperframe.denominator;
    printf("negotiated: %ux%u fourcc=%c%c%c%c | G_PARM tpf=%u/%u = %.2f fps\n",
           f2.fmt.pix.width, f2.fmt.pix.height,
           f2.fmt.pix.pixelformat & 0xff, (f2.fmt.pix.pixelformat>>8)&0xff,
           (f2.fmt.pix.pixelformat>>16)&0xff, (f2.fmt.pix.pixelformat>>24)&0xff,
           n, d, d ? (double)d / (double)n : 0.0);
    return 0;
}
