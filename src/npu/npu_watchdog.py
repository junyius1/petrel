#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
petrel-npu-watchdog — NPU hang 芯片级自愈（P11，2026-12-17）

背景（实证）：
  RK1808 NPU 间歇性 hang：某 boot 后 npu_transfer_proxy 挂死，detector init
  卡 60s -> P8.8 累计 3 次/300s -> 整机 AUTO REBOOT（2026-12-17 14:18 boot
  实锤）。整机重启能恢复，但 3-4 分钟/轮且有丢录像窗口。

策略（分层，全部有界）：
  1. 监控 /opt/petrel/models/state/npu_hang.json（detector P8.8 状态文件）
  2. 发现 <180s 内的新 hang 且当前验证不通过 -> 恢复：
     kill 旧 proxy -> 重跑 vendor /usr/bin/npu-init（芯片电源循环+固件重刷，
     幂等、开机每 boot 都在跑）-> 验证 rknn 推理
  3. 恢复后 300s 复查；仍失败则 90s/次重试
  4. 30 分钟内 >=3 次恢复失败 -> 整机 reboot（等价现有 P8.8，但此时已先
     尝试过芯片级恢复）
  5. boot 宽限期 600s 内不干预（与 detector BOOT_GRACE_SEC 一致）
  6. 系统健康时（无新 hang 或验证通过）静默；每 10 分钟打一行心跳

验证脚本自供给：设备 /var/tmp 重启即清，watchdog 启动时若缺失则重建，
自愈能力不依赖任何手工测试件。

