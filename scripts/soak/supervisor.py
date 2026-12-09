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


def run(name, cmd, cwd):
    state = {"pid": None, "restarts": 0, "started_ts": time.time()}
    wstate(name, **state)
    logf = open(os.path.join(SOAK, "log_%s.log" % name), "a")
    # P8.2: 组件退出等待上限（秒）。长稳实证（2026-12-08 轮）：pipe 主线程
    # _exit 后 MPP 内部 2 个工作线程卡 futex_wait 不退出 -> 进程 do_exit 卡在
    # "半退出"成僵尸（14h），阻塞 proc.wait() 使该路无人重启。MPP 是厂商库、
    # 线程生命周期不可控，唯一可靠恢复是 SIGKILL（内核杀全部线程）。等待上限
    # 内正常退出走原路径；超时则强杀后重新等待，确保 run() 永不永久阻塞。
    WAIT_TIMEOUT = 20
    while time.time() < END_TS:
        proc = subprocess.Popen(cmd, cwd=cwd, env=ENV,
                                stdout=logf, stderr=subprocess.STDOUT)
        state["pid"] = proc.pid
        state["restarts"] += 1
        state["started_ts"] = time.time()
        wstate(name, **state)
        log("%s start (run #%d) pid=%d" % (name, state["restarts"], proc.pid))
        waited = 0
        forced = False
        while True:
            try:
                rc = proc.wait(timeout=WAIT_TIMEOUT)
                break
            except subprocess.TimeoutExpired:
                waited += WAIT_TIMEOUT
                if not forced:
                    log("%s: not exited in %ds (suspect stuck worker threads, "
                        "e.g. MPP) -> SIGKILL" % (name, waited))
                    try:
                        proc.kill()
                    except Exception:
                        pass
                    forced = True
                # 强杀后继续等 reap；再给 2 个超时周期，仍不 reap 则放弃本
                # 次等待（僵尸由父 supervisor 最终回收），不阻塞重启。
                if forced and waited >= WAIT_TIMEOUT * 3:
                    log("%s: still unreaped after SIGKILL, skipping wait "
                        "(restart anyway)" % name)
                    rc = -9
                    break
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
