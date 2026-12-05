v4l2-ctl -d /dev/video0 \
    --set-fmt-video=width=1024,height=768,pixelformat=MJPG \
    --set-parm=30 \
    --stream-mmap=4 \
    --stream-count=1 \
    --stream-to=/tmp/rgb_1024x768.jpg