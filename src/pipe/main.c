/*
 * petrel-pipe — 单路硬件视频管线守护进程（入口骨架，P1/P3 逐步填充）
 *
 * 目标全硬件链（已在 hwtest 实证，见 HARDWARE_COMPATIBILITY.md §14）：
 *   V4L2 MJPG 1024x768@30（by-id）
 *     -> MPP MJPEG 硬解码 (NV16, DRM fd)
 *     -> RGA NV16->NV12 (blit, fd)
 *     -> RGA 4 段 RGBA->NV12 画框（真绿 word 0xFF2C9615，框带 TTL）
 *     -> MPP H.264 硬编（E1 零拷贝 import RGA fd）
 *     -> ffmpeg -c:v copy 封装 MP4（事件录像时 spawn）
 *
 * 本文件当前为 P0 骨架：解析参数、打印就绪横幅、建 UDS 目录。
 * 真正的采集/解码/编码在 P1/P3 以独立 .c 模块加入（见 CMakeLists 的 GLOB）。
 *
 * 用法：
 *   petrel-pipe --cam <rgb|nir> --config <path>
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "common/proto.h"

#define APP "petrel-pipe"

static void usage(const char *p) {
    fprintf(stderr,
        "usage: %s --cam <rgb|nir> --config <path>\n"
        "  --cam     camera id (rgb|nir)  -> selects by-id path + socket\n"
        "  --config  config file (config.local.yaml)\n"
        "  --help    this text\n", p);
}

int main(int argc, char **argv) {
    const char *cam = NULL;
    const char *cfg = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--cam") == 0 && i + 1 < argc)      cam = argv[++i];
        else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) cfg = argv[++i];
        else if (strcmp(argv[i], "--help") == 0) { usage(argv[0]); return 0; }
        else { fprintf(stderr, "%s: unknown arg '%s'\n", APP, argv[i]); usage(argv[0]); return 2; }
    }

    if (!cam || (strcmp(cam, "rgb") != 0 && strcmp(cam, "nir") != 0)) {
        fprintf(stderr, "%s: --cam must be 'rgb' or 'nir'\n", APP);
        usage(argv[0]);
        return 2;
    }

    printf("%s: ready (P0 skeleton) cam=%s config=%s\n", APP, cam, cfg ? cfg : "(none)");
    printf("  pipeline: V4L2->MPPdec->RGA->RGAbox->MPPenc->mp4copy  (hardware)\n");
    char sockpath[160];
    snprintf(sockpath, sizeof(sockpath), "%s/pipe-%s.sock", PRT_SOCKET_DIR, cam);
    printf("  socket  : %s\n", sockpath);

    /* P0：确保 socket 运行目录存在（systemd RuntimeDirectory 也可代劳，双保险） */
    if (mkdir(PRT_SOCKET_DIR, 0755) != 0 && errno != EEXIST) {
        /* 非致命：systemd 通常已建；仅记录 */
        fprintf(stderr, "%s: note: mkdir %s failed (%s), continuing\n",
                APP, PRT_SOCKET_DIR, strerror(errno));
    }

    /* P1/P3 在此启动采集/解码/编码/UDS 服务主循环。
     * P0 阶段不做实际采集，直接返回，供部署冒烟验证启动即可。 */
    printf("%s: P0 skeleton — no capture started (P1/P3 pending).\n", APP);
    return 0;
}
