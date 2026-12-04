#!/usr/bin/env python
"""第一轮广度探测：系统、CPU、内存、内核、NPU、Python、FFmpeg、磁盘、网络。

只做只读检查，不修改设备任何内容。
输出带 [TAG] 前缀，便于解析与归档。
"""
from ssh_helper import get_device

CHECKS = [
    ("os-release", "cat /etc/os-release 2>/dev/null | grep -E 'PRETTY|VERSION_ID|ID_LIKE'"),
    ("uname", "uname -a"),
    ("kernel-uptime", "uptime; echo; cat /proc/uptime"),
    ("cpu-model", "cat /proc/cpuinfo | grep -E 'model name|Hardware|Processor|BogoMIPS' | head"),
    ("cpu-count", "nproc"),
    ("cpu-freq", "cat /sys/devices/system/cpu/cpu*/cpufreq/scaling_cur_freq 2>/dev/null | sort -u | head"),
    ("mem-total", "free -m"),
    ("meminfo-frag", "grep -E 'MemTotal|MemFree|MemAvailable|SwapTotal|SwapFree|CmaTotal|CmaFree' /proc/meminfo"),
    ("big-little", "cat /sys/devices/system/cpu/cpu*/cpufreq/cpuinfo_max_freq 2>/dev/null | sort -u"),
    ("npu-dev", "ls -la /dev/rknpu* 2>&1; echo '---'; lsmod 2>/dev/null | grep -iE 'rknpu|rockchip|rk3399' "),
    ("rknpu-driver", "cat /sys/module/rknpu/version 2>/dev/null; modinfo rknpu 2>/dev/null | head -8; echo '---'; ls /usr/lib/ | grep -i rknpu 2>/dev/null; find / -iname '*rknpu*' 2>/dev/null | head -20"),
    ("python3", "which python3; python3 --version 2>&1; ls /usr/bin/python* 2>/dev/null"),
    ("python-pkgs", "python3 -c 'import rknnlite, sys; print(\"rknnlite\", rknnlite.__version__)' 2>&1; python3 -m pip list 2>/dev/null | grep -iE 'rknn|numpy|opencv|torch|scipy|pillow' "),
    ("ffmpeg-which", "which ffmpeg ffprobe 2>&1; ffmpeg -version 2>/dev/null | head -3"),
    ("ffmpeg-codecs", "ffmpeg -hide_banner -codecs 2>/dev/null | grep -iE 'rkmpp|rkmpp|hevc|h265|h264|mjpeg|v4l2' | head -30"),
    ("ffmpeg-devices", "ffmpeg -hide_banner -devices 2>/dev/null | grep -iE 'v4l|v4l2|dmabuf'"),
    ("ffmpeg-rkmpp", "ffmpeg -hide_banner -encoders 2>/dev/null | grep -iE 'rkmpp|mpp|vaapi' "),
    ("ffmpeg-decoder", "ffmpeg -hide_banner -decoders 2>/dev/null | grep -iE 'mjpeg|hevc|h264' "),
    ("v4l2-tools", "which v4l2-ctl 2>&1; v4l2-ctl --version 2>&1 | head -1"),
    ("video-devs", "ls -la /dev/video* 2>&1; echo '---by-id---'; ls -la /dev/v4l/by-id/ 2>&1"),
    ("usb-tree", "lsusb 2>&1 | head -30"),
    ("usb-tree-detailed", "lsusb -t 2>&1 | head -40"),
    ("disk-fs", "df -h 2>/dev/null | grep -vE 'tmpfs|shm|udev'"),
    ("disk-model", "lsblk -o NAME,SIZE,TYPE,FSTYPE,MOUNTPOINT 2>/dev/null"),
    ("blkdev", "cat /proc/partitions 2>/dev/null"),
    ("net-if", "ip -br addr 2>/dev/null || ifconfig -a 2>/dev/null | grep -E 'inet|^[a-z]'"),
    ("net-route", "ip route 2>/dev/null; echo '---'; cat /etc/resolv.conf 2>/dev/null | grep -v '^#'"),
    ("soc-id", "cat /proc/device-tree/model 2>/dev/null; echo; cat /sys/devices/soc0/modalias 2>/dev/null"),
    ("dmi", "cat /sys/class/dmi/id/product_name 2>/dev/null; echo; cat /sys/class/dmi/id/sys_vendor 2>/dev/null"),
    ("temp", "cat /sys/class/thermal/thermal_zone*/temp 2>/dev/null | head; for z in /sys/class/thermal/thermal_zone*; do echo \"$z: $(cat $z/type 2>/dev/null) $(cat $z/temp 2>/dev/null)\"; done 2>/dev/null"),
    ("smb-tools", "which smbclient mount.cifs cifs-utils 2>&1; dpkg -l 2>/dev/null | grep -iE 'cifs|smb' | head"),
    ("arch-os", "dpkg --print-architecture 2>/dev/null; cat /etc/debian_version 2>/dev/null"),
    ("pkg-mgr", "which apt apt-get dpkg pip pip3 2>&1 | tr '\n' ' '; echo"),
    ("npu-lib", "find / -iname 'librknnrt*' 2>/dev/null | head; find / -iname 'librknpu*' 2>/dev/null | head; find / -iname 'rknn_*' 2>/dev/null | head"),
    ("rockchip-mpp", "find / -iname 'librockchip_mpp*' 2>/dev/null | head; ldconfig -p 2>/dev/null | grep -iE 'rknn|mpp|rkmpp|rkcif' | head -20"),
    ("user-shell", "whoami; id; echo HOME=$HOME"),
    ("conda", "which conda 2>&1; ls /opt/conda 2>&1 | head -3; ls ~/anaconda3 2>&1 | head -3"),
]


def main():
    d = get_device()
    try:
        for tag, cmd in CHECKS:
            try:
                code, out, err = d.run(cmd, timeout=90)
                body = (out or "").strip()
                if not body and err:
                    body = (err or "").strip()
                print(f"[{tag}] (exit={code})")
                print(body if body else "(empty)")
                print("-" * 60)
            except Exception as e:
                print(f"[{tag}] ERROR: {e}")
                print("-" * 60)
    finally:
        d.close()


if __name__ == "__main__":
    main()
