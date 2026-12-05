ffmpeg \
    -f rawvideo \
    -pixel_format nv12 \
    -video_size 1024x768 \
    -i /tmp/rga_nv12_output.yuv \
    -frames:v 1 \
    /tmp/rga_nv12_output.png