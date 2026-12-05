#!/usr/bin/env python3
"""在 RK3399Pro 设备上运行 RGA/MPP 能力诊断（rga_diag.c）。

用法: python3 run_rga_diag.py [nframes]
"""
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ssh_helper import get_device  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
rga_poc = os.path.join(HERE, "rga_poc")
SRC = os.path.join(rga_poc, "rga_diag.c")
ART = os.path.join(rga_poc, "artifacts")
REMOTE_DIR = "/tmp/rga_diag"


def main():
    nframes = sys.argv[1] if len(sys.argv) > 1 else "30"
    os.makedirs(ART, exist_ok=True)
    d = get_device()
    try:
        # 环境快照
        for tag, cmd in [
            ("swiotlb", "grep -o 'swiotlb=[0-9a-z]*' /proc/cmdline; "
                        "ls /sys/kernel/swiotlb/ 2>/dev/null; cat /sys/kernel/swiotlb/pool_size 2>/dev/null"),
            ("rga-dt", "cat /proc/device-tree/rga@ff680000/compatible | tr '\\0' ' '; echo; "
                       "ls /proc/device-tree/rga@ff680000/ | tr '\\n' ' '; echo"),
            ("uptime", "cat /proc/uptime | awk '{printf \"%.0f s (%.1f h)\\n\", $1, $1/3600}'"),
        ]:
            code, out, err = d.run(cmd, timeout=20)
            print(f"[{tag}] (exit={code})")
            print((out or err).strip()[:600])
            print("-" * 60)

        d.run(f"mkdir -p {REMOTE_DIR}", timeout=15)
        d.put(SRC, f"{REMOTE_DIR}/rga_diag.c")
        code, out, err = d.run(
            f"cd {REMOTE_DIR} && gcc -O2 -o rga_diag rga_diag.c "
            f"-I/usr/include/rga -I/usr/include/rockchip -lrga -lrockchip_mpp 2>&1; echo BUILD_EXIT=$?",
            timeout=120,
        )
        print("[build]", (out or err).strip()[:1500])

        code, out, err = d.run(f"cd {REMOTE_DIR} && timeout 120 ./rga_diag {nframes} 2>&1", timeout=180)
        print(f"[diag] exit={code}")
        print(out or "(no stdout)")
        if err:
            print("STDERR:", err[:1500])

        # 拉回诊断码流
        for remote, name in [("/tmp/_diag.264", "diag.264")]:
            p = os.path.join(ART, name)
            try:
                d.get(remote, p)
                print(f"  saved {p} ({os.path.getsize(p)} bytes)")
            except Exception as e:
                print(f"  skip {remote}: {e}")
    finally:
        d.close()


if __name__ == "__main__":
    main()
