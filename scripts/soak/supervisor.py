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
    while time.time() < END_TS:
        proc = subprocess.Popen(cmd, cwd=cwd, env=ENV,
                                stdout=logf, stderr=subprocess.STDOUT)
        state["pid"] = proc.pid
        state["restarts"] += 1
        state["started_ts"] = time.time()
        wstate(name, **state)
        log("%s start (run #%d) pid=%d" % (name, state["restarts"], proc.pid))
        rc = proc.wait()
        log("%s exit code=%d (run #%d)" % (name, rc, state["restarts"]))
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
