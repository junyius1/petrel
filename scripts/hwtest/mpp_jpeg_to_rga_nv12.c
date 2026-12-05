
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>

#include <rockchip/rk_type.h>
#include <rockchip/mpp_err.h>
#include <rockchip/rk_mpi.h>
#include <rockchip/rk_mpi_cmd.h>
#include <rockchip/mpp_task.h>
#include <rockchip/mpp_meta.h>
#include <rockchip/mpp_packet.h>
#include <rockchip/mpp_frame.h>
#include <rockchip/mpp_buffer.h>

#include <rga/RgaApi.h>

/* -------------------------------------------------- */
/* Configuration                                      */
/* -------------------------------------------------- */

#define JPEG_FILE   "/tmp/rgb_1024x768.jpg"
#define OUTPUT_FILE "/tmp/rga_nv12_output.yuv"

#define IMAGE_WIDTH  1024
#define IMAGE_HEIGHT 768

#define OUTPUT_FORMAT MPP_FMT_YUV422SP

/* JPEG output buffer: conservative allocation */
#define OUTPUT_BUFFER_SIZE \
    ((size_t)IMAGE_WIDTH * IMAGE_HEIGHT * 4)

/* -------------------------------------------------- */
/* Global resources                                    */
/* -------------------------------------------------- */

static MppCtx mpp_ctx = NULL;
static MppApi *mpi = NULL;

static MppBufferGroup buffer_group = NULL;

static MppBuffer input_buffer = NULL;
static MppBuffer output_buffer = NULL;

static MppPacket packet = NULL;
static MppFrame output_frame = NULL;
static MppFrame decoded_frame = NULL;

static MppTask input_task = NULL;
static MppTask output_task = NULL;

static int mpp_created = 0;
static int rga_initialized = 0;

static bo_t dst_bo = {
    .fd = -1
};

static int dst_dma_fd = -1;

/* -------------------------------------------------- */
/* Cleanup                                             */
/* -------------------------------------------------- */

static void cleanup(void)
{
    printf("\nCleaning up...\n");

    if (dst_dma_fd >= 0) {
        close(dst_dma_fd);
        dst_dma_fd = -1;
    }

    if (dst_bo.ptr) {
        c_RkRgaUnmap(&dst_bo);
        dst_bo.ptr = NULL;
    }

    if (dst_bo.fd >= 0) {
        c_RkRgaFree(&dst_bo);
        dst_bo.fd = -1;
    }

    if (decoded_frame == output_frame) {
        decoded_frame = NULL;
    }

    if (decoded_frame) {
        mpp_frame_deinit(&decoded_frame);
        decoded_frame = NULL;
    }

    if (output_frame) {
        mpp_frame_deinit(&output_frame);
        output_frame = NULL;
    }

    if (packet) {
        mpp_packet_deinit(&packet);
        packet = NULL;
    }

    if (input_buffer) {
        mpp_buffer_put(input_buffer);
        input_buffer = NULL;
    }

    if (output_buffer) {
        mpp_buffer_put(output_buffer);
        output_buffer = NULL;
    }

    if (buffer_group) {
        mpp_buffer_group_put(buffer_group);
        buffer_group = NULL;
    }

    if (mpp_created && mpp_ctx) {
        mpp_destroy(mpp_ctx);
        mpp_ctx = NULL;
        mpi = NULL;
        mpp_created = 0;
    }

    if (rga_initialized) {
        c_RkRgaDeInit();
        rga_initialized = 0;
    }

    printf("Cleanup completed.\n");
}

/* -------------------------------------------------- */
/* Read JPEG file                                      */
/* -------------------------------------------------- */

static int read_file(
    const char *filename,
    unsigned char **data,
    size_t *size)
{
    FILE *fp = fopen(filename, "rb");

    if (!fp) {
        perror("fopen JPEG");
        return -1;
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return -1;
    }

    long file_size = ftell(fp);

    if (file_size <= 0) {
        fprintf(stderr, "Invalid JPEG file size\n");
        fclose(fp);
        return -1;
    }

    rewind(fp);

    unsigned char *buf = malloc((size_t)file_size);

    if (!buf) {
        fprintf(stderr, "JPEG malloc failed\n");
        fclose(fp);
        return -1;
    }

    size_t n = fread(buf, 1, (size_t)file_size, fp);

    fclose(fp);

    if (n != (size_t)file_size) {
        fprintf(stderr, "JPEG read incomplete\n");
        free(buf);
        return -1;
    }

    *data = buf;
    *size = n;

    printf("JPEG file: %s\n", filename);
    printf("JPEG size: %zu bytes\n", n);

    return 0;
}

