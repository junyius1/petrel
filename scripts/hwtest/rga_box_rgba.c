/*
 * rga_box_rgba.c — 在本板 RGA2 驱动上画"真红"空心框的验证。
 *
 * 关键发现（rga_calib.c 标定）：c_RkRgaColorFill 对 NV12 目标只把输入色的
 *   G 通道写进 Y、U=V=128 固定（不做 RGB->YUV 转换）→ 直接 fill 只能出灰框。
 * 正确做法（Rockchip 标准）：
 *   1) 分配一个 (框大小) 的 RGBA_8888 缓冲
 *   2) CPU 把该小缓冲写成"空心红框"：边框像素 0xFFFF0000，内部 0x00000000(透明)
 *   3) c_RkRgaBlit 将该 RGBA 缓冲叠加(blend)到 NV12 的框矩形上 —— blit 路径做真 RGB->YUV CSC
 * 结果：NV12 上得到真红空心框；CPU 只碰 BW*BH 的小缓冲，不做整帧拷贝。
 *
 * build: gcc -O2 -o rga_box_rgba rga_box_rgba.c -I/usr/include/rga -lrga
 * usage: ./rga_box_rgba <in.nv12> <out.ppm> [W H X Y BW BH T]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "RgaApi.h"

#define DEFAULT_W 1024
#define DEFAULT_H 768
#define DEFAULT_X 200
#define DEFAULT_Y 150
#define DEFAULT_BW 400
#define DEFAULT_BH 300
#define DEFAULT_T 6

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
            if (r<0)r=0; if(r>255)r=255; if(g<0)g=0; if(g>255)g=255; if(b<0)b=0; if(b>255)b=255;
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

int main(int argc, char **argv) {
    const char *in  = argc > 1 ? argv[1] : "/tmp/rga_nv12_output.yuv";
    const char *out = argc > 2 ? argv[2] : "/tmp/box_rgba.ppm";
    int W  = argc > 3 ? atoi(argv[3]) : DEFAULT_W;
    int H  = argc > 4 ? atoi(argv[4]) : DEFAULT_H;
    int X  = argc > 5 ? atoi(argv[5]) : DEFAULT_X;
    int Y  = argc > 6 ? atoi(argv[6]) : DEFAULT_Y;
    int BW = argc > 7 ? atoi(argv[7]) : DEFAULT_BW;
    int BH = argc > 8 ? atoi(argv[8]) : DEFAULT_BH;
    int T  = argc > 9 ? atoi(argv[9]) : DEFAULT_T;
    setvbuf(stdout, NULL, _IONBF, 0);

    if (c_RkRgaInit() != 0) { printf("rga init FAIL\n"); return 1; }

    /* NV12 目标 */
    bo_t dst = {0};
    if (c_RkRgaGetAllocBuffer(&dst, W, H, 12) != 0) { printf("nv12 alloc FAIL\n"); return 1; }
    c_RkRgaGetMmap(&dst);
    int dst_fd = -1; c_RkRgaGetBufferFd(&dst, &dst_fd);
    uint8_t *src_nv12 = NULL; size_t nv12_sz = 0;
    if (read_nv12(in, &src_nv12, &nv12_sz) < 0) return 1;
    if (nv12_sz < (size_t)W * H * 3 / 2) { printf("nv12 too small: %zu\n", nv12_sz); return 1; }
    memcpy(dst.ptr, src_nv12, (size_t)W * H * 3 / 2);
    __clear_cache(dst.ptr, (char *)dst.ptr + dst.size);

    /* RGBA 框缓冲（仅 BW*BH 大小，非整帧） */
    bo_t box = {0};
    if (c_RkRgaGetAllocBuffer(&box, BW, BH, 32) != 0) { printf("box alloc FAIL\n"); return 1; }
    c_RkRgaGetMmap(&box);
    int box_fd = -1; c_RkRgaGetBufferFd(&box, &box_fd);
    uint32_t *px = (uint32_t *)box.ptr;
    /* 透明底 */
    for (int i = 0; i < BW * BH; i++) px[i] = 0x00000000;
    /* 空心红框 4 段（RGBA: 0xAARRGGBB，红 = 0xFFFF0000） */
    for (int j = 0; j < BH; j++)
        for (int i = 0; i < BW; i++) {
            int edge = (j < T) || (j >= BH - T) || (i < T) || (i >= BW - T);
            if (edge) px[j * BW + i] = 0xFFFF0000;
        }
    __clear_cache(box.ptr, (char *)box.ptr + box.size);
    printf("[box] RGBA 空心红框 buffer 写好: %dx%d fd=%d\n", BW, BH, box_fd);

    /* blit RGBA box -> NV12 矩形 (blend 使透明区不覆盖) */
    rga_info_t s = {0}, d = {0};
    s.fd = box_fd; s.virAddr = box.ptr;
    s.format = RK_FORMAT_RGBA_8888;
    s.blend = 0xff0105; /* 官方 rgaBlit demo 的逐像素 alpha 合成值:
                            0xff=plane alpha(不衰减), 0x0105=per-pixel alpha 模式
                            (老库: perpixelAlpha -> NormalRgaSetAlphaEnInfo(1,1,0,1,3,0)) */
    rga_set_rect(&s.rect, 0, 0, BW, BH, BW, BH, RK_FORMAT_RGBA_8888);
    d.fd = dst_fd; d.virAddr = dst.ptr;
    d.format = RK_FORMAT_YCbCr_420_SP;
    d.blend = 0;
    rga_set_rect(&d.rect, X, Y, BW, BH, W, H, RK_FORMAT_YCbCr_420_SP);
    int r = c_RkRgaBlit(&s, &d, NULL);
    printf("[blit] RGBA->NV12 ret=%d (blend=1)\n", r);
    __clear_cache(dst.ptr, (char *)dst.ptr + dst.size);

    /* 读回：框边应偏红 (R>>G,B)，框心/框外保持原图 */
    uint8_t *y  = (uint8_t *)dst.ptr;
    uint8_t *uv = y + (size_t)W * H;
    int bx = X + BW / 2, by = Y + T / 2;              /* 上边中点 */
    int cx = X + BW / 2, cy = Y + BH / 2;             /* 框心 */
    int px_x = X - 20, px_y = Y - 20;                 /* 框外 */
    int sy = y[by * W + bx], su = uv[(by>>1)*W + (bx&~1)], sv = uv[(by>>1)*W + (bx&~1)+1];
    int cy2 = y[cy * W + cx], cu = uv[(cy>>1)*W + (cx&~1)], cv = uv[(cy>>1)*W + (cx&~1)+1];
    int oy = y[px_y * W + px_x], ou = uv[(px_y>>1)*W + (px_x&~1)], ov = uv[(px_y>>1)*W + (px_x&~1)+1];
    #define TO_RGB(yy,uu,vv) (yy)+ (int)(1.402*((vv)-128)), (yy)-(int)(0.344136*((uu)-128)+0.714136*((vv)-128)), (yy)+(int)(1.772*((uu)-128))
    printf("\n=== 读回 (Y,U,V -> RGB) ===\n");
    printf("框上边 (%d,%d): Y=%3d U=%3d V=%3d -> RGB(%3d,%3d,%3d)  [应偏红]\n", bx, by, sy, su, sv, TO_RGB(sy,su,sv));
    printf("框心     (%d,%d): Y=%3d U=%3d V=%3d -> RGB(%3d,%3d,%3d)  [应≈原图]\n", cx, cy, cy2, cu, cv, TO_RGB(cy2,cu,cv));
    printf("框外     (%d,%d): Y=%3d U=%3d V=%3d -> RGB(%3d,%3d,%3d)  [应≈原图]\n", px_x, px_y, oy, ou, ov, TO_RGB(oy,ou,ov));

    int red_ok = (sy > 60 && sv > 200 && su < 120); /* 红: 高 V 低 U 较高 Y */
    int intact = (cy2 > 40); /* 框心不是黑 */
    printf("\n[判定] 框边偏红=%s 框心非破坏=%s\n", red_ok ? "PASS" : "FAIL", intact ? "PASS" : "FAIL");

    dump_ppm(out, y, uv, W, H);
    printf("[ok] 导出 %s\n", out);
    c_RkRgaUnmap(&box); c_RkRgaFree(&box);
    c_RkRgaUnmap(&dst); c_RkRgaFree(&dst);
    c_RkRgaDeInit();
    free(src_nv12);
    return (red_ok && intact) ? 0 : 2;
}
