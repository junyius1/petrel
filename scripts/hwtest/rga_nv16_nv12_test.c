
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

#include <rga/RgaApi.h>

#define W 1024
#define H 768

#define NV16_SIZE ((size_t)W * H * 2)
#define NV12_SIZE ((size_t)W * H * 3 / 2)

static void cleanup_bo(bo_t *bo)
{
    if (bo->ptr != NULL) {
        c_RkRgaUnmap(bo);
        bo->ptr = NULL;
    }

    if (bo->fd >= 0) {
        c_RkRgaFree(bo);
        bo->fd = -1;
    }
}

static uint64_t checksum(const unsigned char *p, size_t n)
{
    uint64_t h = 1469598103934665603ULL;

    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }

    return h;
}

static int alloc_bo(bo_t *bo, int bpp, const char *name)
{
    memset(bo, 0, sizeof(*bo));
    bo->fd = -1;

    int ret = c_RkRgaGetAllocBuffer(bo, W, H, bpp);

    printf("%s allocation: ret=%d fd=%d size=%zu pitch=%zu\n",
           name, ret, bo->fd, bo->size, bo->pitch);

    if (ret != 0 || bo->fd < 0 || bo->size == 0) {
        fprintf(stderr, "%s allocation failed\n", name);
        return -1;
    }

    ret = c_RkRgaGetMmap(bo);

    printf("%s mmap: ret=%d ptr=%p\n",
           name, ret, bo->ptr);

    if (ret != 0 || bo->ptr == NULL) {
        fprintf(stderr, "%s mmap failed\n", name);
        return -1;
    }

    return 0;
}

static int verify_output(const unsigned char *dst)
{
    size_t y_size = (size_t)W * H;

    size_t y_errors = 0;
    size_t uv_errors = 0;

    /* Check the complete Y plane. */
    for (size_t i = 0; i < y_size; i++) {
        if (dst[i] != 80)
            y_errors++;
    }

    /* Check the complete interleaved UV plane. */
    for (size_t i = y_size; i < NV12_SIZE; i++) {
        if (dst[i] != 128)
            uv_errors++;
    }

    printf("Y plane errors : %zu\n", y_errors);
    printf("UV plane errors: %zu\n", uv_errors);

    return (y_errors == 0 && uv_errors == 0) ? 0 : -1;
}