/* -------------------------------------------------- */
/* Initialize MPP                                      */
/* -------------------------------------------------- */

static int init_mpp(void)
{
    MPP_RET ret;

    ret = mpp_create(&mpp_ctx, &mpi);

    printf("mpp_create: %d\n", ret);

    if (ret != MPP_OK)
        return -1;

    mpp_created = 1;

    ret = mpp_init(
        mpp_ctx,
        MPP_CTX_DEC,
        MPP_VIDEO_CodingMJPEG
    );

    printf("mpp_init MJPEG: %d\n", ret);

    if (ret != MPP_OK)
        return -1;

    /*
     * Set JPEG decoder output format to NV16.
     */
    MppFrameFormat fmt = OUTPUT_FORMAT;

    ret = mpi->control(
        mpp_ctx,
        MPP_DEC_SET_OUTPUT_FORMAT,
        &fmt
    );

    printf("MPP_DEC_SET_OUTPUT_FORMAT: %d\n", ret);

    if (ret != MPP_OK)
        return -1;

    /*
     * Use DRM allocator.
     */
    ret = mpp_buffer_group_get_internal(
        &buffer_group,
        MPP_BUFFER_TYPE_DRM
    );

    printf("DRM buffer group: %d\n", ret);

    if (ret != MPP_OK)
        return -1;

    return 0;
}

/* -------------------------------------------------- */
/* Allocate MPP input buffer                           */
/* -------------------------------------------------- */

static int alloc_input_buffer(
    const unsigned char *jpeg_data,
    size_t jpeg_size)
{
    MPP_RET ret;

    ret = mpp_buffer_get(
        buffer_group,
        &input_buffer,
        jpeg_size
    );

    printf("Input DRM buffer allocation: %d\n", ret);

    if (ret != MPP_OK)
        return -1;

    void *ptr = mpp_buffer_get_ptr(input_buffer);

    if (!ptr) {
        fprintf(stderr, "Input buffer pointer is NULL\n");
        return -1;
    }

    memcpy(ptr, jpeg_data, jpeg_size);

    printf("Input buffer size: %zu\n",
           mpp_buffer_get_size(input_buffer));

    printf("Input buffer FD: %d\n",
           mpp_buffer_get_fd(input_buffer));

    return 0;
}

/* -------------------------------------------------- */
/* Allocate MPP output frame                           */
/* -------------------------------------------------- */

static int alloc_output_frame(void)
{
    MPP_RET ret;

    ret = mpp_buffer_get(
        buffer_group,
        &output_buffer,
        OUTPUT_BUFFER_SIZE
    );

    printf("Output DRM buffer allocation: %d\n", ret);

    if (ret != MPP_OK)
        return -1;

    printf("Output buffer size: %zu\n",
           mpp_buffer_get_size(output_buffer));

    printf("Output buffer FD: %d\n",
           mpp_buffer_get_fd(output_buffer));

    ret = mpp_frame_init(&output_frame);

    printf("mpp_frame_init: %d\n", ret);

    if (ret != MPP_OK)
        return -1;

    mpp_frame_set_width(output_frame, IMAGE_WIDTH);
    mpp_frame_set_height(output_frame, IMAGE_HEIGHT);

    mpp_frame_set_hor_stride(output_frame, IMAGE_WIDTH);
    mpp_frame_set_ver_stride(output_frame, IMAGE_HEIGHT);

    mpp_frame_set_fmt(output_frame, OUTPUT_FORMAT);

    mpp_frame_set_buf_size(
        output_frame,
        OUTPUT_BUFFER_SIZE
    );

    mpp_frame_set_buffer(
        output_frame,
        output_buffer
    );

    printf("Output MppFrame initialized\n");

    printf("Frame width: %u\n",
           mpp_frame_get_width(output_frame));

    printf("Frame height: %u\n",
           mpp_frame_get_height(output_frame));

    printf("Frame format: 0x%08x\n",
           (unsigned int)mpp_frame_get_fmt(output_frame));

    return 0;
}

