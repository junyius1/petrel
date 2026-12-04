#!/usr/bin/env python
"""第六轮：h264_rkmpp 隔离排查 + 双路负载正确采样（top -bn2）。"""
import time
from ssh_helper import get_device

RGB = "/dev/v4l/by-id/usb-C-ASPIRE_EP17WD_RGB_ASPIRE2105280141-video-index0"
NIR = "/dev/v4l/by-id/usb-C-ASPIRE_EP17LM_NIR_ASPIREIR2105280141-video-index0"

CHECKS = [
    ("hwaccels", "ffmpeg -hide_banner -hwaccels 2>&1"),
    ("rkmpp-testsrc",  # 合成源，隔离 v4l2
     "ffmpeg -hide_banner -loglevel error -f lavfi -i testsrc=size=1024x768:rate=30 -t 3 -vf format=nv12 -c:v h264_rkmpp -b:v 2M -an -y /tmp/_r1.mp4 2>&1 | tail -3; "
     "ffprobe -v error -select_streams v:0 -count_frames -show_entries stream=nb_read_frames -i /tmp/_r1.mp4 2>&1 | tail -2; ls -la /tmp/_r1.mp4 2>&1"),
    ("rkmpp-v4l2-yuv420p",  # v4l2 源，先转 yuv420p 再 nv12
     "ffmpeg -hide_banner -loglevel error -f v4l2 -input_format mjpeg -video_size 1024x768 -framerate 30 -i " + RGB +
     " -vf format=yuv420p,format=nv12 -t 3 -c:v h264_rkmpp -b:v 2M -g 30 -bf 0 -an -y /tmp/_r2.mp4 2>&1 | tail -3; "
     "ffprobe -v error -select_streams v:0 -count_frames -show_entries stream=nb_read_frames -i /tmp/_r2.mp4 2>&1 | tail -2; ls -la /tmp/_r2.mp4 2>&1"),
    ("rkmpp-v4l2-scale",  # 走 scale 滤镜路径
     "ffmpeg -hide_banner -loglevel error -f v4l2 -input_format mjpeg -video_size 1024x768 -framerate 30 -i " + RGB +
     " -vf scale=1024:768:flags=bilinear,format=nv12 -t 3 -c:v h264_rkmpp -b:v 2M -g 30 -bf 0 -an -y /tmp/_r3.mp4 2>&1 | tail -3; "
     "ffprobe -v error -select_streams v:0 -count_frames -show_entries stream=nb_read_frames -i /tmp/_r3.mp4 2>&1 | tail -2; ls -la /tmp/_r3.mp4 2>&1"),
    ("v4l2m2m-h264",  # v4l2m2m 硬编是否可用（无设备节点预期失败）
     "ffmpeg -hide_banner -loglevel error -f lavfi -i testsrc=size=1024x768:rate=30 -t 2 -c:v h264_v4l2m2m -an -y /tmp/_r4.mp4 2>&1 | tail -2; ls -la /tmp/_r4.mp4 2>&1"),
    ("draw-latency",  # 单帧画框+drawtext 耗时（100 帧平均）
     "python3 - <<'EOF'\n"
     "import subprocess, time\n"
     "cmd=['ffmpeg','-hide_banner','-loglevel','error','-f','lavfi','-i','testsrc=size=1024x768:rate=30','-frames:v','100','-vf',\"drawbox=x=200:y=150:w=350:h=450:color=red:t=4,drawtext=text='person 0.92':x=200:y=110:fontsize=28:fontcolor=yellow:box=1:boxcolor=black@0.5','-f','null','-']\n"
     "t0=time.time()\n"
     "subprocess.run(cmd,check=True)\n"
     "dt=time.time()-t0\n"
     "print(f'100frames={dt:.3f}s per_frame={dt/100*1000:.2f}ms')\n"
     "EOF"),
]