int main(void)
{
    bo_t src_bo = {.fd = -1};
    bo_t dst_bo = {.fd = -1};

    int src_dma_fd = -1;
    int dst_dma_fd = -1;

    int rga_initialized = 0;
    int ret;
    int exit_code = 1;

    unsigned char *src;
    unsigned char *dst;

    rga_info_t src_info;
    rga_info_t dst_info;

    /* Initialize RGA. */
    ret = c_RkRgaInit();

    printf("RGA init: %d\n", ret);

    if (ret != 0)
        goto cleanup;

    rga_initialized = 1;

    /*
     * Allocate source and destination buffers.
     *
     * NV16: 16 bits per pixel.
     * NV12: 12 bits per pixel.
     */
    if (alloc_bo(&src_bo, 16, "NV16") < 0)
        goto cleanup;

    if (alloc_bo(&dst_bo, 12, "NV12") < 0)
        goto cleanup;

    printf("\n");
    printf("src_bo.pitch=%zu dst_bo.pitch=%zu\n",
           src_bo.pitch, dst_bo.pitch);

    printf("src_bo.size=%zu dst_bo.size=%zu\n",
           src_bo.size, dst_bo.size);

    printf("src_required=%zu dst_required=%zu\n",
           NV16_SIZE, NV12_SIZE);

    if (src_bo.size < NV16_SIZE ||
        dst_bo.size < NV12_SIZE) {
        fprintf(stderr, "Buffer allocation too small\n");
        goto cleanup;
    }

    /*
     * Export DRM GEM buffers as DMA-BUF FDs.
     * bo.fd is the DRM device FD, not the image DMA-BUF FD.
     */
    ret = c_RkRgaGetBufferFd(&src_bo, &src_dma_fd);

    printf("NV16 DMA-BUF export: ret=%d fd=%d\n",
           ret, src_dma_fd);

    if (ret != 0 || src_dma_fd < 0) {
        fprintf(stderr, "NV16 DMA-BUF export failed\n");
        goto cleanup;
    }

    ret = c_RkRgaGetBufferFd(&dst_bo, &dst_dma_fd);

    printf("NV12 DMA-BUF export: ret=%d fd=%d\n",
           ret, dst_dma_fd);

    if (ret != 0 || dst_dma_fd < 0) {
        fprintf(stderr, "NV12 DMA-BUF export failed\n");
        goto cleanup;
    }

    /*
     * CPU initializes source NV16 buffer.
     *
     * NV16 layout:
     * Y plane  : W * H bytes, value 80.
     * UV plane : W * H bytes, value 128.
     */
    src = (unsigned char *)src_bo.ptr;
    dst = (unsigned char *)dst_bo.ptr;

    memset(src, 128, NV16_SIZE);
    memset(src, 80, (size_t)W * H);

    /* Initialize destination NV12 buffer. */
    memset(dst, 0, NV12_SIZE);

    /*
     * Configure RGA source and destination.
     */
    memset(&src_info, 0, sizeof(src_info));
    memset(&dst_info, 0, sizeof(dst_info));

    src_info.fd = src_dma_fd;
    src_info.mmuFlag = 1;
    src_info.format = RK_FORMAT_YCbCr_422_SP;

    rga_set_rect(&src_info.rect,
                 0, 0, W, H, W, H,
                 RK_FORMAT_YCbCr_422_SP);

    dst_info.fd = dst_dma_fd;
    dst_info.mmuFlag = 1;
    dst_info.format = RK_FORMAT_YCbCr_420_SP;

    rga_set_rect(&dst_info.rect,
                 0, 0, W, H, W, H,
                 RK_FORMAT_YCbCr_420_SP);

    printf("\n");
    printf("RGA source:\n");
    printf("  DMA-BUF FD = %d\n", src_info.fd);
    printf("  format     = 0x%x\n", src_info.rect.format);
    printf("  width      = %d\n", src_info.rect.width);
    printf("  height     = %d\n", src_info.rect.height);
    printf("  wstride    = %d\n", src_info.rect.wstride);
    printf("  hstride    = %d\n", src_info.rect.hstride);

    printf("\n");
    printf("RGA destination:\n");
    printf("  DMA-BUF FD = %d\n", dst_info.fd);
    printf("  format     = 0x%x\n", dst_info.rect.format);
    printf("  width      = %d\n", dst_info.rect.width);
    printf("  height     = %d\n", dst_info.rect.height);
    printf("  wstride    = %d\n", dst_info.rect.wstride);
    printf("  hstride    = %d\n", dst_info.rect.hstride);

    /*
     * NV16 -> NV12 hardware conversion.
     */
    printf("\nStarting RGA blit...\n");

    ret = c_RkRgaBlit(&src_info, &dst_info, NULL);

    printf("RGA blit result: %d\n", ret);

    if (ret != 0) {
        fprintf(stderr, "RGA blit failed\n");
        goto cleanup;
    }

    /*
     * Inspect output.
     */
    printf("\n");
    printf("Output checksum: %016llx\n",
           (unsigned long long)checksum(dst, NV12_SIZE));

    printf("Output Y[0]     = %u (expected 80)\n",
           dst[0]);

    printf("Output Y[last]  = %u (expected 80)\n",
           dst[(size_t)W * H - 1]);

    printf("Output UV[0]    = %u (expected 128)\n",
           dst[(size_t)W * H]);

    printf("Output UV[last] = %u (expected 128)\n",
           dst[NV12_SIZE - 1]);

    /*
     * Verify all output bytes.
     */
    if (verify_output(dst) < 0) {
        fprintf(stderr, "Output data verification FAILED\n");
        goto cleanup;
    }

    printf("\n");
    printf("Output data verification PASSED\n");
    printf("NV16 -> NV12 conversion completed\n");

    exit_code = 0;

cleanup:

    /*
     * Close exported DMA-BUF FDs before releasing BOs.
     */
    if (dst_dma_fd >= 0) {
        close(dst_dma_fd);
        dst_dma_fd = -1;
    }

    if (src_dma_fd >= 0) {
        close(src_dma_fd);
        src_dma_fd = -1;
    }

    cleanup_bo(&dst_bo);
    cleanup_bo(&src_bo);

    if (rga_initialized)
        c_RkRgaDeInit();

    return exit_code;
}