/* -------------------------------------------------- */
/* Initialize MPP packet                               */
/* -------------------------------------------------- */

static int init_input_packet(size_t jpeg_size)
{
    MPP_RET ret;

    void *ptr = mpp_buffer_get_ptr(input_buffer);

    ret = mpp_packet_init_with_buffer(
        &packet,
        input_buffer
    );

    printf("mpp_packet_init_with_buffer: %d\n", ret);

    if (ret != MPP_OK)
        return -1;

    mpp_packet_set_pos(packet, ptr);
    mpp_packet_set_length(packet, jpeg_size);
    mpp_packet_set_eos(packet);

    printf("Packet size: %zu\n",
           mpp_packet_get_size(packet));

    printf("Packet length: %zu\n",
           mpp_packet_get_length(packet));

    printf("Packet EOS: %d\n",
           mpp_packet_get_eos(packet));

    return 0;
}

/* -------------------------------------------------- */
/* MPP task dequeue helper                             */
/* -------------------------------------------------- */

static int dequeue_task(
    MppPortType port,
    MppTask *task)
{
    MPP_RET ret;

    ret = mpi->poll(
        mpp_ctx,
        port,
        MPP_POLL_BLOCK
    );

    if (ret != MPP_OK) {
        fprintf(stderr,
                "MPP poll failed: port=%d ret=%d\n",
                port, ret);
        return -1;
    }

    ret = mpi->dequeue(
        mpp_ctx,
        port,
        task
    );

    if (ret != MPP_OK) {
        fprintf(stderr,
                "MPP dequeue failed: port=%d ret=%d\n",
                port, ret);
        return -1;
    }

    if (!*task) {
        fprintf(stderr, "MPP returned NULL task\n");
        return -1;
    }

    return 0;
}

/* -------------------------------------------------- */
/* MPP JPEG decode using task API                      */
/* -------------------------------------------------- */

static int decode_jpeg(void)
{
    MPP_RET ret;

    /*
     * Get input task.
     */
    printf("\nWaiting for input task...\n");

    if (dequeue_task(MPP_PORT_INPUT, &input_task) < 0)
        return -1;

    /*
     * Attach JPEG packet.
     */
    ret = mpp_task_meta_set_packet(
        input_task,
        KEY_INPUT_PACKET,
        packet
    );

    printf("Set KEY_INPUT_PACKET: %d\n", ret);

    if (ret != MPP_OK)
        return -1;

    /*
     * Attach caller-allocated output frame.
     *
     * JPEG decoder requires caller-supplied output frame
     * on this MPP implementation.
     */
    ret = mpp_task_meta_set_frame(
        input_task,
        KEY_OUTPUT_FRAME,
        output_frame
    );

    printf("Set KEY_OUTPUT_FRAME: %d\n", ret);

    if (ret != MPP_OK)
        return -1;

    /*
     * Submit input task.
     */
    ret = mpi->enqueue(
        mpp_ctx,
        MPP_PORT_INPUT,
        input_task
    );

    printf("Input task enqueue: %d\n", ret);

    if (ret != MPP_OK)
        return -1;

    input_task = NULL;

    /*
     * Get output task.
     */
    printf("\nWaiting for decoded output frame...\n");

    if (dequeue_task(MPP_PORT_OUTPUT, &output_task) < 0)
        return -1;

    /*
     * Retrieve decoded frame.
     */
    ret = mpp_task_meta_get_frame(
        output_task,
        KEY_OUTPUT_FRAME,
        &decoded_frame
    );

    printf("Get KEY_OUTPUT_FRAME: %d\n", ret);

    if (ret != MPP_OK)
        return -1;

    if (!decoded_frame) {
        fprintf(stderr, "Decoded frame is NULL\n");
        return -1;
    }

    printf("output_frame pointer: %p\n",
       (void *)output_frame);

    printf("decoded_frame pointer: %p\n",
        (void *)decoded_frame);

    printf("same frame object: %s\n",
        decoded_frame == output_frame ? "YES" : "NO");

    /*
     * Return output task to MPP.
     */
    ret = mpi->enqueue(
        mpp_ctx,
        MPP_PORT_OUTPUT,
        output_task
    );

    printf("Output task enqueue: %d\n", ret);

    if (ret != MPP_OK)
        return -1;

    output_task = NULL;

    /*
     * Inspect decoded frame.
     */
    printf("\n===== DECODED FRAME =====\n");

    printf("Frame pointer: %p\n",
           (void *)decoded_frame);

    printf("Width: %u\n",
           mpp_frame_get_width(decoded_frame));

    printf("Height: %u\n",
           mpp_frame_get_height(decoded_frame));

    printf("Horizontal stride: %u\n",
           mpp_frame_get_hor_stride(decoded_frame));

    printf("Vertical stride: %u\n",
           mpp_frame_get_ver_stride(decoded_frame));

    printf("Format: 0x%08x\n",
           (unsigned int)mpp_frame_get_fmt(decoded_frame));

    printf("Error info: %u\n",
           mpp_frame_get_errinfo(decoded_frame));

    printf("EOS: %u\n",
           mpp_frame_get_eos(decoded_frame));

    if (mpp_frame_get_errinfo(decoded_frame)) {
        fprintf(stderr, "MPP frame error\n");
        return -1;
    }

    if (!mpp_frame_get_buffer(decoded_frame)) {
        fprintf(stderr, "Decoded frame has no buffer\n");
        return -1;
    }

    printf("MPP JPEG decode successful\n");

    return 0;
}

