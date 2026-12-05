/*
 * rga_fill_evidence.c — RGA 硬件画框"可行性证据"（安全尺寸 320x240，绝不触发内核挂死）
 *
 * 结论性实验（Petrel P3 前置）：
 *   本板 RK3399Pro + RGA2 驱动 ver:3.02（无 SMMU/IOMMU，内核 swiotlb=1MB 池）。
 *   默认 RGA 路径（librga 2.0.0 不置 mmuFlag）-> 内核 "enable iommu flag" 报错，
 *   colorFill/blit 全部静默失败（返回 0 但像素不变）。
 *   置 rga_info_t.mmuFlag=1 后，小尺寸 color fill 可真实写像素（走 swiotlb bounce）。
 *
 * 本程序：320x240 NV12，灰底 + 4 段 fill 组成 6px 空心红框，mmuFlag=1，
 *         读回校验 + 导出 PPM，作为"RGA 硬件确实能画框（小尺寸、mmuFlag=1）"的可视化证据。
 *
 * 编译: gcc -O2 -o rga_fill_evidence rga_fill_evidence.c -I/usr/include/rga -lrga
 * 用法: ./rga_fill_evidence [out.ppm]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "RgaApi.h"

#define W 320
#define H 240
#define BX 80
#define BY 60
#define BW 160
#define BH 120
#define BT 6

static void dump_ppm(const char *path, const uint8_t *y, const uint8_t *uv, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return; }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) {
            int yv = y[j * w + i];
            int v  = uv[(j >> 1) * w + (i & ~1)] - 128;
            int u  = uv[(j >> 1) * w + (i & ~1) + 1] - 128;
            int r = yv + (int)(1.402 * v);
            int g = yv - (int)(0.344136 * u + 0.714136 * v);
            int b = yv + (int)(1.772 * u);
            if (r < 0) r = 0; if (r > 255) r = 255;
            if (g < 0) g = 0; if (g > 255) g = 255;
            if (b < 0) b = 0; if (b > 255) b = 255;
            fputc(r, f); fputc(g, f); fputc(b, f);
        }
    fclose(f);
}

int main(int argc, char **argv) {
    const char *out = argc > 1 ? argv[1] : "/tmp/_evidence.ppm";
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== RGA 硬件画框证据 (%dx%d, mmuFlag=1) ===\n", W, H);
    if (c_RkRgaInit() != 0) { printf("c_RkRgaInit FAIL\n"); return 1; }

    bo_t bo = {0};
    if (c_RkRgaGetAllocBuffer(&bo, W, H, 12) != 0) { printf("alloc FAIL\n"); return 1; }
    c_RkRgaGetMmap(&bo);
    int fd = -1; c_RkRgaGetBufferFd(&bo, &fd);
    uint8_t *y  = (uint8_t *)bo.ptr;
    uint8_t *uv = y + (size_t)W * H;

    for (int i = 0; i < W * H; i++) y[i] = 128;
    for (int i = 0; i < W * H / 2; i++) uv[i] = 128;
    __clear_cache(bo.ptr, (char *)bo.ptr + bo.size);

    rga_info_t base = {0};
    base.fd = fd;
    base.virAddr = bo.ptr;
    base.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&base.rect, 0, 0, W, H, W, H, RK_FORMAT_YCbCr_420_SP);
    base.bufferSize = (int)bo.size;
    base.blend = 0;
    base.mmuFlag = 1;            /* 关键：本板 RGA2 无 IOMMU，必须置 1 才走 swiotlb 真实写 */

    int x0 = BX, y0 = BY, x1 = BX + BW - 1, y1 = BY + BH - 1;
    rga_rect_t segs[4];
    rga_set_rect(&segs[0], x0,            y0,        BW, BT, W, H, RK_FORMAT_YCbCr_420_SP);
    rga_set_rect(&segs[1], x0,            y1 - BT + 1, BW, BT, W, H, RK_FORMAT_YCbCr_420_SP);
    rga_set_rect(&segs[2], x0,            y0 + BT, BT, BH - 2 * BT, W, H, RK_FORMAT_YCbCr_420_SP);
    rga_set_rect(&segs[3], x1 - BT + 1,   y0 + BT, BT, BH - 2 * BT, W, H, RK_FORMAT_YCbCr_420_SP);

    for (int s = 0; s < 4; s++) {
        rga_info_t f2 = base;
        f2.rect = segs[s];
        f2.color = 0xFFFF0000;
        int r = c_RkRgaColorFill(&f2);
        if (r != 0) { printf("  [FAIL] fill seg%d ret=%d\n", s, r); return 1; }
    }
    printf("  [ok] 4 段 colorFill(mmuFlag=1) 返回 0\n");
    __clear_cache(bo.ptr, (char *)bo.ptr + bo.size);

    /* 校验：框边应偏离灰底 128，框心/框外应保持 128 */
    int edge = y[(y0 + BT / 2) * W + (x0 + BW / 2)];
    int side = y[(y0 + BH / 2) * W + x0];
    int cen  = y[(y0 + BH / 2) * W + (x0 + BW / 2)];
    int out_ = y[5 * W + 5];
    uint8_t ev = uv[(y0 + BT / 2) * W + (x0 + BW / 2)];
    uint8_t eu = uv[(y0 + BT / 2) * W + (x0 + BW / 2) + 1];
    printf("  框边Y=%d 边UV(V=%d U=%d) 框心Y=%d 框外Y=%d\n", edge, ev, eu, cen, out_);
    int pass = (edge != 128) && (side != 128) && (cen == 128) && (out_ == 128);
    printf("  %s\n", pass ? "  [PASS] RGA 硬件真实写出空心红框（小尺寸）" : "  [FAIL] 像素未如预期变化");

    dump_ppm(out, y, uv, W, H);
    printf("  [ok] 导出 %s\n", out);

    c_RkRgaUnmap(&bo);
    c_RkRgaFree(&bo);
    c_RkRgaDeInit();
    return pass ? 0 : 2;
}
