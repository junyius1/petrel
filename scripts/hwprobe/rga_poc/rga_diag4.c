/*
 * rga_diag4.c — mmuFlag=1 路径的边界与代价测量（定论用）
 *
 * diag3 已证明：mmuFlag=1 时 RGA color fill 能写进 256x256 NV12。
 * 本程序回答：
 *   S1: 1024x768 NV12 (1.18MB, 超过 swiotlb=1MB 池) 能否 fill？
 *   S2: 800x600  NV12 (0.72MB, 池内) 能否 fill？
 *   S3: 池内 fill 的 CPU 时间开销（/usr/bin/time -v 由 shell 侧抓）
 * 结论用途：判断"硬件画框"在本板是否成立、代价多大。
 *
 * !!! 危险警告 !!!
 *   S1（1024x768, mmuFlag=1）在设备实测中**挂死内核并触发 watchdog 重启**：
 *   缓冲超过 swiotlb=1MB 池后反复 fill 耗尽/挂住 bounce 路径。
 *   不要在本板重复运行 1024x768 fill；如需边界数据，仅用 <=640x480（<=0.9MB）。
 *
 * 用法: ./rga_diag4 <w> <h> [nfill]
 * 编译: gcc -O2 -o rga_diag4 rga_diag4.c -I/usr/include/rga -lrga
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include "RgaApi.h"

int main(int argc, char **argv) {
    int w = argc > 1 ? atoi(argv[1]) : 1024;
    int h = argc > 2 ? atoi(argv[2]) : 768;
    int nfill = argc > 3 ? atoi(argv[3]) : 1;
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== diag4: mmuFlag=1 fill %dx%d x%d, 每像素字节=12bpp 总=%zuB ===\n",
           w, h, nfill, (size_t)w * h * 3 / 2);
    if (c_RkRgaInit() != 0) { printf("init FAIL\n"); return 1; }
    bo_t bo = {0};
    if (c_RkRgaGetAllocBuffer(&bo, w, h, 12) != 0) { printf("alloc FAIL\n"); return 1; }
    c_RkRgaGetMmap(&bo);
    int fd = -1; c_RkRgaGetBufferFd(&bo, &fd);
    uint8_t *y = bo.ptr;
    memset(y, 0x80, bo.size);

    rga_info_t d = {0};
    d.fd = fd; d.virAddr = y;
    d.mmuFlag = 1;
    d.format = RK_FORMAT_YCbCr_420_SP;
    d.bufferSize = (int)bo.size;
    rga_set_rect(&d.rect, 0, 0, w, h, w, h, RK_FORMAT_YCbCr_420_SP);
    d.color = 0xFFFF0000;

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int r = 0;
    for (int i = 0; i < nfill; i++) r = c_RkRgaColorFill(&d);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_nsec - t0.tv_nsec) / 1e6;

    int nred = 0;
    for (int j = 0; j < h; j += 7)
        for (int i = 0; i < w; i += 7)
            if (y[j * w + i] < 0x80) nred++;
    int gray = y[(h / 2) * w + w / 2];
    printf("fill ret=%d (%d 次, 共 %.1f ms, 平均 %.1f ms/次)\n", r, nfill, ms, ms / nfill);
    printf("红像素(抽样)=%d  中心像素=0x%02X  -> %s\n",
           nred, gray, nred > 0 ? "PASS" : "FAIL 像素未变");
    c_RkRgaUnmap(&bo); c_RkRgaFree(&bo); c_RkRgaDeInit();
    return nred > 0 ? 0 : 2;
}
