#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P9 持久化部署 — 设备端 /opt/petrel（一次性执行，每步幂等可重入）。

从 /tmp/petrel-build 事故恢复：部署到 overlay 持久盘 /opt/petrel，
6 个 systemd unit enable + start。SSH 间歇无响应 -> 每步 retry + 长超时。

用法: python3 scripts/hwprobe/p9_deploy.py
"""
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ssh_helper import get_device  # noqa: E402

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
MODEL = "/mnt/D/tmp/rknn-pkg/yolov5n_640x480.rknn"
CREDS = os.path.join(ROOT, "credentials.local.yaml")
UNITS = ["petrel-ntfy", "petrel-pipe-rgb", "petrel-pipe-nir",
         "petrel-detector-rgb", "petrel-detector-nir", "petrel-ctrl"]


def robust(d, cmd, timeout=120, tries=4, label="", expect=None):
    last = None
    for i in range(tries):
        try:
            code, out, err = d.run(cmd, timeout=timeout)
            last = (code, out, err)
            if expect is None or expect(out, code):
                return code, out, err
        except Exception as e:
            last = (None, "", repr(e))
            print("  [%s] try%d exc: %s" % (label, i, e))
        time.sleep(4)
    print("  [%s] FAILED after %d tries: %s" % (label, tries, last))
    return last


def step(d, label, cmd, timeout=180, expect=None):
    print("\n==> %s" % label)
    code, out, err = robust(d, cmd, timeout=timeout, label=label, expect=expect)
    if out and out.strip():
        print("  out: %s" % out.strip()[:600].replace("\n", "\n        "))
    if err and err.strip() and "sudo:" not in err:
        print("  err: %s" % err.strip()[:300].replace("\n", "\n        "))
    return code, out, err


def main():
    # 主机侧：打 tar（源码 + soak 工具）
    tarball = "/tmp/petrel-src-p9.tar.gz"
    items = "common src config deploy/systemd scripts/soak/supervisor.py scripts/soak/sampler.py"
    subprocess.check_call(
        "cd %s && tar czf %s %s" % (ROOT, tarball, items), shell=True)
    print("tarball: %s (%d bytes)" % (tarball, os.path.getsize(tarball)))

    d = get_device()
    try:
        # ---------------- [1] 目录树（root 建，归还 firefly） ----------------
        step(d, "[1] 目录树",
             "sudo -n mkdir -p /opt/petrel/{bin,models,config,common,"
             "src/detector,src/ctrl,src/common,data/recordings,data/state,data/logs} "
             "&& sudo -n chown -R firefly:firefly /opt/petrel && sudo -n chmod 755 /opt/petrel "
             "&& ls -ld /opt/petrel",
             expect=lambda o, c: "/opt/petrel" in o)

        # ---------------- [2] 源码 tar 流 ----------------
        d.put(tarball, "/tmp/petrel-deploy.tar.gz")
        step(d, "[2] 源码落位",
             "rm -rf /tmp/petrel-deploy-src && mkdir -p /tmp/petrel-deploy-src "
             "&& tar xzf /tmp/petrel-deploy.tar.gz -C /tmp/petrel-deploy-src "
             "&& S=/tmp/petrel-deploy-src && I=/opt/petrel "
             "&& rm -rf $I/common $I/src/detector $I/src/ctrl $I/src/common "
             "&& cp -r $S/common $I/common "
             "&& cp -r $S/src/detector $I/src/detector "
             "&& cp -r $S/src/ctrl $I/src/ctrl "
             "&& cp -r $S/src/common $I/src/common "
             "&& cp $S/scripts/soak/supervisor.py $S/scripts/soak/sampler.py $I/ "
             "&& cp $S/scripts/soak/config/det_cfg.yaml $S/scripts/soak/config/test_cfg_640.yaml $I/ "
             "&& cp $S/config/config.example.yaml $I/config/ "
             "&& find $I -name '__pycache__' -type d -exec rm -rf {} + 2>/dev/null; "
             "ls $I/src/detector/live.py $I/src/ctrl/main.py $I/det_cfg.yaml && md5sum $I/src/detector/live.py",
             expect=lambda o, c: "live.py" in o and "main.py" in o)

        # ---------------- [3] 模型 + 凭据 ----------------
        d.put(MODEL, "/opt/petrel/models/yolov5n_640x480.rknn")
        d.put(CREDS, "/opt/petrel/credentials.local.yaml")
        step(d, "[3] 模型/凭据权限",
             "chmod 600 /opt/petrel/credentials.local.yaml "
             "&& ls -l /opt/petrel/models/yolov5n_640x480.rknn /opt/petrel/credentials.local.yaml "
             "&& md5sum /opt/petrel/models/yolov5n_640x480.rknn",
             expect=lambda o, c: "-rw-------" in o)

        # ---------------- [4] config.local.yaml（example + soak 运行值补丁）
        step(d, "[4] config.local.yaml",
             "I=/opt/petrel; "
             "if [ ! -f $I/config/config.local.yaml ]; then "
             "  cp $I/config/config.example.yaml $I/config/config.local.yaml; fi; "
             "sed -i 's/^    live_mirror_enabled: false/    live_mirror_enabled: true/' $I/config/config.local.yaml; "
             "sed -i 's/^    verify_readback: true/    verify_readback: false/' $I/config/config.local.yaml; "
             "chown firefly:firefly $I/config/config.local.yaml; "
             "grep -E 'live_mirror_enabled|verify_readback|backlog_alert|data_dir|recording' $I/config/config.local.yaml "
             "| grep -v '^#' | head -8",
             expect=lambda o, c: "live_mirror_enabled: true" in o
             and "verify_readback: false" in o
             and "backlog_alert: 5" in o)

        # ---------------- [5] 构建 petrel-pipe（设备端 cmake） ----------------
        step(d, "[5] 构建 petrel-pipe",
             "rm -rf /tmp/petrel-cbuild && mkdir -p /tmp/petrel-cbuild "
             "&& cp -r /tmp/petrel-deploy-src/src/pipe /tmp/petrel-cbuild/pipe "
             "&& cp -r /tmp/petrel-deploy-src/common /tmp/petrel-cbuild/common "
             "&& cd /tmp/petrel-cbuild && mkdir -p build && cd build "
             "&& cmake ../pipe -DCMAKE_BUILD_TYPE=Release 2>&1 | tail -3 "
             "&& make -j2 2>&1 | tail -5 "
             "&& ls -l petrel-pipe",
             timeout=600,
             expect=lambda o, c: "petrel-pipe" in o and "Error" not in o)
        step(d, "[5b] 安装二进制 + 冒烟",
             "cp /tmp/petrel-cbuild/build/petrel-pipe /opt/petrel/bin/petrel-pipe "
             "&& chmod +x /opt/petrel/bin/petrel-pipe && chown firefly:firefly /opt/petrel/bin/petrel-pipe "
             "&& md5sum /opt/petrel/bin/petrel-pipe "
             "&& LD_LIBRARY_PATH=/usr/lib/aarch64-linux-gnu /opt/petrel/bin/petrel-pipe --help 2>&1 | head -3",
             expect=lambda o, c: "petrel-pipe" in o)

        # ---------------- [6] systemd units ----------------
        for u in UNITS:
            d.put(os.path.join(ROOT, "deploy", "systemd", "%s.service" % u),
                  "/tmp/unit_%s.service" % u)
        step(d, "[6] 安装 6 个 unit + enable",
             "for u in " + " ".join(UNITS) + "; do "
             "  sudo -n cp /tmp/unit_$u.service /etc/systemd/system/$u.service; "
             "done; "
             "sudo -n systemctl daemon-reload && "
             "for u in " + " ".join(UNITS) + "; do sudo -n systemctl enable $u 2>&1 | tail -1; done; "
             "systemctl is-enabled petrel-ctrl petrel-pipe-rgb petrel-detector-rgb",
             expect=lambda o, c: o.count("enabled") >= 3)

        # ---------------- [7] 启动 ----------------
        step(d, "[7] 启动全部",
             "for u in petrel-ntfy petrel-pipe-rgb petrel-pipe-nir "
             "petrel-detector-rgb petrel-detector-nir petrel-ctrl; do "
             "  sudo -n systemctl restart $u; echo $u rc=$?; done",
             timeout=300,
             expect=lambda o, c: o.count("rc=0") == 6)

        # ---------------- [8] 首波状态 ----------------
        step(d, "[8] 15s 后状态",
             "sleep 15; systemctl --no-pager --lines=0 "
             "status petrel-ntfy petrel-pipe-rgb petrel-pipe-nir "
             "petrel-detector-rgb petrel-detector-nir petrel-ctrl 2>/dev/null "
             "| grep -E 'petrel|Active:' ; "
             "ls -l /run/petrel/ 2>/dev/null; "
             "ls /opt/petrel/data/state/ /opt/petrel/models/state/ 2>/dev/null",
             expect=lambda o, c: "active" in o.lower())

        # ---------------- [9] 清理暂存 ----------------
        step(d, "[9] 清理 /tmp 暂存",
             "rm -rf /tmp/petrel-deploy-src /tmp/petrel-deploy.tar.gz /tmp/petrel-cbuild "
             "/tmp/unit_*.service /tmp/petrel-deploy-src; echo cleaned")

        print("\n===== 部署完成，等待健康验证 =====")
    finally:
        d.close()


if __name__ == "__main__":
    main()
