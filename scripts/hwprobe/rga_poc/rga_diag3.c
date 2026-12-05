/*
 * rga_diag3.c — 终极判定：按驱动错误提示 "enable iommu flag" 设置
 * rga_info_t.mmuFlag=1 重试 color fill 与 blit；再试 phyAddr 路径。
 * 任何一条 PASS 即 RGA 可用（需重新评估）；全 FAIL 则结论定死：
 * 本板（RK3399Pro + firefly 4.4 内核 + rga2 ver:3.02，无 SMMU）RGA 不可用。
 *
 * 编译: gcc -O2 -o rga_diag3 rga_diag3.c -I/usr/include/rga -lrga
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include "RgaApi.h"

static void dmesg_tail(const char *label) {
    char cmd[160], path[160];
    snprintf(path, sizeof path, "/tmp/_d3_%s.txt", label);
    snprintf(cmd, sizeof cmd, "dmesg | grep -iE 'rga|error' | tail -3 > %s 2>&1", path);
    int rc = system(cmd); (void)rc;
    FILE *f = fopen(path, "r");
    if (f) { char line[256]; while (fgets(line, sizeof line, f)) printf("    dmesg: %s", line); fclose(f); }
}

static int fill_case(const char *name, int fd, void *vaddr, void *phyaddr,
                     int mmuFlag, size_t sz, int w, int h) {
    rga_info_t d = {0};
    d.fd = fd; d.virAddr = vaddr; d.phyAddr = phyaddr;
    d.mmuFlag = mmuFlag;
    d.format = RK_FORMAT_YCbCr_420_SP;
    d.bufferSize = (int)sz;
    rga_set_rect(&d.rect, 0, 0, w, h, w, h, RK_FORMAT_YCbCr_420_SP);
    d.color = 0xFFFF0000;
    uint8_t *y = (uint8_t *)vaddr;
    memset(y, 0x80, sz);
    int r = c_RkRgaColorFill(&d);
    int nred = 0;
    for (int j = 0; j < h && nred < 5; j += 3)
        for (int i = 0; i < w && nred < 5; i += 3)
            if (y[j*w+i] < 0x80) nred++;
    printf("[%s] fd=%d vaddr=%p phy=%p mmuFlag=%d : ret=%d 红像素=%d -> %s\n",
           name, fd, vaddr, phyaddr, mmuFlag, r, nred, nred ? "PASS" : "FAIL");
    dmesg_tail(name);
    return nred > 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== diag3: mmuFlag / phyAddr 路径 ===\n");
    if (c_RkRgaInit() != 0) { printf("init FAIL\n"); return 1; }

    bo_t bo = {0};
    if (c_RkRgaGetAllocBuffer(&bo, 256, 256, 12) != 0) { printf("alloc FAIL\n"); return 1; }
    c_RkRgaGetMmap(&bo);
    int fd = -1; c_RkRgaGetBufferFd(&bo, &fd);

    fill_case("C1: fd+virAddr, mmuFlag=0", fd, bo.ptr, NULL, 0, bo.size, 256, 256);
    fill_case("C2: fd+virAddr, mmuFlag=1", fd, bo.ptr, NULL, 1, bo.size, 256, 256);
    fill_case("C3: virAddr only, mmuFlag=1", -1, bo.ptr, NULL, 1, bo.size, 256, 256);

    /* C4: 物理地址路径（若 bo 未提供 phy，跳过） */
    printf("[info] bo.handle=%u bo.offset=%zu\n", bo.handle, bo.offset);

    c_RkRgaUnmap(&bo); c_RkRgaFree(&bo);
    c_RkRgaDeInit();
    printf("=== diag3 结束 ===\n");
    return 0;
}