# 双路全链路 + 正确 CPU 采样：后台跑 ffmpeg，用 top -bn2 取瞬时值，同时采样 /proc/stat
DUAL_LOAD2 = (
    "rm -f /tmp/_e1.mp4 /tmp/_e2.mp4; "
    "ffmpeg -hide_banner -loglevel error -threads 2 -f v4l2 -input_format mjpeg -video_size 1024x768 -framerate 30 -i {rgb} "
    "-vf \"drawbox=x=200:y=150:w=350:h=450:color=red:t=4,drawtext=text='person 0.92':x=200:y=110:fontsize=28:fontcolor=yellow:box=1:boxcolor=black@0.5\" "
    "-t 30 -c:v libx264 -preset ultrafast -tune zerolatency -b:v 2M -an -y /tmp/_e1.mp4 2>/dev/null & P1=$!; "
    "ffmpeg -hide_banner -loglevel error -threads 2 -f v4l2 -input_format mjpeg -video_size 1024x768 -framerate 30 -i {nir} "
    "-vf \"drawbox=x=200:y=150:w=350:h=450:color=red:t=4,drawtext=text='person 0.92':x=200:y=110:fontsize=28:fontcolor=yellow:box=1:boxcolor=black@0.5\" "
    "-t 30 -c:v libx264 -preset ultrafast -tune zerolatency -b:v 2M -an -y /tmp/_e2.mp4 2>/dev/null & P2=$!; "
    "sleep 10; "
    "grep 'cpu ' /proc/stat > /tmp/_s1; sleep 5; grep 'cpu ' /proc/stat > /tmp/_s2; "
    "python3 -c \"\n"
    "a=[int(x) for x in open('/tmp/_s1').read().split()[1:9]]\n"
    "b=[int(x) for x in open('/tmp/_s2').read().split()[1:9]]\n"
    "d=[y-x for x,y in zip(a,b)]\n"
    "tot=sum(d); busy=tot-d[3]\n"
    "print('cpu_busy_percent=%.1f (5s window, all 6 cores aggregate)'.format(busy*100.0/tot))\n"
    "for n in ['user','nice','system','idle','iowait','irq','softirq','steal']:\n"
    "    print(' ',n,'%.1f%%'%(d[['user','nice','system','idle','iowait','irq','softirq','steal'].index(n)]*100.0/tot))\n"
    "\"; "
    "free -m | head -2; cat /sys/class/thermal/thermal_zone0/temp /sys/class/thermal/thermal_zone1/temp; "
    "wait $P1; R1=$?; wait $P2; R2=$?; echo R1=$R1 R2=$R2; "
    "ffprobe -v error -select_streams v:0 -count_frames -show_entries stream=nb_read_frames -i /tmp/_e1.mp4 2>&1 | tail -2; "
    "ffprobe -v error -select_streams v:0 -count_frames -show_entries stream=nb_read_frames -i /tmp/_e2.mp4 2>&1 | tail -2"
).format(rgb=RGB, nir=NIR)


def main():
    d = get_device()
    try:
        for tag, cmd in CHECKS:
            t0 = time.time()
            code, out, err = d.run(cmd, timeout=120)
            print(f"[{tag}] (exit={code}, {time.time()-t0:.1f}s)")
            print((out or err or "").strip()[-1500:])
            print("-" * 60)

        print("[dual-load-30s-v2] 双路全链路 + /proc/stat 5s 窗口 CPU 采样")
        t0 = time.time()
        code, out, err = d.run(DUAL_LOAD2, timeout=180)
        print(f"elapsed={time.time()-t0:.1f}s exit={code}")
        print((out or "")[-2200:])
        if err:
            print("STDERR:", err[-500:])
        d.run("rm -f /tmp/_r1.mp4 /tmp/_r2.mp4 /tmp/_r3.mp4 /tmp/_r4.mp4 /tmp/_e1.mp4 /tmp/_e2.mp4 /tmp/_s1 /tmp/_s2; echo CLEANED", timeout=15)
    finally:
        d.close()


if __name__ == "__main__":
    main()
