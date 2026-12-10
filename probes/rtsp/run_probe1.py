#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""probe1 编译+运行+验证（密码认证，凭据走 scripts/hwprobe/ssh_helper）。

用法: python3 probes/rtsp/run_probe1.py
产物: 设备 /tmp/petrel-probe1/out.h264
退出: probe1 进程 _exit(0)=PASS / _exit(8)=FAIL（跳过 MPP 1.4.0 已知损坏的
      析构路径，见 probe1.c 末尾注释与 docs/RTSP_PROBE_RESULTS.md §5）。
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "scripts", "hwprobe"))
from ssh_helper import get_device  # noqa: E402

SRC = os.path.join(HERE, "probe1.c")


def show(d, label, cmd, timeout=150):
    code, out, err = d.run(cmd, timeout=timeout)
    print("\n===== %s (rc=%d) =====" % (label, code))
    if out:
        print(out)
    if err and "sudo:" not in err and "Rga built" not in err:
        print("ERR:", err[:1200])
    return code, out, err


def main():
    d = get_device()
    try:
        d.put(SRC, "/tmp/petrel-probe1.c")
        show(d, "建目录+落源码(校验md5)",
             "mkdir -p /tmp/petrel-probe1 && cp /tmp/petrel-probe1.c /tmp/petrel-probe1/probe1.c "
             "&& wc -l /tmp/petrel-probe1/probe1.c && md5sum /tmp/petrel-probe1/probe1.c")
        show(d, "编译",
             "cd /tmp/petrel-probe1 && gcc -Wall -O2 probe1.c -o probe1 "
             "-I/usr/include/rga -I/usr/include/rockchip "
             "-L/usr/lib/aarch64-linux-gnu -lrockchip_mpp -lrga -lpthread -lm 2>&1 "
             "&& echo COMPILE_OK && ls -l probe1")
        show(d, "运行 probe1 (300 帧)",
             "cd /tmp/petrel-probe1 && timeout 120 ./probe1 /tmp/petrel-probe1/out.h264 300 2>&1")
        show(d, "ffprobe 码流",
             "ffprobe -v error -show_streams -show_format /tmp/petrel-probe1/out.h264 2>&1 | "
             "grep -E 'codec_name|width=|height=|profile=|pix_fmt=|r_frame_rate|bit_rate|duration=|nb_frames' ; "
             "ls -l /tmp/petrel-probe1/out.h264")
        # 解码验证用 ffmpeg 自带软解（-c:v h264），避免 MPP 硬解析构 abort 干扰
        show(d, "ffmpeg 全解码验证",
             "cd /tmp/petrel-probe1 && ffmpeg -v error -c:v h264 -i out.h264 -f null - "
             "2>&1 | head -20; echo DECODE_DONE")
    finally:
        d.close()


if __name__ == "__main__":
    main()
