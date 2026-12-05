/*
 * rga_box_color_test.c
 *
 * 在 NV12 DMA-BUF 上用 RGA c_RkRgaColorFill 画空心红框，并读回实际 YUV，
 * 把每个位置按 BT.601 limited-range 换算成 RGB 打印，用来判定：
 *   1) color fill 在 NV12 上到底产出什么颜色（RGB 0xFFFF0000 会不会变成黑/灰）；
 *   2) 框内/框外像素是否被意外改动（非破坏性）；
 *   3) 导出 PPM 供肉眼确认。
 *
 * 关键点（用户提示）：NV12 是 YUV，RGB 红色不能直接当填充色。
 * 本程序先实测 "RGB 0xFFFF0000 经 RGA fill 落到 NV12 是什么颜色"，
 * 据此再决定正确的红色 YUV。
 *
 * build: gcc -O2 -o rga_box_color_test rga_box_color_test.c -I/usr/include/rga -lrga
 * usage: ./rga_box_color_test <in.nv12> <out.ppm>  [w h]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "RgaApi.h"

/* BT.601 limited-range YUV->RGB */
static void yuv2rgb(int y, int u, int v, int *r, int *g, int *b) {
    int c = y - 16, d = u - 128, e = v - 128;
    int ri = 298 * c + 409 * e + 128;
    int gi = 298 * c - 100 * d - 208 * e + 128;
    int bi = 298 * c + 516 * d + 128;
    *r = ri >> 8; if (*r < 0) *r = 0; if (*r > 255) *r = 255;
    *g = gi >> 8; if (*g < 0) *g = 0; if (*g > 255) *g = 255;
    *b = bi >> 8; if (*b < 0) *b = 0; if (*b > 255) *b = 255;
}

static void dump_ppm(const char *path, const uint8_t *y, const uint8_t *uv, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return; }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            int yv = y[j * w + i];
            int v  = uv[(j >> 1) * w + (i & ~1)];
            int u  = uv[(j >> 1) * w + (i & ~1) + 1];
            int r, g, b; yuv2rgb(yv, u, v, &r, &g, &b);
            fputc(r, f); fputc(g, f); fputc(b, f);
        }
    fclose(f);
}

