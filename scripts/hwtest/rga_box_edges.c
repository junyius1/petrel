/*
 * rga_box_edges.c — 用已验证的 2 端口 RGB->YUV blit 画"真红空心框"。
 *
 * 本板 librga 2.0.0(2016 API) 实测结论:
 *   - c_RkRgaBlit(src,dst,src1) 的 3 端口合成(src1/pat)被忽略(dmesg: src1=00,
 *     无 pat 行, blend mode is no blend) → RGBA 透明中心无法真正透出。
 *   - c_RkRgaColorFill 对 NV12 只写灰(G->Y, U=V=128)。
 *   - 2 端口 RGBA(纯色)->NV12 blit 走真 RGB->YUV CSC, 但忽略逐像素 alpha,
 *     整个矩形被写入。
 * 因此空心框 = 4 条实心彩色边条(top/bottom/left/right), 每条一个独立的小
 *   RGBA(纯色 A=255) 缓冲 blit 到 NV12 对应位置。CPU 只碰 4 个小缓冲,
 *   不做整帧拷贝, 不依赖 alpha, 全程 2 端口(已验证可用)。
 *
 * build: gcc -O2 -o rga_box_edges rga_box_edges.c -I/usr/include/rga -lrga
 * usage: ./rga_box_edges <in.nv12> <out.ppm> [W H X Y BW BH T]
 *   X,Y,BW,BH = 框外框; T = 边框厚度(像素)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "RgaApi.h"

static void dump_ppm(const char *path, const uint8_t *y, const uint8_t *uv, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return; }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            int yv = y[j * w + i];
            int u  = uv[(j >> 1) * w + (i & ~1)]     - 128;
            int v  = uv[(j >> 1) * w + (i & ~1) + 1] - 128;
            int r = yv + (int)(1.402 * v);
            int g = yv - (int)(0.344136 * u + 0.714136 * v);
            int b = yv + (int)(1.772 * u);
            if (r<0)r=0; if(r>255)r=255;
            if (g<0)g=0; if(g>255)g=255;
            if (b<0)b=0; if(b>255)b=255;
            fputc(r, f); fputc(g, f); fputc(b, f);
        }
    fclose(f);
}

static int read_nv12(const char *path, uint8_t **buf, size_t *sz) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return -1; }
    fseek(f, 0, SEEK_END); long n = ftell(f); rewind(f);
    *buf = malloc(n);
    if (fread(*buf, 1, n, f) != (size_t)n) { fclose(f); return -1; }
    fclose(f);
    *sz = n;
    return 0;
}

/* 画一条实心红矩形到 NV12 的 (ox,oy) 处, 尺寸 ew×eh (2 端口 RGBA->YUV) */
static int draw_strip(bo_t *nv12, int nv12_fd, int fw, int fh,
                      int ox, int oy, int ew, int eh, uint32_t color) {
    bo_t s = {0};
    if (c_RkRgaGetAllocBuffer(&s, ew, eh, 32) != 0) { printf("strip alloc FAIL\n"); return -1; }
    c_RkRgaGetMmap(&s);
    int sfd = -1; c_RkRgaGetBufferFd(&s, &sfd);
    uint32_t *px = (uint32_t *)s.ptr;
    for (int i = 0; i < ew * eh; i++) px[i] = color;
    __clear_cache(s.ptr, (char *)s.ptr + s.size);

    rga_info_t si = {0}, di = {0};
    si.fd = sfd; si.virAddr = s.ptr; si.mmuFlag = 1;
    si.format = RK_FORMAT_RGBA_8888;
    rga_set_rect(&si.rect, 0, 0, ew, eh, ew, eh, RK_FORMAT_RGBA_8888);
    di.fd = nv12_fd; di.virAddr = nv12->ptr; di.mmuFlag = 1;
    di.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&di.rect, ox, oy, ew, eh, fw, fh, RK_FORMAT_YCbCr_420_SP);

    int r = c_RkRgaBlit(&si, &di, NULL);
    c_RkRgaUnmap(&s); c_RkRgaFree(&s);
    return r;
}

#define TO_RGB(yy,uu,vv) (yy)+(int)(1.402*((vv)-128)), (yy)-(int)(0.344136*((uu)-128)+0.714136*((vv)-128)), (yy)+(int)(1.772*((uu)-128))

