/*
 * rga_box3port.c — 用 RGA2 正确的三端口拓扑把红框合成到 NV12 上。
 *
 * 依据 RGA_FAQ A2.12（图像合成）：RGA2 三通道 src/src1/dst，
 *   src 口只做 YUV->RGB，src1/dst 口只做 RGB->YUV，内部叠加在 RGB 域。
 *   RGB 前景叠 YUV 背景必须: src=NV12背景, src1=RGBA前景, dst=NV12输出，
 *   即 c_RkRgaBlit(&src_nv12, &dst_nv12, &fg_rgba)。
 *   之前的 2 端口 c_RkRgaBlit(&rgb,&nv12,NULL) 把 RGB 放 src 口 → 驱动不写。
 *
 * mmuFlag: 本板 RGA 驱动回退路径(无 IOMMU 时 DMA buf copy)对三端口不可靠
 *   (dmesg: "Fix it please enable iommu flag" -> "rga2_get_img_info fail")，
 *   已验证的 NV16->NV12 转换用 mmuFlag=1 正常工作，这里三个口全部置 1。
 *   注意：历史上"独立全屏 color-fill + mmuFlag=1"曾致内核死锁；本调用是
 *   三端口 blit、1024x768，且外层套 timeout + dmesg 校验。
 *
 * mode=1 不透明实心红矩形(无alpha)   mode=0 空心红框(内部全透明)
 * build: gcc -O2 -o rga_box3port rga_box3port.c -I/usr/include/rga -lrga
 * usage: ./rga_box3port <in.nv12> <out.ppm> [W H X Y BW BH T mode]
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

#define TO_RGB(yy,uu,vv) (yy)+(int)(1.402*((vv)-128)), (yy)-(int)(0.344136*((uu)-128)+0.714136*((vv)-128)), (yy)+(int)(1.772*((uu)-128))

int main(int argc, char **argv) {
    const char *in  = argc > 1 ? argv[1] : "/tmp/rga_nv12_output.yuv";
    const char *out = argc > 2 ? argv[2] : "/tmp/box3port.ppm";
    int W  = argc > 3 ? atoi(argv[3]) : 1024;
    int H  = argc > 4 ? atoi(argv[4]) : 768;
    int X  = argc > 5 ? atoi(argv[5]) : 200;
    int Y  = argc > 6 ? atoi(argv[6]) : 150;
    int BW = argc > 7 ? atoi(argv[7]) : 400;
    int BH = argc > 8 ? atoi(argv[8]) : 300;
    int T  = argc > 9 ? atoi(argv[9]) : 6;
    int mode = argc > 10 ? atoi(argv[10]) : 1;
    setvbuf(stdout, NULL, _IONBF, 0);

    if (c_RkRgaInit() != 0) { printf("rga init FAIL\n"); return 1; }

    /* src: NV12 背景 (YUV 口) */
    bo_t src = {0};
    if (c_RkRgaGetAllocBuffer(&src, W, H, 12) != 0) { printf("src alloc FAIL\n"); return 1; }
    c_RkRgaGetMmap(&src);
    int src_fd = -1; c_RkRgaGetBufferFd(&src, &src_fd);
    uint8_t *in_nv12 = NULL; size_t nv12_sz = 0;
    if (read_nv12(in, &in_nv12, &nv12_sz) < 0) return 1;
    if (nv12_sz < (size_t)W * H * 3 / 2) { printf("nv12 too small: %zu\n", nv12_sz); return 1; }
    memcpy(src.ptr, in_nv12, (size_t)W * H * 3 / 2);
    __clear_cache(src.ptr, (char *)src.ptr + src.size);

    /* fg(src1): RGBA 前景 (RGB 口) */
    bo_t fg = {0};
    if (c_RkRgaGetAllocBuffer(&fg, BW, BH, 32) != 0) { printf("fg alloc FAIL\n"); return 1; }
    c_RkRgaGetMmap(&fg);
    int fg_fd = -1; c_RkRgaGetBufferFd(&fg, &fg_fd);
    uint32_t *px = (uint32_t *)fg.ptr;
    for (int j = 0; j < BH; j++)
        for (int i = 0; i < BW; i++) {
            if (mode == 1) px[j * BW + i] = 0xFFFF0000;
            else {
                int edge = (j < T) || (j >= BH - T) || (i < T) || (i >= BW - T);
                px[j * BW + i] = edge ? 0xFFFF0000 : 0x00000000;
            }
        }
    __clear_cache(fg.ptr, (char *)fg.ptr + fg.size);
    printf("[fg] RGBA mode=%d (%dx%d) fd=%d\n", mode, BW, BH, fg_fd);

    /* dst: NV12 输出 (RGB->YUV 口) */
    bo_t dst = {0};
    if (c_RkRgaGetAllocBuffer(&dst, W, H, 12) != 0) { printf("dst alloc FAIL\n"); return 1; }
    c_RkRgaGetMmap(&dst);
    int dst_fd = -1; c_RkRgaGetBufferFd(&dst, &dst_fd);

    /*
     * 实测 librga 对 3 端口的 rect 语义 (dmesg 佐证):
     *   - 第 3 参(src1/fg) 的 xoffset/yoffset 被映射到 rga_req.pat 的 x_off/y_off → 前景画到该位置
     *   - 第 2 参(dst) 的 xoffset/yoffset 会被复制回 src 作为裁剪原点 → dst rect 必须给整帧
     * 所以: src/dst 均整帧(0,0,W,H), 前景位置放 fg.rect 的 x/y 偏移。
     */
    rga_info_t si = {0}, di = {0}, fi = {0};
    si.fd = src_fd; si.virAddr = src.ptr; si.mmuFlag = 1;
    si.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&si.rect, 0, 0, W, H, W, H, RK_FORMAT_YCbCr_420_SP);

    fi.fd = fg_fd; fi.virAddr = fg.ptr; fi.mmuFlag = 1;
    fi.format = RK_FORMAT_RGBA_8888;
    fi.blend = 0xff0105;
    rga_set_rect(&fi.rect, X, Y, BW, BH, BW, BH, RK_FORMAT_RGBA_8888);

    di.fd = dst_fd; di.virAddr = dst.ptr; di.mmuFlag = 1;
    di.format = RK_FORMAT_YCbCr_420_SP;
    rga_set_rect(&di.rect, 0, 0, W, H, W, H, RK_FORMAT_YCbCr_420_SP);

    int r = c_RkRgaBlit(&si, &di, &fi);
    printf("[blit3] ret=%d (fi.blend=0x%08x, mmuFlag=1)\n", r, fi.blend);
    __clear_cache(dst.ptr, (char *)dst.ptr + dst.size);

    uint8_t *y  = (uint8_t *)dst.ptr;
    uint8_t *uv = y + (size_t)W * H;
    int bx = X + BW / 2, by = Y + T / 2;
    int cx = X + BW / 2, cy = Y + BH / 2;
    int ox = X - 20,      oy2 = Y - 20;
    int sy = y[by*W+bx],  su = uv[(by>>1)*W+(bx&~1)],  sv = uv[(by>>1)*W+(bx&~1)+1];
    int cyv = y[cy*W+cx], cu = uv[(cy>>1)*W+(cx&~1)],  cv = uv[(cy>>1)*W+(cx&~1)+1];
    int oxy = y[oy2*W+ox], ou = uv[(oy2>>1)*W+(ox&~1)], ov = uv[(oy2>>1)*W+(ox&~1)+1];
    printf("\n=== readback mode=%d ===\n", mode);
    printf("box-edge (%d,%d): Y=%3d U=%3d V=%3d -> RGB(%3d,%3d,%3d)\n", bx, by, sy, su, sv, TO_RGB(sy,su,sv));
    printf("box-cent (%d,%d): Y=%3d U=%3d V=%3d -> RGB(%3d,%3d,%3d)\n", cx, cy, cyv, cu, cv, TO_RGB(cyv,cu,cv));
    printf("outside  (%d,%d): Y=%3d U=%3d V=%3d -> RGB(%3d,%3d,%3d)\n", ox, oy2, oxy, ou, ov, TO_RGB(oxy,ou,ov));

    int red_ok = (sy > 60 && sv > 200 && su < 130);
    printf("\n[verdict] box-edge reddish=%s\n", red_ok ? "PASS" : "FAIL");
    dump_ppm(out, y, uv, W, H);
    printf("[ok] saved %s\n", out);

    c_RkRgaUnmap(&fg);  c_RkRgaFree(&fg);
    c_RkRgaUnmap(&src); c_RkRgaFree(&src);
    c_RkRgaUnmap(&dst); c_RkRgaFree(&dst);
    c_RkRgaDeInit();
    free(in_nv12);
    return red_ok ? 0 : 2;
}
