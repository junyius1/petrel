#!/usr/bin/env python
"""第二轮深入探测：NPU 设备树/驱动模块、摄像头能力、NAS 连通性、CIFS 工具、apt 可用性。"""
from ssh_helper import get_device

RGB = "/dev/v4l/by-id/usb-C-ASPIRE_EP17WD_RGB_ASPIRE2105280141-video-index0"
NIR = "/dev/v4l/by-id/usb-C-ASPIRE_EP17LM_NIR_ASPIREIR2105280141-video-index0"

CHECKS = [
    ("soc-compat", "tr '\\0' ' ' < /proc/device-tree/compatible; echo; tr '\\0' ' ' < /proc/device-tree/model; echo"),
    ("npu-dt", "ls /proc/device-tree/ | grep -iE 'npu|ai'; for f in /proc/device-tree/*npu* /proc/device-tree/*rkai*; do echo \"== $f\"; ls $f 2>/dev/null; tr '\\0' ' ' < $f/compatible 2>/dev/null; echo; tr '\\0' ' ' < $f/status 2>/dev/null; echo; done"),
    ("npu-class", "ls -la /sys/class/rknpu 2>&1; ls -la /sys/class/devfreq/ 2>&1"),
    ("npu-kmod-search", "uname -r; ls /lib/modules/$(uname -r)/ 2>&1; find /lib/modules -iname '*npu*' 2>/dev/null; echo '---ko-search---'; find / -xdev -name '*.ko' 2>/dev/null | grep -iE 'npu|rkai|rk3399' | head; echo '---boot---'; ls -la /boot/ 2>&1"),
    ("npu-modprobe-try", "modprobe rknpu 2>&1; modprobe rknpu2 2>&1; lsmod 2>/dev/null | grep -iE 'npu' ; echo DONE"),
    ("rga-dev", "ls -la /dev/rga* 2>&1; echo '---librga---'; find /usr -xdev -iname 'librga*' 2>/dev/null | head; echo '---rga-usr---'; find /usr -xdev -iname '*rga*' 2>/dev/null | grep -viE 'storage|argan' | head"),
    ("dri-gpu", "ls -la /dev/dri/ 2>&1"),
    ("cpu-cores", "cat /proc/cpuinfo | grep -E 'processor|model name' | head -14"),
    ("cam-rgb-info", "v4l2-ctl -d " + RGB + " --info 2>&1 | head -25"),
    ("cam-rgb-formats", "v4l2-ctl -d " + RGB + " --list-formats-ext 2>&1"),
    ("cam-nir-info", "v4l2-ctl -d " + NIR + " --info 2>&1 | head -25"),
    ("cam-nir-formats", "v4l2-ctl -d " + NIR + " --list-formats-ext 2>&1"),
    ("nas-ping", "ping -c 3 -W 2 192.168.0.110 2>&1"),
    ("nas-445", "timeout 6 bash -c 'exec 3<>/dev/tcp/192.168.0.110/445' 2>&1 && echo PORT445_OPEN || echo PORT445_CLOSED_OR_TIMEOUT"),
    ("cifs-status", "ls -la /sbin/mount.cifs /usr/sbin/mount.cifs 2>&1; which smbclient 2>&1; dpkg -l 2>/dev/null | grep -E '^ii' | grep -icE 'cifs'"),
    ("apt-sources", "grep -rhE '^deb ' /etc/apt/sources.list /etc/apt/sources.list.d/ 2>/dev/null | head -10"),
    ("apt-update-dry", "timeout 60 apt-get update 2>&1 | tail -5"),
    ("pip-status", "python3 -m pip --version 2>&1; echo '---dist-pkgs---'; ls /usr/lib/python3/dist-packages/ 2>/dev/null | head -25"),
    ("mmc-speed", "cat /sys/block/mmcblk1/device/mmc_bus_freq 2>/dev/null; cat /sys/block/mmcblk1/device/iosched 2>/dev/null; hdparm -t /dev/mmcblk1p8 2>&1 | tail -2"),
    ("procs-running", "ps aux 2>/dev/null | grep -iE 'ffmpeg|nvr|shinobi|rknn' | grep -v grep; echo DONE"),
    ("home-contents", "ls -la /home/firefly/ 2>&1 | head -30"),
    ("userdata-contents", "ls -la /userdata/ 2>&1 | head -30"),
    ("kernel-config", "zcat /proc/config.gz 2>/dev/null | grep -iE 'RKNPU|ROCKCHIP_MPP|DMA_HEAPI' | head; echo '---config-file---'; ls /boot/*config* 2>&1"),
    ("ldconfig-rga-rknn", "ldconfig -p 2>/dev/null | grep -iE 'rga|rknn|mpp' | head -15"),
    ("firmware-npu", "find /lib/firmware -xdev -iname '*npu*' 2>/dev/null | head; find /lib/firmware -xdev -iname '*rkai*' 2>/dev/null | head"),
]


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
    finally:
        d.close()


if __name__ == "__main__":
    main()
