#!/usr/bin/env python3
"""RGA 硬件画框"可行性证据"（安全尺寸 320x240，mmuFlag=1，绝不触发内核挂死）。

回答 Petrel P3 前置问题 Q1：RGA color fill 能否在 NV12 上画矩形？
  - 默认路径（mmuFlag=0）: 驱动 DMA 映射失败，静默不写像素（见 rga_diag.c/2/3 证据）
  - mmuFlag=1 路径: 走 swiotlb bounce，小尺寸可真实写像素（本脚本证据）

用法: python3 run_rga_evidence.py
产物: 设备 /tmp/rga_ev/evidence.ppm -> 本地 rga_poc/artifacts/rga_fill_evidence_320x240.ppm

注意: 本板 swiotlb=1MB 池，mmuFlag=1 下缓冲 >~640x480 NV12 有挂死内核风险
（1024x768 实测曾触发 watchdog 重启，见 rga_diag4.c 警告），故证据尺寸固定 320x240。
"""
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ssh_helper import get_device  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
rga_poc = os.path.join(HERE, "rga_poc")
SRC = os.path.join(rga_poc, "rga_fill_evidence.c")
ART = os.path.join(rga_poc, "artifacts")
REMOTE_DIR = "/tmp/rga_ev"
OUT_LOCAL = os.path.join(ART, "rga_fill_evidence_320x240.ppm")


def main():
    os.makedirs(ART, exist_ok=True)
    d = get_device()
    try:
        d.run(f"mkdir -p {REMOTE_DIR}", timeout=15)
        d.put(SRC, f"{REMOTE_DIR}/rga_fill_evidence.c")
        code, out, err = d.run(
            f"cd {REMOTE_DIR} && gcc -O2 -o rga_fill_evidence rga_fill_evidence.c "
            f"-I/usr/include/rga -lrga 2>&1; echo BUILD=$?",
            timeout=120,
        )
        print("[build]", (out or err).strip())

        t0 = time.time()
        code, out, err = d.run(
            f"cd {REMOTE_DIR} && timeout 60 ./rga_fill_evidence {REMOTE_DIR}/evidence.ppm 2>&1; echo EXIT=$?",
            timeout=90,
        )
        print(f"[run] wall={time.time() - t0:.1f}s exit={code}")
        print(out or "(no stdout)")
        if err and err.strip():
            print("STDERR:", err[-800:])

        try:
            d.get(f"{REMOTE_DIR}/evidence.ppm", OUT_LOCAL)
            print(f"[saved] {OUT_LOCAL} ({os.path.getsize(OUT_LOCAL)} bytes)")
        except Exception as e:
            print(f"[skip] 拉回 PPM 失败: {e}")
    finally:
        d.close()


if __name__ == "__main__":
    main()