依赖：sudo 免密 reboot / systemctl（petrel-ctrl 已有先例）。
Python 3.8（设备）。
"""
import json
import os
import subprocess
import time

HANG_FILE = "/opt/petrel/models/state/npu_hang.json"
FAIL_FILE = "/var/tmp/petrel-npu-watchdog/fails.json"
# firefly 无 /var/log 写权限（systemd 单元以 firefly 运行）-> 日志落 /var/tmp
LOG_PATH = "/var/tmp/petrel-npu-watchdog.log"
VERIFY_SCRIPT = "/var/tmp/petrel-npu-watchdog/rknn_verify.py"
VERIFY_FALLBACK = "/var/tmp/rknn_verify_petrel.py"
FAIL_FALLBACK = "/var/tmp/npu_watchdog_fails_petrel.json"

GRACE_SEC = 600          # boot 宽限期（与 detector 一致）
RECOVER_INTERVAL = 90    # 恢复重试间隔
HEALTH_RETRY_MAX = 3     # 30 分钟内失败 >=3 次 -> 整机 reboot
ESC_WINDOW = 1800        # 升级窗口
HANG_FRESH = 180         # 只处理 180s 内的新 hang（老 hang=boot 期/已处理）
VERIFY_WAIT = 20         # 恢复后等 proxy/驱动就绪
CHECK_SEC = 20           # 主循环

# 验证脚本（真实模型 + 4 参 rknn_init + 一次推理）。
VERIFY_SRC = r'''
# -*- coding: utf-8 -*-
import sys, time
sys.path.insert(0, "/opt/petrel/src/detector")
import numpy as np
from rknn_bind import RKNN
t0 = time.time()
d = RKNN("/opt/petrel/models/yolov5n_640x480.rknn")
if time.time() - t0 > 90:
    print("NPU VERIFY FAIL: init too slow")
    sys.exit(1)
print("init %.1fs" % (time.time() - t0))
print("devs:", d.list_devices())
img = (np.random.rand(480, 640, 3) * 255).astype(np.uint8)
outs, us = d.infer(img)
print("infer us=%d (n_out=%d)" % (us, len(outs)))
d.release()
print("NPU TEST OK")
'''


class State(object):
    """可变状态（避免函数内 global）。"""
    verify_script = VERIFY_SCRIPT
    fail_file = FAIL_FILE
    quarantined = False
    quarantine_next = 0


def log(msg):
    line = "[%s] %s" % (time.strftime("%Y-%m-%dT%H:%M:%S"), msg)
    try:
        with open(LOG_PATH, "a") as f:
            f.write(line + "\n")
    except Exception as e:
        sys_err = "[npu-watchdog] cannot log: %r" % e
        sys.stderr.write(sys_err + "\n")


def uptime():
    try:
        return float(open("/proc/uptime").read().split()[0])
    except Exception:
        return 1e9


def read_hang():
    try:
        with open(HANG_FILE) as f:
            v = json.load(f)
            return [float(x) for x in v]
    except Exception:
        return []


def read_fails(st):
    try:
        with open(st.fail_file) as f:
            v = json.load(f)
            return [float(x) for x in v]
    except Exception:
        return []


def write_fails(st, v):
    try:
        d = os.path.dirname(st.fail_file)
        if d and not os.path.isdir(d):
            os.makedirs(d)
        with open(st.fail_file, "w") as f:
            json.dump(v, f)
    except Exception:
        st.fail_file = FAIL_FALLBACK
        with open(st.fail_file, "w") as f:
            json.dump(v, f)


def run(cmd, timeout=120):
    try:
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        out, _ = p.communicate(timeout=timeout)
        return p.returncode, out.decode(errors="replace")
    except Exception as e:
        return -1, repr(e)


def provision(st):
    """确保验证脚本存在且目录可写；否则退回 /var/tmp 顶层。"""
    candidates = [VERIFY_SCRIPT, VERIFY_FALLBACK]
    for path in candidates:
        try:
            d = os.path.dirname(path)
            if d and not os.path.isdir(d):
                os.makedirs(d)
            if not os.path.exists(path):
                with open(path, "w") as f:
                    f.write(VERIFY_SRC)
            # 可写性探测
            wt = os.path.join(d, ".wtest") if d else "/var/tmp/.wtest"
            open(wt, "w").close()
            os.remove(wt)
            st.verify_script = path
            return
        except Exception as e:
            log("provision try %s failed: %r" % (path, e))
    # 都不行：用 fallback（/var/tmp 一定可写）
    st.verify_script = VERIFY_FALLBACK
    with open(VERIFY_FALLBACK, "w") as f:
        f.write(VERIFY_SRC)


def verify(st):
    """rknn 独立验证：init<95s + 一次推理。"""
    provision(st)
    rc, out = run(["sudo", "-n", "-u", "firefly", "env", "LD_LIBRARY_PATH=/usr/lib",
                   "python3", st.verify_script], timeout=120)
    ok = (rc == 0) and ("NPU TEST OK" in out)
    return ok, (out.strip().splitlines()[-1] if out.strip() else "")


def recover(st):
    """芯片级恢复：kill 旧 proxy -> 重跑 vendor npu-init -> 验证。"""
    log("recover: kill proxy + rerun vendor npu-init")
    run(["sudo", "-n", "pkill", "-f", "npu_transfer_prox[y]"], timeout=20)
    time.sleep(2)
    rc, out = run(["sudo", "-n", "/usr/bin/npu-init"], timeout=300)
    log("recover: npu-init rc=%d" % rc)
    time.sleep(VERIFY_WAIT)
    # proxy 应在 npu-init 内被 start-stop-daemon 拉起；兜底补一次
    rc2, _ = run(["sudo", "-n", "systemctl", "is-active", "npu-S11"], timeout=15)
    if rc2 != 0:
        run(["sudo", "-n", "systemctl", "restart", "npu-S11"], timeout=300)
    time.sleep(5)
    return verify(st)


def find_2207():
    """所有 2207 (RK1808) USB 设备的 sysfs 名（任意总线；总线号跨 boot 会变）。"""
    out = []
    try:
        devs = os.listdir("/sys/bus/usb/devices")
    except Exception:
        return out
    for dev in devs:
        try:
            if open("/sys/bus/usb/devices/%s/idVendor" % dev).read().strip() == "2207":
                out.append(dev)
        except Exception:
            pass
    return out


def quarantine_2207(st):
    """切掉 NPU 的 USB 回退口（EMI 风暴源，2026-12-17 22:59 SoC 冻结根因）。
    数据面走 PCIe，切断后推理不受影响（23:29 实证：unbind 后 init 6.6s /
    infer 13ms / detector 正常检出）。返回 (unbound, verify_ok)。"""
    devs = find_2207()
    for dev in devs:
        try:
            # unbind 需 root（sysfs 0400 写权限）；firefly 有免密 sudo
            rc, _ = run(["sudo", "-n", "tee", "/sys/bus/usb/drivers/usb/unbind"], timeout=20)
            # run() 不支持 stdin -> 改用 sh -c 管道
            rc2, out = run(["sh", "-c", "echo %s | sudo -n tee /sys/bus/usb/drivers/usb/unbind >/dev/null 2>&1" % dev], timeout=20)
            if rc2 == 0 and dev not in find_2207():
                log("quarantine: unbound %s" % dev)
            else:
                log("quarantine: unbind %s rc=%s still_present=%s" % (dev, rc2, dev in find_2207()))
        except Exception as e:
            log("quarantine: unbind %s failed: %r" % (dev, e))
    time.sleep(3)
    ok, tail = verify(st)
    return len(devs), ok


def main():
    st = State()
    provision(st)
    log("npu-watchdog start pid=%d verify=%s" % (os.getpid(), st.verify_script))
    last_hb = 0.0
    while True:
        try:
            if uptime() < GRACE_SEC:
                time.sleep(CHECK_SEC)
                continue
            if not st.quarantined:
                # boot 宽限后：验证 NPU 健康 -> 切 USB 回退口（防 EMI 冻结）。
                # 若切断后验证失败（NPU 实际依赖 USB）则保留 USB，300s 后重试。
                n, ok = quarantine_2207(st)
                if ok:
                    st.quarantined = True
                    log("quarantine ON: %d usb dev(s) unbound, PCIe verified" % n)
                else:
                    st.quarantine_next = time.time() + 300
                    log("quarantine SKIP (verify FAIL after unbind); retry in 300s")
                time.sleep(CHECK_SEC)
                continue
            now = time.time()
            hangs = read_hang()
            fresh = [h for h in hangs if now - h < HANG_FRESH]
            fails = [f for f in read_fails(st) if now - f < ESC_WINDOW]

            if not fresh:
                if fails:
                    write_fails(st, [])
                    log("fresh window clean, fail counter reset")
                if now - last_hb > 600:
                    ok, tail = verify(st)
                    log("heartbeat: healthy=%s %s" % (ok, tail[:80]))
                    last_hb = now
                time.sleep(CHECK_SEC)
                continue

            # 有新 hang：先验证（可能是 detector 侧误报/瞬时）
            ok, tail = verify(st)
            if ok:
                log("fresh hang but verify PASS (%s) -> wait detector self-heal" % tail[:60])
                write_fails(st, [])
                time.sleep(60)
                continue

            log("fresh hang + verify FAIL (%s) -> chip-level recover" % tail[:60])
            ok2, tail2 = recover(st)
            if ok2:
                # 芯片经 GPIO 电源循环重新上电后 USB 会重新枚举 -> 再次隔离
                if find_2207():
                    nq, okq = quarantine_2207(st)
                    st.quarantined = okq
                    log("re-quarantine after recover: %d dev, verify_ok=%s" % (nq, okq))
                log("recover SUCCESS: NPU verified again (%s); detector expected to self-heal" % tail2[:60])
                write_fails(st, [])
                time.sleep(300)   # 恢复后 5 分钟静默观察
                continue
            fails.append(now)
            write_fails(st, fails)
            log("recover FAIL (%s); fails_in_30min=%d" % (tail2[:60], len(fails)))
            if len(fails) >= HEALTH_RETRY_MAX:
                log("escalate: %d fails in 30min -> sudo reboot" % len(fails))
                run(["sudo", "-n", "reboot"], timeout=60)
                time.sleep(60)   # 若 reboot 没执行成，避免疯狂重试
            time.sleep(RECOVER_INTERVAL)
        except Exception as e:
            log("loop exception (ignored): %r" % e)
            time.sleep(CHECK_SEC)


if __name__ == "__main__":
    main()
