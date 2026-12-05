/*
 * rga_csc_probe.c — 用整帧 RGA blit 标定 RGBA_8888 -> NV12 的通道顺序。
 * 全屏写同一 32bit 值, blit 后读中心 Y/U/V。
 * 判据:
 *   真红 RGB(255,0,0) -> Y=76  U=87(=128-41) V=255
 *   纯蓝 RGB(0,0,255) -> Y=15  U=240 V=110
 * usage: ./rga_csc_probe <val_hex> <out.yuv>
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "RgaApi.h"

int main(int argc, char **argv) {
    const char *out = argc > 2 ? argv[2] : "/tmp/csc.yuv";
    uint32_t val = argc > 1 ? (uint32_t)strtoul(argv[1], NULL, 16) : 0xFFFF0000;
    int W = 320, H = 240;
    setvbuf(stdout, NULL, _IONBF, 0);
    if (c_RkRgaInit() != 0) return 1;

    bo_t s = {0}, d = {0};
    if (c_RkRgaGetAllocBuffer(&s, W, H, 32)) return 1;
    if (c_RkRgaGetAllocBuffer(&d, W, H, 12)) return 1;
    c_RkRgaGetMmap(&s); c_RkRgaGetMmap(&d);
    int sfd = -1, dfd = -1;
    c_RkRgaGetBufferFd(&s, &sfd); c_RkRgaGetBufferFd(&d, &dfd);

    uint32_t *px = (uint32_t *)s.ptr;
    for (int i = 0; i < W * H; i++) px[i] = val;
    __clear_cache(s.ptr, (char *)s.ptr + s.size);

    rga_info_t si = {0}, di = {0};
    si.fd = sfd; si.virAddr = s.ptr; si.mmuFlag = 1;
    si.format = RK_FORMAT_RGBA_8888;
    rga_set_rect(&si.rect, 0, 0, W, H, W, H, RK_FORMAT_RGBA_8888);
    di.fd = dfd; di.virAddr = d.ptr; di.mmuFlag = 1;
    di.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&di.rect, 0, 0, W, H, W, H, RK_FORMAT_YCbCr_420_SP);

    int r = c_RkRgaBlit(&si, &di, NULL);
    __clear_cache(d.ptr, (char *)d.ptr + d.size);
    printf("val=0x%08x blit=%d\n", val, r);
    int y  = ((uint8_t *)d.ptr)[(H/2) * W + (W/2)];
    int u  = ((uint8_t *)d.ptr)[W*H + (H/2)/2*W + (W/2)/2];
    int v  = ((uint8_t *)d.ptr)[W*H + (H/2)/2*W + (W/2)/2 + 1];
    printf("center: Y=%3d U=%3d V=%3d\n", y, u, v);
    int rr = y + (int)(1.402*(v-128));
    int gg = y - (int)(0.344136*(u-128) + 0.714136*(v-128));
    int bb = y + (int)(1.772*(u-128));
    printf("-> RGB(%d,%d,%d)\n", rr, gg, bb);

    FILE *f = fopen(out, "wb");
    if (f) { fwrite(d.ptr, 1, W*H*3/2, f); fclose(f); }

    c_RkRgaUnmap(&s); c_RkRgaFree(&s);
    c_RkRgaUnmap(&d); c_RkRgaFree(&d);
    c_RkRgaDeInit();
    return 0;
}