/* -------------------------------------------------- */
/* Allocate RGA NV12 destination                       */
/* -------------------------------------------------- */

static int alloc_destination(int width, int height)
{
    int ret;

    ret = c_RkRgaGetAllocBuffer(
        &dst_bo,
        width,
        height,
        12
    );

    printf("\nRGA NV12 allocation:\n");

    printf("ret=%d fd=%d size=%zu pitch=%zu\n",
           ret,
           dst_bo.fd,
           dst_bo.size,
           dst_bo.pitch);

    if (ret != 0 || dst_bo.fd < 0 || dst_bo.size == 0)
        return -1;

    ret = c_RkRgaGetMmap(&dst_bo);

    printf("RGA mmap: ret=%d ptr=%p\n",
           ret,
           dst_bo.ptr);

    if (ret != 0 || !dst_bo.ptr)
        return -1;

    ret = c_RkRgaGetBufferFd(
        &dst_bo,
        &dst_dma_fd
    );

    printf("RGA destination DMA-BUF: ret=%d fd=%d\n",
           ret,
           dst_dma_fd);

    if (ret != 0 || dst_dma_fd < 0)
        return -1;

    return 0;
}

/* -------------------------------------------------- */
/* MPP DMA-BUF -> RGA NV12                             */
/* -------------------------------------------------- */

