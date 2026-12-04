#!/usr/bin/env python
"""第四轮：NPU 设备树确认、h264_rkmpp 硬编 + drawbox 画框 PoC、CPU 负载采样。"""
import time
from ssh_helper import get_device

RGB = "/dev/v4l/by-id/usb-C-ASPIRE_EP17WD_RGB_ASPIRE2105280141-video-index0"

CHECKS = [
    ("npu-dt-confirm", "ls -d /proc/device-tree/*npu* /proc/device-tree/*rkai* /proc/device-tree/ff570000* 2>&1; echo '---'; for f in /proc/device-tree/*; do c=$(tr '\\0' ' ' < $f/compatible 2>/dev/null); echo \"$c\" | grep -qiE 'npu|rkai|rockchip,ai' && echo \"HIT: $f = $c\"; done; echo SCAN_DONE"),
    ("vcodec-dev", "ls -la /dev/video* /dev/media* 2>/dev/null; echo '---v4l2-ucp---'; v4l2-ctl --list-devices 2>&1 | head -20"),
    ("fonts", "ls /usr/share/fonts/truetype/ 2>/dev/null | head; fc-list 2>/dev/null | head -3"),
    ("ffmpeg-filters", "ffmpeg -hide_banner -filters 2>/dev/null | grep -E 'drawbox|drawtext'"),
    ("rknpu-in-kernel", "grep -i npu /proc/devices 2>/dev/null; ls /sys/bus/platform/drivers/ 2>/dev/null | grep -iE 'npu|rockchip' ; echo '---'; cat /sys/kernel/debug/devices_deferred 2>/dev/null | grep -i npu; echo DONE"),
    ("webapp-procs", "ps aux 2>/dev/null | head -25"),
]

# PoC: v4l2 MJPG 采集 + CPU drawbox/drawtext 画框 + h264_rkmpp 硬件编码
POC_DRAWBOX_RKMPP = (
    "ffmpeg -hide_banner -loglevel warning -f v4l2 -input_format mjpeg -video_size 1024x768 -framerate 30 -i {rgb} "
    "-vf \"drawbox=x=200:y=150:w=350:h=450:color=red:t=4,drawtext=text='person 0.92':x=200:y=110:fontsize=28:fontcolor=yellow:box=1:boxcolor=black@0.5\" "
    "-t 10 -c:v h264_rkmpp -b:v 2M -an -y /tmp/_box_rkmpp.mp4 2>/tmp/_poc_rkmpp.log; echo EXIT=$?; tail -5 /tmp/_poc_rkmpp.log"
).format(rgb=RGB)

# 对照: 同一画框用 libx264 软编
POC_DRAWBOX_X264 = (
    "ffmpeg -hide_banner -loglevel warning -f v4l2 -input_format mjpeg -video_size 1024x768 -framerate 30 -i {rgb} "
    "-vf \"drawbox=x=200:y=150:w=350:h=450:color=red:t=4,drawtext=text='person 0.92':x=200:y=110:fontsize=28:fontcolor=yellow:box=1:boxcolor=black@0.5\" "
    "-t 10 -c:v libx264 -preset ultrafast -tune zerolatency -b:v 2M -an -y /tmp/_box_x264.mp4 2>/tmp/_poc_x264.log; echo EXIT=$?; tail -5 /tmp/_poc_x264.log"
).format(rgb=RGB)

VERIFY_FRAMES = (
    "for f in /tmp/_box_rkmpp.mp4 /tmp/_box_x264.mp4; do echo \"== $f\"; "
    "ffprobe -hide_banner -select_streams v:0 -show_entries stream=codec_name,width,height,avg_frame_rate -count_frames -show_entries stream=nb_read_frames -i $f 2>/dev/null; "
    "done; "
    "ffmpeg -hide_banner -loglevel warning -ss 5 -i /tmp/_box_rkmpp.mp4 -vframes 1 -y /tmp/_frame_rkmpp.png 2>&1 | tail -2; "
    "ffmpeg -hide_banner -loglevel warning -ss 5 -i /tmp/_box_x264.mp4 -vframes 1 -y /tmp/_frame_x264.png 2>&1 | tail -2; "
    "ls -la /tmp/_frame_*.png; "
    "python3 -c \"import struct,sys; "
    "def png_size(p): "
    "    d=open(p,'rb').read(33); return struct.unpack('>II', d[16:24]); "
    "print('rkmpp_frame', png_size('/tmp/_frame_rkmpp.png')); "
    "print('x264_frame', png_size('/tmp/_frame_x264.png'))\""
)

CPU_SAMPLE = (
    "top -bn2 -d 2 2>/dev/null | grep -E '^%?Cpu|Cpu\\(' | tail -2; "
    "free -m | head -2"
)


def main():
    d = get_device()
    try:
        for tag, cmd in CHECKS:
            try:
                code, out, err = d.run(cmd, timeout=120)
                body = (out or "").strip()
                if not body and err:
                    body = (err or "").strip()
                print(f"[{tag}] (exit={code})")
                print(body if body else "(empty)")
                print("-" * 60)
            except Exception as e:
                print(f"[{tag}] ERROR: {e}")
                print("-" * 60)

        print("[poc-drawbox+rkmpp-10s] CPU 画框 + h264_rkmpp 硬件编码")
        t0 = time.time()
        code, out, err = d.run(POC_DRAWBOX_RKMPP, timeout=120)
        print(f"elapsed={time.time()-t0:.1f}s exit={code}")
        print((out or "")[-1500:])
        print("-" * 60)

        print("[poc-drawbox+x264-10s] 对照组: CPU 画框 + libx264 软编码")
        t0 = time.time()
        code, out, err = d.run(POC_DRAWBOX_X264, timeout=120)
        print(f"elapsed={time.time()-t0:.1f}s exit={code}")
        print((out or "")[-1500:])
        print("-" * 60)

        print("[verify-frames] 抽帧验证")
        code, out, err = d.run(VERIFY_FRAMES, timeout=120)
        print((out or "")[-2500:])
        if err:
            print("STDERR:", err[-800:])
        print("-" * 60)

        code, out, err = d.run(CPU_SAMPLE, timeout=60)
        print("[cpu-idle-now]")
        print((out or err or "").strip())
        print("-" * 60)

        code, out, err = d.run("rm -f /tmp/_box_rkmpp.mp4 /tmp/_box_x264.mp4 /tmp/_poc_rkmpp.log /tmp/_poc_x264.log; echo CLEANED", timeout=15)
        print(out.strip())
    finally:
        d.close()


if __name__ == "__main__":
    main()
