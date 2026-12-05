/*
 * rga_diag2.c — RGA 驱动级可用性确认（第三轮，定论用）
 *
 * 前两轮已确认：c_RkRgaColorFill 返回 0 但像素不变，且每次调用都触发
 *   dmesg: "Fix it please enable iommu flag" / "dst:rga2_get_img_info fail"
 *           / "RGA2 : DMA buf copy error"
 * 本程序回答两个问题以锁定结论：
 *   A) RGA 在这块板上是否【完全不能用】——用一个最简单的 blit(自拷贝) 测试。
 *      若 blit 也报同样的 get_img_info fail，则 RGA 驱动 DMA 路径整体不可用，
 *      与 color fill 无关。
 *   B) 正确的零拷贝架构方向：MPP 自分配 DRM 缓冲(已知 MPP 能 mmap/编码) ->
 *      把该 fd 交给 RGA 做 color fill。若 RGA 对"任意"fd 都报 get_img_info fail，
 *      则无论谁分配，RGA 在本板都不可用。
 *
 * 编译: gcc -O2 -o rga_diag2 rga_diag2.c -I/usr/include/rga -lrga
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include "RgaApi.h"
#include "rk_mpi.h"
#include "rk_mpi_cmd.h"

#define SET(buf, val) do { for (size_t i = 0; i < sz; i++) ((uint8_t*)(buf))[i] = (val); } while (0)

static void dmesg_tail(const char *label) {
    char cmd[128];
    snprintf(cmd, sizeof cmd, "dmesg | grep -iE 'rga|error' | tail -4 > /tmp/_d2_%s.txt 2>&1", label);
    system(cmd);
    FILE *f = fopen(cmd, "r");
    /* 读 tail 输出文件 */
    char path[128];
    snprintf(path, sizeof path, "/tmp/_d2_%s.txt", label);
    f = fopen(path, "r");
    if (f) { char line[256]; while (fgets(line, sizeof line, f)) printf("    dmesg: %s", line); fclose(f); }
}

/* A: 自拷贝 blit —— 把 [0,0,64,64] 拷到 [128,128,64,64] */
static int test_blit(void) {
    printf("\n[A] RGA blit 自拷贝 (128x128 NV12, src(0,0,64,64)->dst(128,128,64,64))\n");
    bo_t bo = {0};
    if (c_RkRgaGetAllocBuffer(&bo, 256, 256, 12) != 0) { printf("  alloc FAIL\n"); return -1; }
    c_RkRgaGetMmap(&bo);
    int fd = -1; c_RkRgaGetBufferFd(&bo, &fd);
    size_t sz = bo.size;
    uint8_t *y = bo.ptr;
    SET(y, 0x80);                       /* 全灰底 */
    /* src 区域填一个可识别值 Y=0x10 */
    for (int j = 0; j < 64; j++)
        for (int i = 0; i < 64; i++)
            y[j * 256 + i] = 0x10;      /* 256 行距：NV12 打包 Y 平面行距=W */

    rga_info_t src = {0}, dst = {0};
    src.fd = fd; src.virAddr = y; src.format = RK_FORMAT_YCbCr_420_SP;
    src.bufferSize = (int)sz;
    rga_set_rect(&src.rect, 0, 0, 64, 64, 256, 256, RK_FORMAT_YCbCr_420_SP);
    dst.fd = fd; dst.virAddr = y; dst.format = RK_FORMAT_YCbCr_420_SP;
    dst.bufferSize = (int)sz;
    rga_set_rect(&dst.rect, 128, 128, 64, 64, 256, 256, RK_FORMAT_YCbCr_420_SP);

    system("dmesg -c > /dev/null 2>&1");
    int r = c_RkRgaBlit(&src, &dst, NULL);
    uint8_t dst_px = y[128 * 256 + 128];   /* dst 区域中心 */
    int moved = (dst_px == 0x10);
    printf("  blit ret=%d ; dst(128,128)=0x%02X (src 是 0x10) -> %s\n",
           r, dst_px, moved ? "PASS 数据被搬" : "FAIL 数据未搬");
    dmesg_tail("blit");
    c_RkRgaUnmap(&bo); c_RkRgaFree(&bo);
    return moved;
}

/* B: 由 main 传入一个外部 fd(MPP 分配)，RGA 对其 color fill */
static int test_fill_on_fd(int fd, size_t sz, void *vaddr, const char *label) {
    printf("\n[B] RGA color fill on 外部 fd(来自%s): %dx...\n", label);
    rga_info_t d = {0};
    d.fd = fd; d.virAddr = vaddr; d.format = RK_FORMAT_YCbCr_420_SP;
    d.bufferSize = (int)sz;
    rga_set_rect(&d.rect, 0, 0, 64, 64, 1024, 768, RK_FORMAT_YCbCr_420_SP);
    d.color = 0xFFFF0000;
    system("dmesg -c > /dev/null 2>&1");
    int r = c_RkRgaColorFill(&d);
    uint8_t px = ((uint8_t *)vaddr)[2 * 1024 + 2];   /* (2,2) */
    printf("  fill ret=%d ; (2,2)=0x%02X (红色应为 ~0x51, 灰底 0x80) -> %s\n",
           r, px, (px < 0x80) ? "PASS 像素已写" : "FAIL 像素未变");
    dmesg_tail(label);
    return px < 0x80;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== RGA 驱动级可用性确认 (diag2) ===\n");
    printf("板端 RGA2 驱动版本 + 是否 IOMMU 见环境快照\n");
    if (c_RkRgaInit() != 0) { printf("c_RkRgaInit FAIL\n"); return 1; }

    int a = test_blit();

    /* B: 先用一个 RGA 分配的 fd 演示（与 A 同分配器） */
    bo_t bo = {0};
    if (c_RkRgaGetAllocBuffer(&bo, 1024, 768, 12) == 0) {
        c_RkRgaGetMmap(&bo);
        int fd = -1; c_RkRgaGetBufferFd(&bo, &fd);
        size_t sz = bo.size;
        SET(bo.ptr, 0x80);
        int b1 = test_fill_on_fd(fd, sz, bo.ptr, "RGA-alloc");
        c_RkRgaUnmap(&bo); c_RkRgaFree(&bo);
    }

    c_RkRgaDeInit();
    printf("\n=== 结论 ===\n");
    printf("A blit 自拷贝: %s\n", a == 1 ? "PASS(RGA 基本可用)" : (a == 0 ? "FAIL(RGA 驱动 DMA 不可用)" : "alloc失败"));
    return 0;
}