static int convert_frame_to_nv12(void)
{
    RK_U32 width;
    RK_U32 height;
    RK_U32 hor_stride;
    RK_U32 ver_stride;

    MppFrameFormat mpp_fmt;
    MppBuffer mpp_buffer;

    int src_dma_fd;
    int rga_src_fmt;

    size_t buffer_size;
    size_t required_size;

    rga_info_t src_info;
    rga_info_t dst_info;

    width = mpp_frame_get_width(decoded_frame);
    height = mpp_frame_get_height(decoded_frame);

    hor_stride = mpp_frame_get_hor_stride(decoded_frame);
    ver_stride = mpp_frame_get_ver_stride(decoded_frame);

    mpp_fmt = mpp_frame_get_fmt(decoded_frame);

    printf("\n===== MPP FRAME =====\n");

    printf("Width: %u\n", width);
    printf("Height: %u\n", height);
    printf("Hor stride: %u\n", hor_stride);
    printf("Ver stride: %u\n", ver_stride);
    printf("Format: 0x%x\n", (unsigned int)mpp_fmt);

    if (width == 0 || height == 0 ||
        hor_stride < width || ver_stride < height) {
        fprintf(stderr, "Invalid MPP frame dimensions/stride\n");
        return -1;
    }

    /*
     * Identify MPP source format.
     */
    if ((mpp_fmt & MPP_FRAME_FMT_MASK) == MPP_FMT_YUV422SP) {

        printf("MPP source format: NV16\n");

        rga_src_fmt = RK_FORMAT_YCbCr_422_SP;

        required_size =
            (size_t)hor_stride * ver_stride * 2;

    } else if ((mpp_fmt & MPP_FRAME_FMT_MASK) == MPP_FMT_YUV420SP) {

        printf("MPP source format: NV12\n");

        rga_src_fmt = RK_FORMAT_YCbCr_420_SP;

        required_size =
            (size_t)hor_stride * ver_stride * 3 / 2;

    } else {

        fprintf(stderr,
                "Unsupported MPP frame format: 0x%x\n",
                (unsigned int)mpp_fmt);

        return -1;
    }

    /*
     * Get MPP output buffer.
     * Do not release decoded_frame before RGA completes.
     */
    mpp_buffer = mpp_frame_get_buffer(decoded_frame);

    if (!mpp_buffer) {
        fprintf(stderr, "MPP frame buffer is NULL\n");
        return -1;
    }

    buffer_size = mpp_buffer_get_size(mpp_buffer);
    src_dma_fd = mpp_buffer_get_fd(mpp_buffer);

    printf("\n===== MPP DMA-BUF =====\n");

    printf("MPP buffer size: %zu\n", buffer_size);
    printf("MPP DMA-BUF FD: %d\n", src_dma_fd);
    printf("Required source size: %zu\n", required_size);

    if (src_dma_fd < 0) {
        fprintf(stderr, "Invalid MPP DMA-BUF FD\n");
        return -1;
    }

    if (buffer_size < required_size) {
        fprintf(stderr,
                "MPP buffer too small: actual=%zu required=%zu\n",
                buffer_size,
                required_size);
        return -1;
    }

    /*
     * Allocate RGA output buffer.
     */
    if (alloc_destination(width, height) < 0) {
        fprintf(stderr, "RGA destination allocation failed\n");
        return -1;
    }

    size_t dst_required =
        (size_t)width * height * 3 / 2;

    if (dst_bo.size < dst_required) {
        fprintf(stderr,
                "RGA destination too small: actual=%zu required=%zu\n",
                dst_bo.size,
                dst_required);
        return -1;
    }

    /*
     * Configure RGA source.
     *
     * IMPORTANT:
     * src_info.fd is the FD returned by MPP.
     * No CPU image copy is performed here.
     */
    memset(&src_info, 0, sizeof(src_info));
    memset(&dst_info, 0, sizeof(dst_info));

    src_info.fd = src_dma_fd;
    src_info.mmuFlag = 1;
    src_info.format = rga_src_fmt;

    rga_set_rect(
        &src_info.rect,
        0, 0,
        width, height,
        hor_stride, ver_stride,
        rga_src_fmt
    );

    /*
     * Configure RGA destination.
     */
    dst_info.fd = dst_dma_fd;
    dst_info.mmuFlag = 1;
    dst_info.format = RK_FORMAT_YCbCr_420_SP;

    rga_set_rect(
        &dst_info.rect,
        0, 0,
        width, height,
        width, height,
        RK_FORMAT_YCbCr_420_SP
    );

    printf("\n===== RGA SOURCE =====\n");

    printf("FD: %d\n", src_info.fd);
    printf("Format: 0x%x\n", src_info.rect.format);
    printf("Width: %d\n", src_info.rect.width);
    printf("Height: %d\n", src_info.rect.height);
    printf("Wstride: %d\n", src_info.rect.wstride);
    printf("Hstride: %d\n", src_info.rect.hstride);

    printf("\n===== RGA DESTINATION =====\n");

    printf("FD: %d\n", dst_info.fd);
    printf("Format: 0x%x\n", dst_info.rect.format);
    printf("Width: %d\n", dst_info.rect.width);
    printf("Height: %d\n", dst_info.rect.height);
    printf("Wstride: %d\n", dst_info.rect.wstride);
    printf("Hstride: %d\n", dst_info.rect.hstride);

    /*
     * Execute hardware conversion.
     */
    printf("\nStarting MPP -> RGA conversion...\n");

    int ret = c_RkRgaBlit(
        &src_info,
        &dst_info,
        NULL
    );

    printf("RGA blit result: %d\n", ret);

    if (ret != 0) {
        fprintf(stderr, "RGA blit failed\n");
        return -1;
    }

    printf("MPP -> RGA conversion completed\n");

    return 0;
}