int main(int argc, char **argv) {
    const char *in  = argc > 1 ? argv[1] : "/tmp/rga_nv12_output.yuv";
    const char *out = argc > 2 ? argv[2] : "/tmp/box_edges.ppm";
    int W  = argc > 3 ? atoi(argv[3]) : 1024;
    int H  = argc > 4 ? atoi(argv[4]) : 768;
    int X  = argc > 5 ? atoi(argv[5]) : 200;
    int Y  = argc > 6 ? atoi(argv[6]) : 150;
    int BW = argc > 7 ? atoi(argv[7]) : 400;
    int BH = argc > 8 ? atoi(argv[8]) : 300;
    int T  = argc > 9 ? atoi(argv[9]) : 8;
    setvbuf(stdout, NULL, _IONBF, 0);

    if (c_RkRgaInit() != 0) { printf("rga init FAIL\n"); return 1; }

    bo_t nv12 = {0};
    if (c_RkRgaGetAllocBuffer(&nv12, W, H, 12) != 0) { printf("nv12 alloc FAIL\n"); return 1; }
    c_RkRgaGetMmap(&nv12);
    int nv12_fd = -1; c_RkRgaGetBufferFd(&nv12, &nv12_fd);
    uint8_t *in_nv12 = NULL; size_t sz = 0;
    if (read_nv12(in, &in_nv12, &sz) < 0) return 1;
    if (sz < (size_t)W * H * 3 / 2) { printf("nv12 too small\n"); return 1; }
    memcpy(nv12.ptr, in_nv12, (size_t)W * H * 3 / 2);
    __clear_cache(nv12.ptr, (char *)nv12.ptr + nv12.size);

    /*
     * 4 条实心红边: top/bottom 高 T 宽 BW; left/right 宽 T 高 BH。
     *
     * 颜色值 = 目标 NV12 的 (B=V, G=Y, R=U) 字节序 (本板 2 端口 RGBA->NV12
     *   是逐字节直通, 非 RGB->YUV CSC, 已用 5 点标定验证):
     *   真红 NV12 (Y=76,U=86,V=255) -> word = 0xFF<<24 | U<<16 | Y<<8 | V
     *                                   = 0xFF 56 4C FF = 0xFF564CFF
     *   (0xFFFF0000 会映射成 Y=0,U=255,V=0 的青色垃圾, 不可用)
     */
    const uint32_t RED = 0xFF564CFF;
    int r1 = draw_strip(&nv12, nv12_fd, W, H, X, Y,        BW, T,      RED); /* top */
    int r2 = draw_strip(&nv12, nv12_fd, W, H, X, Y+BH-T,   BW, T,      RED); /* bottom */
    int r3 = draw_strip(&nv12, nv12_fd, W, H, X, Y,        T,    BH,   RED); /* left */
    int r4 = draw_strip(&nv12, nv12_fd, W, H, X+BW-T, Y,   T,    BH,   RED); /* right */
    printf("[strip] top=%d bottom=%d left=%d right=%d (RED=0x%08x)\n", r1, r2, r3, r4, RED);
    __clear_cache(nv12.ptr, (char *)nv12.ptr + nv12.size);

    uint8_t *y  = (uint8_t *)nv12.ptr;
    uint8_t *uv = y + (size_t)W * H;
    int bx = X + BW / 2, by = Y + T / 2;          /* 上边中点 */
    int cx = X + BW / 2, cy = Y + BH / 2;         /* 框心(应≈原图) */
    int ox = X - 20,      oy2 = Y - 20;           /* 框外 */
    int sy = y[by*W+bx],  su = uv[(by>>1)*W+(bx&~1)],  sv = uv[(by>>1)*W+(bx&~1)+1];
    int cyv = y[cy*W+cx], cu = uv[(cy>>1)*W+(cx&~1)],  cv = uv[(cy>>1)*W+(cx&~1)+1];
    int oxy = y[oy2*W+ox], ou = uv[(oy2>>1)*W+(ox&~1)], ov = uv[(oy2>>1)*W+(ox&~1)+1];
    printf("\n=== readback ===\n");
    printf("top-edge (%d,%d): Y=%3d U=%3d V=%3d -> RGB(%3d,%3d,%3d)  [应真红 Y~76 U~87 V~255]\n", bx, by, sy, su, sv, TO_RGB(sy,su,sv));
    printf("box-cent (%d,%d): Y=%3d U=%3d V=%3d -> RGB(%3d,%3d,%3d)  [应≈原图, 未被填]\n", cx, cy, cyv, cu, cv, TO_RGB(cyv,cu,cv));
    printf("outside  (%d,%d): Y=%3d U=%3d V=%3d -> RGB(%3d,%3d,%3d)  [应≈原图]\n", ox, oy2, oxy, ou, ov, TO_RGB(oxy,ou,ov));

    /* 真红判据: V 高(>200), U 低(<130), Y 中 */
    int red_ok = (sv > 200 && su < 130 && sy > 40);
    int center_intact = (cv < 190); /* 中心不应被红污染(V 不会爆高) */
    printf("\n[verdict] top-edge真红=%s  center未被填=%s\n", red_ok?"PASS":"FAIL", center_intact?"PASS":"FAIL");

    dump_ppm(out, y, uv, W, H);
    printf("[ok] saved %s\n", out);

    /* 另存带框 NV12 原文件, 供 H.264 硬编验证 */
    const char *raw = argc > 11 ? argv[11] : "/tmp/rga_nv12_drawn.yuv";
    FILE *rf = fopen(raw, "wb");
    if (rf) { fwrite(y, 1, (size_t)W * H * 3 / 2, rf); fclose(rf);
              printf("[ok] saved raw nv12 %s (%zu bytes)\n", raw, (size_t)W * H * 3 / 2); }

    c_RkRgaUnmap(&nv12); c_RkRgaFree(&nv12);
    c_RkRgaDeInit();
    free(in_nv12);
    return (red_ok && center_intact) ? 0 : 2;
}
