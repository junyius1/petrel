# -*- coding: utf-8 -*-
"""Petrel soak-test mini-supervisor (P8).

Equivalence to systemd Restart=always: each of the 5 components runs in
its own child process; on exit the child is restarted after 3s and a
restart counter + current pid is persisted to /tmp/soak/proc_<name>.json
for the sampler to read. Pure stdlib, Python 3.6 compatible.

Usage (on device):
  python3 supervisor.py parent            # spawn 5 child loops
  python3 supervisor.py child <name>      # run one component loop
"""
import json
import os
import socket
import struct
import subprocess
import sys
import time

SOAK = os.environ.get("PETREL_SOAK_DIR", "/tmp/soak")
B = os.environ.get("PETREL_HOME", "/opt/petrel")
CFG = B + "/det_cfg.yaml"
PCFG = B + "/test_cfg_640.yaml"
CRED = B + "/credentials.local.yaml"
DURATION_SEC = int(os.environ.get("SOAK_DURATION_SEC", "86400"))

ENV = dict(os.environ)
ENV["LD_LIBRARY_PATH"] = "/usr/lib"
ENV["PETREL_CRED_FILE"] = CRED
ENV["PYTHONPATH"] = (B + "/common:" + B + "/src:" +
                     B + "/src/common:" + B + "/src/detector")

# (name, cmd, cwd)
COMPONENTS = [
    ("pipe_rgb", [B + "/petrel-pipe", "--cam", "rgb", "--config", PCFG], B),
    ("pipe_nir", [B + "/petrel-pipe", "--cam", "nir", "--config", PCFG], B),
    ("det_rgb", [sys.executable, B + "/src/detector/live.py",
                 "--cam", "rgb", "--config", CFG], B + "/src/detector"),
    ("det_nir", [sys.executable, B + "/src/detector/live.py",
                 "--cam", "nir", "--config", CFG], B + "/src/detector"),
    ("ctrl", [sys.executable, B + "/src/ctrl/main.py",
              "--config", CFG], B + "/src/ctrl"),
    # P9.6（A27 round 9）：RTSP 推流进程纳入长稳（RSS/重启计数/日志停滞探测）
    ("rtsp", [B + "/petrel-rtsp"], B),
]

END_TS = time.time() + DURATION_SEC

# P8.2 功能存活检测（2026-12-09 长稳缺陷 3 暴露）：进程活着但功能永久死掉
# 的形态（detector 挂在 npu_transfer_proxy 的 init recv 上 4.5h+，单线程
# 无日志无 UDS 响应，主线程既非 Z 也非 D，原"主线程状态"判据全部漏检）。
# 判据：
#   pipe_*  : UDS PING（probe 超时 5s）。pipe 无论 open/reconnecting 主循环
#             都响应 UDS；进程卡死/半退出则连不上或读超时。
#   det/ctrl: 日志停滞。二者都保证每 60s 一行 cycle60s；日志 300s 不增长
#             = 主循环挂死（detector init 挂死时日志 4.5h 零增长，实测形态）。
# 触发条件：宽限期（grace）后每 LV_PROBE 秒探测一次；连续 fail_need 次
# 失败才 SIGKILL（pipe 90s 无 UDS 响应 / det/ctrl 日志 300s 不增长）。
# 宽限期覆盖 init（MPP 数秒 / RKNN 最长 init_timeout 60s）。
LIVENESS = {
    "pipe_rgb": {"kind": "uds", "cam": "rgb", "grace": 90, "fail_need": 3},
    "pipe_nir": {"kind": "uds", "cam": "nir", "grace": 90, "fail_need": 3},
    "det_rgb":  {"kind": "log", "stale_sec": 300, "grace": 120, "fail_need": 2},
    "det_nir":  {"kind": "log", "stale_sec": 300, "grace": 120, "fail_need": 2},
    "ctrl":     {"kind": "log", "stale_sec": 300, "grace": 120, "fail_need": 2},
    # rtsp：与 det/ctrl 同款 60s cycle60s 日志（log 型探测）
    "rtsp":     {"kind": "log", "stale_sec": 300, "grace": 120, "fail_need": 2},
}
PING_HDR = struct.Struct(">BI")
LV_PROBE = 30          # 存活探测间隔（秒）


