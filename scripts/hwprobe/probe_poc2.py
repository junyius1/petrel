#!/usr/bin/env python
"""第五轮：修复 rkmpp 画框 PoC（显式 format 转换）+ 双路全链路负载实测。"""
import time
from ssh_helper import get_device

RGB = "/dev/v4l/by-id/usb-C-ASPIRE_EP17WD_RGB_ASPIRE2105280141-video-index0"
NIR = "/dev/v4l/by-id/usb-C-ASPIRE_EP17LM_NIR_ASPIREIR2105280141-video-index0"

CHECKS = [
    ("rkmpp-fmt1",  # drawbox+drawtext + 显式 format=nv12 -> rkmpp
     "ffmpeg -hide_banner -loglevel error -f v4l2 -input_format mjpeg -video_size 1024x768 -framerate 30 -i " + RGB +
     " -vf \"drawbox=x=200:y=150:w=350:h=450:color=red:t=4,drawtext=text='person 0.92':x=200:y=110:fontsize=28:fontcolor=yellow:box=1:boxcolor=black@0.5,format=nv12\" "
     "-t 6 -c:v h264_rkmpp -b:v 2M -an -y /tmp/_t1.mp4 2>&1 | tail -4; echo EXIT=$?; ffprobe -v error -select_streams v:0 -show_entries stream=codec_name,nb_frames -count_frames -i /tmp/_t1.mp4 2>&1 | tail -4"),
    ("rkmpp-fmt2",  # 仅 drawbox + format=nv12 -> rkmpp
     "ffmpeg -hide_banner -loglevel error -f v4l2 -input_format mjpeg -video_size 1024x768 -framerate 30 -i " + RGB +
     " -vf \"drawbox=x=200:y=150:w=350:h=450:color=red:t=4,format=nv12\" "
     "-t 6 -c:v h264_rkmpp -b:v 2M -an -y /tmp/_t2.mp4 2>&1 | tail -4; echo EXIT=$?; ffprobe -v error -select_streams v:0 -show_entries stream=codec_name,nb_frames -count_frames -i /tmp/_t2.mp4 2>&1 | tail -4"),
    ("rkmpp-fmt3",  # 无画框直接 rkmpp（验证 rkmpp 编码器本身可用）
     "ffmpeg -hide_banner -loglevel error -f v4l2 -input_format mjpeg -video_size 1024x768 -framerate 30 -i " + RGB +
     " -vf format=nv12 -t 6 -c:v h264_rkmpp -b:v 2M -an -y /tmp/_t3.mp4 2>&1 | tail -4; echo EXIT=$?; ffprobe -v error -select_streams v:0 -show_entries stream=codec_name,nb_frames -count_frames -i /tmp/_t3.mp4 2>&1 | tail -4"),
    ("swscale-cap",
     "python3 -c \"print('n/a')\"; ffmpeg -hide_banner -h filter=auto_scaler 2>&1 | head -5"),
]

# 双路全链路负载实测：每路 = v4l2 MJPG 采集 + drawbox + drawtext + libx264 编码，30s，同时跑
DUAL_LOAD = (
    "rm -f /tmp/_d1.mp4 /tmp/_d2.mp4; "
    "ffmpeg -hide_banner -loglevel error -threads 2 -f v4l2 -input_format mjpeg -video_size 1024x768 -framerate 30 -i {rgb} "
    "-vf \"drawbox=x=200:y=150:w=350:h=450:color=red:t=4,drawtext=text='person 0.92':x=200:y=110:fontsize=28:fontcolor=yellow:box=1:boxcolor=black@0.5\" "
    "-t 30 -c:v libx264 -preset ultrafast -tune zerolatency -b:v 2M -an -y /tmp/_d1.mp4 2>/tmp/_d1.log & P1=$!; "
    "ffmpeg -hide_banner -loglevel error -threads 2 -f v4l2 -input_format mjpeg -video_size 1024x768 -framerate 30 -i {nir} "
    "-vf \"drawbox=x=200:y=150:w=350:h=450:color=red:t=4,drawtext=text='person 0.92':x=200:y=110:fontsize=28:fontcolor=yellow:box=1:boxcolor=black@0.5\" "
    "-t 30 -c:v libx264 -preset ultrafast -tune zerolatency -b:v 2M -an -y /tmp/_d2.mp4 2>/tmp/_d2.log & P2=$!; "
    "sleep 5; top -bn1 2>/dev/null | grep -E '^%?Cpu|Cpu\\(' | head -2 > /tmp/_load_mid.txt; "
    "wait $P1; R1=$?; wait $P2; R2=$?; "
    "echo R1=$R1 R2=$R2; echo '--- load mid ---'; cat /tmp/_load_mid.txt; "
    "echo '--- d1 ---'; ffprobe -v error -select_streams v:0 -count_frames -show_entries stream=nb_read_frames,avg_frame_rate -i /tmp/_d1.mp4 2>&1 | tail -3; "
    "echo '--- d2 ---'; ffprobe -v error -select_streams v:0 -count_frames -show_entries stream=nb_read_frames,avg_frame_rate -i /tmp/_d2.mp4 2>&1 | tail -3; "
    "echo '--- logs ---'; cat /tmp/_d1.log /tmp/_d2.log; "
    "top -bn1 2>/dev/null | grep -E 'Cpu\\(' | head -1; free -m | head -2; "
    "cat /sys/class/thermal/thermal_zone0/temp"
).format(rgb=RGB, nir=NIR)


def main():
    d = get_device()
    try:
        for tag, cmd in CHECKS:
            t0 = time.time()
            code, out, err = d.run(cmd, timeout=120)
            print(f"[{tag}] (exit={code}, {time.time()-t0:.1f}s)")
            print((out or err or "").strip()[-1200:])
            print("-" * 60)

        print("[dual-full-pipeline-30s] 双路 采集+画框+drawtext+libx264 同时运行")
        t0 = time.time()
        code, out, err = d.run(DUAL_LOAD, timeout=180)
        print(f"elapsed={time.time()-t0:.1f}s exit={code}")
        print((out or "")[-2500:])
        if err:
            print("STDERR:", err[-600:])
        d.run("rm -f /tmp/_t1.mp4 /tmp/_t2.mp4 /tmp/_t3.mp4 /tmp/_d1.mp4 /tmp/_d2.mp4 /tmp/_d1.log /tmp/_d2.log /tmp/_load_mid.txt; echo CLEANED", timeout=15)
    finally:
        d.close()


if __name__ == "__main__":
    main()
