#!/usr/bin/env python
"""第三轮：确认 NPU 设备树、sudo、USB 速度、双路并发采集实测、dmesg USB 错误。"""
import time
from ssh_helper import get_device

RGB = "/dev/v4l/by-id/usb-C-ASPIRE_EP17WD_RGB_ASPIRE2105280141-video-index0"
NIR = "/dev/v4l/by-id/usb-C-ASPIRE_EP17LM_NIR_ASPIREIR2105280141-video-index0"

CHECKS = [
    ("dt-top", "ls /proc/device-tree/ | head -80"),
    ("dt-npu-addr", "ls /proc/device-tree/ | grep -E '^ff[0-9a-f]{5}' ; echo '---'; ls /proc/device-tree/ | grep -cE '.'"),
    ("sudo-nopass", "sudo -n true 2>&1 && echo SUDO_NOPASS_OK || echo SUDO_NEEDS_PASSWORD"),
    ("rknn-wide-search", "find /home/firefly /opt /usr/local /userdata /root -xdev -iname '*rknn*' 2>/dev/null | head -20; echo DONE"),
    ("userdata-webapp", "ls /userdata/webApp/ 2>/dev/null | head -20"),
    ("usb-speeds", "for d in /sys/bus/usb/devices/usb*; do dev=$(basename $d); [ -f $d/speed ] && echo \"$dev: $(cat $d/product 2>/dev/null) speed=$(cat $d/speed)\"; done 2>/dev/null; echo '---children---'; for d in /sys/bus/usb/devices/*/*; do [ -f $d/speed ] && echo \"$(basename $(dirname $d))/$(basename $d): $(cat $d/product 2>/dev/null) speed=$(cat $d/speed)\"; done 2>/dev/null"),
    ("dmesg-access", "dmesg 2>&1 | tail -3"),
    ("apt-archive-check", "timeout 20 bash -c 'exec 3<>/dev/tcp/old-releases.ubuntu.com/80' 2>&1 && echo OLD_RELEASES_REACHABLE || echo OLD_RELEASES_UNREACHABLE; timeout 20 bash -c 'exec 3<>/dev/tcp/mirrors.aliyun.com/80' 2>&1 && echo ALIYUN_REACHABLE || echo ALIYUN_UNREACHABLE"),
    ("disk-write-test", "dd if=/dev/zero of=/userdata/_petrel_wtest bs=1M count=64 conv=fdatasync 2>&1 | tail -1; rm -f /userdata/_petrel_wtest"),
    ("mem-cma", "grep -iE 'cma|reserved' /proc/meminfo | head; cat /proc/iomem 2>/dev/null | grep -iE 'npu|reserved' | head -8"),
]

DUAL_CAM_TEST = (
    "set -x; "
    "rm -f /tmp/_rgb_test.mp4 /tmp/_nir_test.mp4; "
    "timeout 60 ffmpeg -hide_banner -loglevel warning -f v4l2 -input_format mjpeg -video_size 1024x768 -framerate 30 -i {rgb} "
    "-t 40 -c:v libx264 -preset ultrafast -tune zerolatency -an -y /tmp/_rgb_test.mp4 2>/tmp/_rgb_ff.log & "
    "P1=$!; "
    "timeout 60 ffmpeg -hide_banner -loglevel warning -f v4l2 -input_format mjpeg -video_size 1024x768 -framerate 30 -i {nir} "
    "-t 40 -c:v libx264 -preset ultrafast -tune zerolatency -an -y /tmp/_nir_test.mp4 2>/tmp/_nir_ff.log & "
    "P2=$!; "
    "wait $P1; R1=$?; wait $P2; R2=$?; "
    "echo RGB_EXIT=$R1 NIR_EXIT=$R2; "
    "echo '=== RGB stats ==='; ffprobe -hide_banner -select_streams v:0 -show_entries stream=nb_read_frames,avg_frame_rate,duration -count_frames -i /tmp/_rgb_test.mp4 2>/dev/null; "
    "echo '=== NIR stats ==='; ffprobe -hide_banner -select_streams v:0 -show_entries stream=nb_read_frames,avg_frame_rate,duration -count_frames -i /tmp/_nir_test.mp4 2>/dev/null; "
    "echo '=== RGB ff log tail ==='; tail -6 /tmp/_rgb_ff.log; "
    "echo '=== NIR ff log tail ==='; tail -6 /tmp/_nir_ff.log; "
    "echo '=== CPU during next run ==='"
).format(rgb=RGB, nir=NIR)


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

        # 双路并发采集实测：40 秒
        print("[dual-cam-40s] starting 40s concurrent capture RGB+NIR @1024x768 MJPG30 -> libx264")
        t0 = time.time()
        code, out, err = d.run(DUAL_CAM_TEST, timeout=150)
        print(f"elapsed_local={time.time()-t0:.1f}s exit={code}")
        print((out or "")[-4000:])
        if err:
            print("STDERR:", err[-1500:])
        print("-" * 60)

        # 并发后的 USB/dmesg 错误
        code, out, err = d.run(
            "dmesg 2>/dev/null | tail -25 | grep -iE 'usb|uvc|xhci|ehci|reset|error' || dmesg 2>/dev/null | tail -10",
            timeout=30,
        )
        print("[dmesg-after-capture]")
        print((out or err or "").strip() or "(empty / no access)")
        print("-" * 60)
        code, out, err = d.run("rm -f /tmp/_rgb_test.mp4 /tmp/_nir_test.mp4 /tmp/_rgb_ff.log /tmp/_nir_ff.log; echo CLEANED", timeout=15)
        print(out.strip())
    finally:
        d.close()


if __name__ == "__main__":
    main()