/* -------------------------------------------------- */
/* Verify and save NV12 output                         */
/* -------------------------------------------------- */

static int verify_and_save(int width, int height)
{
    size_t y_size = (size_t)width * height;
    size_t total_size = y_size * 3 / 2;

    unsigned char *dst =
        (unsigned char *)dst_bo.ptr;

    if (!dst) {
        fprintf(stderr, "RGA output pointer is NULL\n");
        return -1;
    }

    unsigned char min_value = 255;
    unsigned char max_value = 0;

    uint64_t hash = 1469598103934665603ULL;

    for (size_t i = 0; i < total_size; i++) {

        if (dst[i] < min_value)
            min_value = dst[i];

        if (dst[i] > max_value)
            max_value = dst[i];

        hash ^= dst[i];
        hash *= 1099511628211ULL;
    }

    printf("\n===== NV12 OUTPUT =====\n");

    printf("Y[0]: %u\n", dst[0]);
    printf("UV[0]: %u\n", dst[y_size]);

    printf("Min value: %u\n", min_value);
    printf("Max value: %u\n", max_value);

    printf("Checksum: %016llx\n",
           (unsigned long long)hash);

    FILE *fp = fopen(OUTPUT_FILE, "wb");

    if (!fp) {
        perror("fopen output");
        return -1;
    }

    size_t written = fwrite(
        dst,
        1,
        total_size,
        fp
    );

    fclose(fp);

    if (written != total_size) {
        fprintf(stderr, "NV12 output write incomplete\n");
        return -1;
    }

    printf("Saved NV12: %s\n", OUTPUT_FILE);
    printf("Output size: %zu bytes\n", total_size);

    return 0;
}

/* -------------------------------------------------- */
/* Main                                                */
/* -------------------------------------------------- */

int main(void)
{
    unsigned char *jpeg_data = NULL;
    size_t jpeg_size = 0;

    int ret = 1;

    printf("========================================\n");
    printf("MPP JPEG -> RGA NV12\n");
    printf("========================================\n");

    /*
     * Initialize RGA.
     */
    int rga_ret = c_RkRgaInit();

    printf("RGA init: %d\n", rga_ret);

    if (rga_ret != 0)
        goto done;

    rga_initialized = 1;

    /*
     * Read JPEG.
     */
    if (read_file(
            JPEG_FILE,
            &jpeg_data,
            &jpeg_size) < 0) {
        goto done;
    }

    /*
     * Initialize MPP decoder.
     */
    if (init_mpp() < 0)
        goto done;

    /*
     * Allocate and fill JPEG input DRM buffer.
     */
    if (alloc_input_buffer(
            jpeg_data,
            jpeg_size) < 0) {
        goto done;
    }

    /*
     * Allocate NV16 output DRM buffer and frame.
     */
    if (alloc_output_frame() < 0)
        goto done;

    /*
     * Initialize input packet.
     */
    if (init_input_packet(jpeg_size) < 0)
        goto done;

    /*
     * Decode JPEG through MPP task API.
     */
    if (decode_jpeg() < 0)
        goto done;

    /*
     * Direct MPP DMA-BUF -> RGA conversion.
     */
    if (convert_frame_to_nv12() < 0)
        goto done;

    /*
     * Verify and save.
     */
    RK_U32 width =
        mpp_frame_get_width(decoded_frame);

    RK_U32 height =
        mpp_frame_get_height(decoded_frame);

    if (verify_and_save(width, height) < 0)
        goto done;

    printf("\n========================================\n");
    printf("MPP JPEG -> RGA NV12 completed\n");
    printf("========================================\n");

    ret = 0;

done:

    cleanup();

    free(jpeg_data);

    return ret;
}
