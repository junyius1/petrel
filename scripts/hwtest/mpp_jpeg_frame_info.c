
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <inttypes.h>

#include "rk_mpi.h"
#include "rk_mpi_cmd.h"
#include "mpp_packet.h"
#include "mpp_frame.h"
#include "mpp_buffer.h"
#include "mpp_task.h"
#include "mpp_meta.h"

#define DEFAULT_JPEG_PATH "/tmp/rgb_1024x768.jpg"

#define IMAGE_WIDTH       1024
#define IMAGE_HEIGHT      768

#define ALIGN_16(x)       (((x) + 15) & ~15)

#define CHECK_MPP(expr)                                                   \
    do {                                                                  \
        MPP_RET _ret = (expr);                                            \
        if (_ret != MPP_OK) {                                             \
            fprintf(stderr, "MPP error: %s returned %d at %s:%d\n",       \
                    #expr, _ret, __FILE__, __LINE__);                     \
            goto cleanup;                                                 \
        }                                                                 \
    } while (0)

int main(int argc, char **argv)
{
    const char *jpeg_path =
        (argc > 1) ? argv[1] : DEFAULT_JPEG_PATH;

    FILE *fp = NULL;
    uint8_t *jpeg_data = NULL;
    size_t jpeg_size = 0;

    MppCtx ctx = NULL;
    MppApi *mpi = NULL;

    MppPacket packet = NULL;

    MppBufferGroup input_group = NULL;
    MppBuffer input_buffer = NULL;
    void *input_ptr = NULL;

    MppBufferGroup output_group = NULL;
    MppBuffer output_buffer = NULL;

    MppFrame output_frame = NULL;
    MppFrame decoded_frame = NULL;

    MppTask input_task = NULL;
    MppTask output_task = NULL;

    MPP_RET ret = MPP_OK;
    int exit_code = 1;

    RK_U32 width = IMAGE_WIDTH;
    RK_U32 height = IMAGE_HEIGHT;

    RK_U32 hor_stride = ALIGN_16(width);
    RK_U32 ver_stride = ALIGN_16(height);

    /*
     * JPEG may decode to YUV420 or YUV422.
     * Allocate 4 bytes per stride pixel, following the
     * Rockchip MPP JPEG output-buffer allocation approach.
     */
    size_t output_size =
        (size_t)hor_stride * ver_stride * 4;

    printf("========================================\n");
    printf("MPP JPEG decoder / output frame test\n");
    printf("========================================\n");

    printf("JPEG file : %s\n", jpeg_path);
    printf("Resolution: %u x %u\n", width, height);
    printf("Stride    : %u x %u\n", hor_stride, ver_stride);
    printf("Output buffer allocation: %zu bytes\n",
           output_size);

    /*
     * 1. Read JPEG file.
     */
    fp = fopen(jpeg_path, "rb");

    if (!fp) {
        fprintf(stderr, "Cannot open JPEG file: %s (%s)\n",
                jpeg_path, strerror(errno));
        goto cleanup;
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        fprintf(stderr, "fseek failed\n");
        goto cleanup;
    }

    long file_size = ftell(fp);

    if (file_size <= 0) {
        fprintf(stderr, "Invalid JPEG file size: %ld\n",
                file_size);
        goto cleanup;
    }

    if (fseek(fp, 0, SEEK_SET) != 0) {
        fprintf(stderr, "fseek failed\n");
        goto cleanup;
    }

    jpeg_size = (size_t)file_size;

    jpeg_data = (uint8_t *)malloc(jpeg_size);

    if (!jpeg_data) {
        fprintf(stderr, "Cannot allocate JPEG input memory\n");
        goto cleanup;
    }

    if (fread(jpeg_data, 1, jpeg_size, fp) != jpeg_size) {
        fprintf(stderr, "Failed to read complete JPEG file\n");
        goto cleanup;
    }

    fclose(fp);
    fp = NULL;

    printf("\nJPEG input size: %zu bytes\n", jpeg_size);

    /*
     * 2. Create MPP decoder context.
     */
    CHECK_MPP(mpp_create(&ctx, &mpi));

    CHECK_MPP(mpp_init(
        ctx,
        MPP_CTX_DEC,
        MPP_VIDEO_CodingMJPEG
    ));

    printf("\nMPP decoder initialized\n");

    /*
     * 3. Set JPEG decoder output format to NV16.
     *
     * MPP_FMT_YUV422SP = NV16.
     */
    MppFrameFormat output_fmt = MPP_FMT_YUV422SP;

    CHECK_MPP(mpi->control(
        ctx,
        MPP_DEC_SET_OUTPUT_FORMAT,
        &output_fmt
    ));

    printf("MPP output format set to NV16\n");

    /*
     * 4. Allocate DRM input buffer.
     */
    CHECK_MPP(mpp_buffer_group_get_internal(
        &input_group,
        MPP_BUFFER_TYPE_DRM
    ));

    CHECK_MPP(mpp_buffer_get(
        input_group,
        &input_buffer,
        jpeg_size
    ));

    input_ptr = mpp_buffer_get_ptr(input_buffer);

    if (!input_ptr) {
        fprintf(stderr, "Cannot map MPP input buffer\n");
        goto cleanup;
    }

    memcpy(input_ptr, jpeg_data, jpeg_size);

    printf("\nInput DRM buffer allocated\n");
    printf("Input buffer size: %zu\n",
           mpp_buffer_get_size(input_buffer));
    printf("Input buffer FD  : %d\n",
           mpp_buffer_get_fd(input_buffer));

    /*
     * 5. Create MppPacket from DRM input buffer.
     */
    CHECK_MPP(mpp_packet_init_with_buffer(
        &packet,
        input_buffer
    ));

    mpp_packet_set_pos(packet, input_ptr);
    mpp_packet_set_length(packet, jpeg_size);

    CHECK_MPP(mpp_packet_set_eos(packet));

    printf("\nMPP packet initialized\n");
    printf("Packet size  : %zu\n",
           mpp_packet_get_size(packet));
    printf("Packet length: %zu\n",
           mpp_packet_get_length(packet));
    printf("Packet EOS   : %u\n",
           mpp_packet_get_eos(packet));

    /*
     * 6. Allocate independent DRM output buffer.
     *
     * IMPORTANT:
     * This buffer is NOT the JPEG input buffer.
     */
    CHECK_MPP(mpp_buffer_group_get_internal(
        &output_group,
        MPP_BUFFER_TYPE_DRM
    ));

    CHECK_MPP(mpp_buffer_get(
        output_group,
        &output_buffer,
        output_size
    ));

    printf("\nOutput DRM buffer allocated\n");
    printf("Output buffer size: %zu\n",
           mpp_buffer_get_size(output_buffer));
    printf("Output buffer FD  : %d\n",
           mpp_buffer_get_fd(output_buffer));

    /*
     * 7. Create output MppFrame.
     */
    CHECK_MPP(mpp_frame_init(&output_frame));

    mpp_frame_set_width(output_frame, width);
    mpp_frame_set_height(output_frame, height);

    mpp_frame_set_hor_stride(output_frame, hor_stride);
    mpp_frame_set_ver_stride(output_frame, ver_stride);

    mpp_frame_set_fmt(output_frame, output_fmt);
    mpp_frame_set_buf_size(output_frame, output_size);
    mpp_frame_set_buffer(output_frame, output_buffer);

    printf("\nOutput MppFrame initialized\n");
    printf("Frame width      : %u\n",
           mpp_frame_get_width(output_frame));
    printf("Frame height     : %u\n",
           mpp_frame_get_height(output_frame));
    printf("Frame hor_stride : %u\n",
           mpp_frame_get_hor_stride(output_frame));
    printf("Frame ver_stride : %u\n",
           mpp_frame_get_ver_stride(output_frame));
    printf("Frame format     : 0x%08x\n",
           (unsigned int)mpp_frame_get_fmt(output_frame));

    /*
     * 8. Dequeue input task.
     */
    printf("\nWaiting for input task...\n");

    CHECK_MPP(mpi->poll(
        ctx,
        MPP_PORT_INPUT,
        MPP_POLL_MAX
    ));

    CHECK_MPP(mpi->dequeue(
        ctx,
        MPP_PORT_INPUT,
        &input_task
    ));

    if (!input_task) {
        fprintf(stderr, "Input task is NULL\n");
        goto cleanup;
    }

    /*
     * 9. Attach both input packet and output frame.
     *
     * IMPORTANT:
     * JPEG decoder needs KEY_OUTPUT_FRAME to be supplied
     * with the input task on this task-based path.
     */
    CHECK_MPP(mpp_task_meta_set_packet(
        input_task,
        KEY_INPUT_PACKET,
        packet
    ));

    CHECK_MPP(mpp_task_meta_set_frame(
        input_task,
        KEY_OUTPUT_FRAME,
        output_frame
    ));

    printf("Input packet and output frame attached to task\n");

    /*
     * 10. Submit input task.
     */
    CHECK_MPP(mpi->enqueue(
        ctx,
        MPP_PORT_INPUT,
        input_task
    ));

    input_task = NULL;

    printf("Input task submitted\n");

    /*
     * 11. Wait for output task.
     */
    printf("\nWaiting for decoded output frame...\n");

    CHECK_MPP(mpi->poll(
        ctx,
        MPP_PORT_OUTPUT,
        MPP_POLL_MAX
    ));

    CHECK_MPP(mpi->dequeue(
        ctx,
        MPP_PORT_OUTPUT,
        &output_task
    ));

    if (!output_task) {
        fprintf(stderr, "Output task is NULL\n");
        goto cleanup;
    }

    /*
     * 12. Get decoded frame from output task.
     */
    ret = mpp_task_meta_get_frame(
        output_task,
        KEY_OUTPUT_FRAME,
        &decoded_frame
    );

    if (ret != MPP_OK || !decoded_frame) {
        fprintf(stderr,
                "Cannot get decoded output frame: ret=%d frame=%p\n",
                ret, (void *)decoded_frame);

        /*
         * Return output task to MPP even when metadata is invalid.
         */
        MPP_RET enqueue_ret = mpi->enqueue(
            ctx,
            MPP_PORT_OUTPUT,
            output_task
        );

        output_task = NULL;

        if (enqueue_ret != MPP_OK) {
            fprintf(stderr,
                    "Failed to return output task: %d\n",
                    enqueue_ret);
        }

        goto cleanup;
    }

    /*
     * 13. Inspect decoded frame.
     */
    printf("\n========================================\n");
    printf("Decoded frame information\n");
    printf("========================================\n");

    printf("Frame pointer : %p\n",
           (void *)decoded_frame);

    printf("Width         : %u\n",
           mpp_frame_get_width(decoded_frame));

    printf("Height        : %u\n",
           mpp_frame_get_height(decoded_frame));

    printf("Horizontal stride: %u\n",
           mpp_frame_get_hor_stride(decoded_frame));

    printf("Vertical stride  : %u\n",
           mpp_frame_get_ver_stride(decoded_frame));

    printf("Format        : 0x%08x\n",
           (unsigned int)mpp_frame_get_fmt(decoded_frame));

    printf("Buffer size   : %zu\n",
           mpp_frame_get_buf_size(decoded_frame));

    printf("Error info    : 0x%08x\n",
           mpp_frame_get_errinfo(decoded_frame));

    printf("EOS           : %u\n",
           mpp_frame_get_eos(decoded_frame));

    /*
     * 14. Get output DMA-BUF FD.
     */
    MppBuffer decoded_buffer =
        mpp_frame_get_buffer(decoded_frame);

    if (!decoded_buffer) {
        fprintf(stderr, "Decoded frame has NULL buffer\n");
        goto return_output_task;
    }

    int output_fd = mpp_buffer_get_fd(decoded_buffer);

    printf("\n========================================\n");
    printf("Decoded DMA-BUF information\n");
    printf("========================================\n");

    printf("Output DMA-BUF FD: %d\n", output_fd);

    printf("MPP buffer size  : %zu\n",
           mpp_buffer_get_size(decoded_buffer));

    printf("Frame buffer ptr : %p\n",
           (void *)decoded_buffer);

    if (output_fd < 0) {
        fprintf(stderr, "Invalid output DMA-BUF FD\n");
        goto return_output_task;
    }

    if (mpp_frame_get_errinfo(decoded_frame) != 0) {
        fprintf(stderr,
                "Decoder reported frame error: 0x%x\n",
                mpp_frame_get_errinfo(decoded_frame));
        goto return_output_task;
    }

    if (mpp_frame_get_width(decoded_frame) != width ||
        mpp_frame_get_height(decoded_frame) != height) {
        fprintf(stderr, "Unexpected decoded frame dimensions\n");
        goto return_output_task;
    }

    printf("\nJPEG decode frame inspection successful\n");

    exit_code = 0;

return_output_task:

    /*
     * 15. Return output task to MPP.
     */
    if (output_task) {
        MPP_RET enqueue_ret = mpi->enqueue(
            ctx,
            MPP_PORT_OUTPUT,
            output_task
        );

        output_task = NULL;

        if (enqueue_ret != MPP_OK) {
            fprintf(stderr,
                    "Failed to return output task: %d\n",
                    enqueue_ret);
            exit_code = 1;
        }
    }

cleanup:

    /*
     * Return any task that was dequeued but not submitted.
     */
    if (input_task && mpi && ctx) {
        mpi->enqueue(ctx, MPP_PORT_INPUT, input_task);
        input_task = NULL;
    }

    if (output_task && mpi && ctx) {
        mpi->enqueue(ctx, MPP_PORT_OUTPUT, output_task);
        output_task = NULL;
    }

    /*
     * Destroy MPP context before releasing the buffers
     * referenced by its tasks.
     */
    if (ctx) {
        printf("\nDestroying MPP context...\n");
        mpp_destroy(ctx);
        ctx = NULL;
        mpi = NULL;
    }

    if (packet) {
        mpp_packet_deinit(&packet);
        packet = NULL;
    }

    if (output_frame) {
        mpp_frame_deinit(&output_frame);
        output_frame = NULL;
    }

    if (input_buffer) {
        mpp_buffer_put(input_buffer);
        input_buffer = NULL;
    }

    if (output_buffer) {
        mpp_buffer_put(output_buffer);
        output_buffer = NULL;
    }

    if (input_group) {
        mpp_buffer_group_put(input_group);
        input_group = NULL;
    }

    if (output_group) {
        mpp_buffer_group_put(output_group);
        output_group = NULL;
    }

    if (fp) {
        fclose(fp);
        fp = NULL;
    }

    if (jpeg_data) {
        free(jpeg_data);
        jpeg_data = NULL;
    }

    printf("\n========================================\n");

    if (exit_code == 0) {
        printf("TEST SUCCESS\n");
    } else {
        printf("TEST FAILED\n");
    }

    printf("========================================\n");

    return exit_code;
}
