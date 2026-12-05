#!/bin/bash
# 在 RK3399Pro 设备上编译并运行 RGA 画框 + MPP 零拷贝编码 POC。
# 用法: ./run.sh [nframes]
# 产物: /tmp/_rga_box.264（Annex-B 裸流）、/tmp/_rga_box.mp4（ffmpeg 封装）、/tmp/_rga_box.ppm
set -euo pipefail
cd "$(dirname "$0")"

NFRAMES="${1:-300}"

echo "=== 编译 ==="
gcc -O2 -o rga_drawbox_poc rga_drawbox_poc.c \
    -I/usr/include/rga -I/usr/include/rockchip -lrga -lrockchip_mpp

rm -f /tmp/_rga_box.264 /tmp/_rga_box.ppm

echo "=== 运行（/usr/bin/time -v 抓 CPU 占用）==="
EXIT=0
/usr/bin/time -v ./rga_drawbox_poc "$NFRAMES" /tmp/_rga_box.264 /tmp/_rga_box.ppm 2>/tmp/_rga_box.time.txt || EXIT=$?
cat /tmp/_rga_box.time.txt | grep -E "Elapsed|User time|System time|Percent of CPU|Maximum resident"

echo "=== ffmpeg 封装 MP4 ==="
ffmpeg -y -loglevel error -f h264 -i /tmp/_rga_box.264 -c copy /tmp/_rga_box.mp4
ls -l /tmp/_rga_box.264 /tmp/_rga_box.mp4 /tmp/_rga_box.ppm
echo "exit=$EXIT"