int main(int argc, char **argv) {
    const char *in  = argc > 1 ? argv[1] : "/tmp/rga_nv12_output.yuv";
    const char *ppm = argc > 2 ? argv[2] : "/tmp/box_out.ppm";
    int w = argc > 3 ? atoi(argv[3]) : 1024;
    int h = argc > 4 ? atoi(argv[4]) : 768;
    setvbuf(stdout, NULL, _IONBF, 0);
    size_t total = (size_t)w * h * 3 / 2;

    FILE *fi = fopen(in, "rb");
    if (!fi) { perror(in); return 1; }
    uint8_t *src = malloc(total);
    if (fread(src, 1, total, fi) != total) { fprintf(stderr, "read short\n"); return 1; }
    fclose(fi);

    if (c_RkRgaInit() != 0) { printf("rga init FAIL\n"); return 1; }
    bo_t bo = {0};
    if (c_RkRgaGetAllocBuffer(&bo, w, h, 12) != 0) { printf("alloc FAIL\n"); return 1; }
    c_RkRgaGetMmap(&bo);
    int fd = -1; c_RkRgaGetBufferFd(&bo, &fd);
    uint8_t *y  = bo.ptr;
    uint8_t *uv = y + (size_t)w * h;
    printf("bo fd=%d dma_fd=%d size=%zu (expect %zu) ptr=%p\n", bo.fd, fd, bo.size, total, bo.ptr);

    memcpy(y, src, total);
    __clear_cache(bo.ptr, (char *)bo.ptr + bo.size);

    /* 框参数：6px 厚空心框 */
    int BX = 200, BY = 150, BW = 400, BH = 300, T = 6;
    int x0 = BX, y0 = BY, x1 = BX + BW - 1, y1 = BY + BH - 1;
    rga_info_t base = {0};
    base.fd = fd;
    base.virAddr = bo.ptr;
    base.mmuFlag = 1;
    base.format = RK_FORMAT_YCbCr_420_SP;
    base.blend = 0;
    base.color = 0xFFFF0000;   /* 先测 RGB 红经 fill 落到 NV12 是什么 */
    rga_rect_t segs[4];
    rga_set_rect(&segs[0], x0,            y0,        BW, T, w, h, RK_FORMAT_YCbCr_420_SP);
    rga_set_rect(&segs[1], x0,            y1 - T + 1, BW, T, w, h, RK_FORMAT_YCbCr_420_SP);
    rga_set_rect(&segs[2], x0,            y0 + T, T, BH - 2*T, w, h, RK_FORMAT_YCbCr_420_SP);
    rga_set_rect(&segs[3], x1 - T + 1,    y0 + T, T, BH - 2*T, w, h, RK_FORMAT_YCbCr_420_SP);
    for (int s = 0; s < 4; s++) {
        rga_info_t f = base; f.rect = segs[s];
        if (c_RkRgaColorFill(&f) != 0) { printf("fill seg%d FAIL ret=%d\n", s, f.rect.format); return 1; }
    }
    printf("4-seg box fill ok (color=0xFFFF0000, T=%d)\n", T);
    __clear_cache(bo.ptr, (char *)bo.ptr + bo.size);

    /* 读回并换算 RGB */
    int ey = y0 + T/2, ex = x0 + BW/2;        /* 上边中点 */
    int my = y0 + BH/2, mx = x0 + BW/2;       /* 框心 */
    int oy = 10, ox = 10;                      /* 框外 */
    int r, g, b;
    printf("\n=== 读回 (Y,U,V -> RGB) ===\n");
    printf("上边中点 (%d,%d): Y=%3d U=%3d V=%3d -> RGB(%3d,%3d,%3d)\n",
           ex, ey, y[ey*w+ex], uv[(ey>>1)*w+(ex&~1)+1], uv[(ey>>1)*w+(ex&~1)],
           (yuv2rgb(y[ey*w+ex], uv[(ey>>1)*w+(ex&~1)], uv[(ey>>1)*w+(ex&~1)+1], &r,&g,&b), r,g,b));
    printf("左边中点 (%d,%d): Y=%3d U=%3d V=%3d -> RGB(%3d,%3d,%3d)\n",
           x0, my, y[my*w+x0], uv[(my>>1)*w+(x0&~1)+1], uv[(my>>1)*w+(x0&~1)],
           (yuv2rgb(y[my*w+x0], uv[(my>>1)*w+(x0&~1)], uv[(my>>1)*w+(x0&~1)+1], &r,&g,&b), r,g,b));
    printf("框心     (%d,%d): Y=%3d U=%3d V=%3d -> RGB(%3d,%3d,%3d)  [应保持原图色]\n",
           mx, my, y[my*w+mx], uv[(my>>1)*w+(mx&~1)+1], uv[(my>>1)*w+(mx&~1)],
           (yuv2rgb(y[my*w+mx], uv[(my>>1)*w+(mx&~1)], uv[(my>>1)*w+(mx&~1)+1], &r,&g,&b), r,g,b));
    printf("框外     (%d,%d): Y=%3d U=%3d V=%3d -> RGB(%3d,%3d,%3d)  [应保持原图色]\n",
           ox, oy, y[oy*w+ox], uv[(oy>>1)*w+(ox&~1)+1], uv[(oy>>1)*w+(ox&~1)],
           (yuv2rgb(y[oy*w+ox], uv[(oy>>1)*w+(ox&~1)], uv[(oy>>1)*w+(ox&~1)+1], &r,&g,&b), r,g,b));

    dump_ppm(ppm, y, uv, w, h);
    printf("\n导出 %s\n", ppm);

    c_RkRgaUnmap(&bo); c_RkRgaFree(&bo); c_RkRgaDeInit();
    free(src);
    return 0;
}