def pipe_alive(cam, timeout=5.0):
    """UDS PING：连接+往返在 timeout 内完成才活。socket 带超时，不会挂死。"""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    try:
        s.connect("/run/petrel/pipe-%s.sock" % cam)
        s.sendall(PING_HDR.pack(6, 0))       # PRT_PING, 空 payload
        hdr = b""
        while len(hdr) < PING_HDR.size:
            chunk = s.recv(PING_HDR.size - len(hdr))
            if not chunk:
                return False
            hdr += chunk
        t, ln = PING_HDR.unpack(hdr)
        if t != 6 or ln == 0:
            return False
        while ln > 0:                        # 读完整应答（防半读挂死）
            chunk = s.recv(min(ln, 4096))
            if not chunk:
                return False
            ln -= len(chunk)
        return True
    except Exception:
        return False
    finally:
        try:
            s.close()
        except Exception:
            pass


def liveness_probe(name, lv, base_size, stale_since, now):
    """功能存活探测（每 LV_PROBE 秒一次）。
    返回 (alive, new_base_size, new_stale_since)。
    uds 型：PING 往返成功才活。log 型：日志文件大小增长=活；连续
    stale_sec 不增长=死（det/ctrl 正常周期 60s 一行 cycle60s）。"""
    if lv["kind"] == "uds":
        return pipe_alive(lv["cam"]), base_size, stale_since
    path = os.path.join(SOAK, "log_%s.log" % name)
    try:
        sz = os.path.getsize(path)
    except OSError:
        return False, base_size, stale_since
    if sz != base_size:
        return True, sz, None
    if stale_since is None:
        stale_since = now
    return (now - stale_since) < lv["stale_sec"], base_size, stale_since


def wstate(name, **kw):
    data = {"name": name}
    data.update(kw)
    with open(os.path.join(SOAK, "proc_%s.json" % name), "w") as f:
        json.dump(data, f)


def log(msg):
    line = "[%s] %s" % (time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), msg)
    with open(os.path.join(SOAK, "supervisor.log"), "a") as f:
        f.write(line + "\n")
    sys.stdout.write(line + "\n")
    sys.stdout.flush()


def pid_state(pid):
    """Read /proc/<pid>/stat state char of the (group-leader) main thread.
    'Z' = zombie (dead, awaiting reap); None = /proc entry gone.
    R/S/D = main thread alive (D may be transient kernel work)."""
    try:
        with open("/proc/%d/stat" % pid) as f:
            data = f.read()
        # state is field 3, after the last ')' (comm may contain spaces).
        return data.rsplit(")", 1)[1].split()[0]
    except (IOError, OSError, IndexError, ValueError):
        return None


def main_thread_exiting(pid):
    """True if the main thread is in the middle of exit processing
    (wchan contains do_exit / exit). 12/8 实证的卡死形态：主线程停在
    do_exit（MPP 工作线程未退出，do_exit 等待线程组收尾）-> 进程对父进程
    wait 永不返回；此时主线程状态为 D（非 Z，Z 可被立即 reap）。
    健康进程主线程永远不会处于 do_exit（若短暂出现，微秒级即完成）。"""
    try:
        with open("/proc/%d/wchan" % pid) as f:
            w = f.read().strip()
    except (IOError, OSError):
        return False
    return "do_exit" in w or w.startswith("exit_")


