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
import subprocess
import sys
import time

SOAK = "/tmp/soak"
B = "/tmp/petrel-build"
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
]

END_TS = time.time() + DURATION_SEC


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
        proc = subprocess.Popen(cmd, cwd=cwd, env=ENV,
                                stdout=logf, stderr=subprocess.STDOUT)
        state["pid"] = proc.pid
        state["restarts"] += 1
        state["started_ts"] = time.time()
        wstate(name, **state)
        log("%s start (run #%d) pid=%d" % (name, state["restarts"], proc.pid))
        forced = False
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
