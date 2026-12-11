#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Probe-2 部署 + 启动（带重试）。"""
import os, sys, time
sys.path.insert(0, "/mnt/D/repositories/tools/petrel/scripts/hwprobe")
from ssh_helper import get_device

SRC = os.path.join(os.path.dirname(os.path.abspath(__file__)), "probe2.c")

def robust(d, label, cmd, timeout=120, tries=3):
    for i in range(tries):
        try:
            code, o, e = d.run(cmd, timeout=timeout)
            if code is not None:
                print("[%s] rc=%d\n%s" % (label, code, (o + e).strip()[:800]))
                return code, o, e
        except Exception as ex:
            print("[%s] try%d exc: %s" % (label, i, ex))
        time.sleep(2)
    raise RuntimeError("step %s failed after %d tries" % (label, tries))

def main():
    d = get_device()
    try:
        robust(d, "prep",
               # -x 按进程名精确匹配（comm=probe2），不碰 pkill 自身 shell
               "mkdir -p /tmp/petrel-probe2; pkill -x probe2 2>/dev/null; "
               "sleep 0.3; echo prepped", timeout=30)
        # 上传（重试）
        for i in range(3):
            try:
                d.put(SRC, "/tmp/petrel-probe2/probe2.c")
                print("upload ok")
                break
            except Exception as ex:
                print("upload try%d exc: %s" % (i, ex))
                time.sleep(2)
                d.close()
                d = get_device()
        robust(d, "compile",
               "cd /tmp/petrel-probe2 && md5sum probe2.c && "
               "gcc -Wall -O2 probe2.c -o probe2 -lpthread 2>&1 && echo COMPILE_OK")
        robust(d, "start",
               "cd /tmp/petrel-probe2 && "
               "setsid ./probe2 /tmp/petrel-probe1/out.h264 8554 "
               "< /dev/null > probe2.log 2>&1 & sleep 1; "
               "echo procs=$(pgrep -x probe2 | wc -l); "
               "ss -ltn | grep 8554; head -8 probe2.log", timeout=30)
    finally:
        d.close()

if __name__ == "__main__":
    main()