def run(name, cmd, cwd):
    state = {"pid": None, "restarts": 0, "started_ts": time.time()}
    wstate(name, **state)
    logf = open(os.path.join(SOAK, "log_%s.log" % name), "a")
    # P8.2（2026-12-08 长稳缺陷）：退出等待循环。
    # 实证缺陷：pipe 主线程 _exit 后 MPP 1.4.0 内部 2 个工作线程卡
    # futex_wait 不退出，do_exit 需等全部线程 -> 进程主线程成僵尸
    # (Z) 14h 无法 reap，阻塞 proc.wait()，该路无人重启。
    # 判据（2026-12-09 修正）：wait 超时本身**不代表**故障——长稳组件
    # 健康运行数小时。强杀判据（满足其一）：
    #   a) 主线程状态 Z（已死待 reap 却未被回收）；
    #   b) 主线程状态 D 且 wchan 在 do_exit/exit_*（停在退出处理中，
    #      线程组收尾被卡死工作线程拖住——12/8 实证形态）。
    # 健康进程主线程 R/S 或短暂 D（wchan 为 futex/poll 等），永不触发。
    # 触发后 SIGKILL（内核杀整个线程组，含卡死的 MPP 线程）-> 重等 reap
    # -> 3s 后重启。
    WAIT_POLL = 2
    while time.time() < END_TS:
        # Popen 可能瞬时失败（二进制缺失/ENOSPC 等）：记录并重试，
        # child supervisor 不因单次 spawn 失败整体退出（2026-12-09 实证：
        # pipe 二进制路径错误 -> FileNotFoundError -> child 直接死，
        # 该路无进程无日志）。
        try:
            proc = subprocess.Popen(cmd, cwd=cwd, env=ENV,
                                    stdout=logf, stderr=subprocess.STDOUT)
        except Exception as e:
            log("%s: spawn failed (%r), retry in 3s" % (name, e))
            time.sleep(3)
            continue
        state["pid"] = proc.pid
        state["restarts"] += 1
        state["started_ts"] = time.time()
        wstate(name, **state)
        log("%s start (run #%d) pid=%d" % (name, state["restarts"], proc.pid))
        forced = False
        lv = LIVENESS.get(name)
        lv_fail = 0
        lv_base = -1
        lv_stale = None
        lv_last_probe = 0.0
        while True:
            try:
                rc = proc.wait(timeout=WAIT_POLL)
                break
            except subprocess.TimeoutExpired:
                st = pid_state(proc.pid)
                if st == "Z" or (st == "D" and main_thread_exiting(proc.pid)):
                    if not forced:
                        log("%s: pid=%d main thread Z (do_exit stuck, MPP "
                            "worker threads not exited) -> SIGKILL"
                            % (name, proc.pid))
                        try:
                            proc.kill()
                        except Exception:
                            pass
                        forced = True
                    # else: already killed, keep waiting for reap
                # P8.2 功能存活（缺陷 3：进程活着但功能永久死——detector
                # init 挂死 4.5h 主线程 S 态、原状态判据漏检）：宽限期后
                # 每 LV_PROBE 秒探测一次，连续 fail_need 次失败 -> SIGKILL。
                now = time.time()
                if (lv and not forced
                        and now - state["started_ts"] >= lv["grace"]
                        and now - lv_last_probe >= LV_PROBE):
                    lv_last_probe = now
                    lv_alive, lv_base, lv_stale = liveness_probe(
                        name, lv, lv_base, lv_stale, now)
                    if lv_alive:
                        lv_fail = 0
                    else:
                        lv_fail += 1
                        if lv_fail >= lv["fail_need"]:
                            kind = ("uds ping" if lv["kind"] == "uds"
                                    else "log stale >%ds" % lv["stale_sec"])
                            log("%s: liveness FAILED %dx (%s) -> SIGKILL"
                                % (name, lv_fail, kind))
                            try:
                                proc.kill()
                            except Exception:
                                pass
                            forced = True
                # st in R/S/D/... : healthy long-running component; wait on.
                # st is None: /proc gone (reaped between poll and wait);
                # next wait() tick returns.
        log("%s exit code=%d (run #%d)%s"
            % (name, rc, state["restarts"], " [forced-kill]" if forced else ""))
        state["pid"] = None
        wstate(name, **state)
        if time.time() >= END_TS:
            break
        time.sleep(3)
    logf.close()


def main():
    mode = sys.argv[1] if len(sys.argv) > 1 else "parent"
    if mode == "parent":
        os.makedirs(SOAK, exist_ok=True)
        procs = []
        for name, cmd, cwd in COMPONENTS:
            procs.append(subprocess.Popen(
                [sys.executable, os.path.abspath(__file__), "child", name],
                env=ENV))
        for p in procs:
            p.wait()
        log("all components finished, soak supervisor done")
    else:
        name = sys.argv[2]
        for n, cmd, cwd in COMPONENTS:
            if n == name:
                run(n, cmd, cwd)
                return
        print("unknown component: %s" % name)
        sys.exit(2)


if __name__ == "__main__":
    main()
