# -*- coding: utf-8 -*-
"""Petrel soak-test sampler (P8).

Every SAMPLE_SEC (default 300s) capture one JSON line to /tmp/soak/samples.jsonl:
  - UDS STATS per cam: fps/dropped/recon/last_age + P8 fields
    (feed_consec_fail / last_encode_age_ms / pipeline_dead)
  - per-component process liveness + restarts + VmRSS
  - pipe VmRSS separately (leak-trend tracking, ~256B/frame MPP)
  - sync_queue DB state
  - recs dir: mp4_final / incomplete / oldest incomplete age
  - log counters: detector events/person/traceback, ctrl synced/traceback,
    pipe reconnect/watchdog, P8 pipeline-dead / mem-guard markers
  - disk free

Every INJECT_SEC (default 7200s) also do a UDS START_REC/STOP_REC ~6s soak
recording on each cam to validate the record->sync->delete loop stays live.

Pure stdlib, Python 3.6 compatible. Reads (never writes) the queue DB.
"""
import json
import os
import sqlite3
import sys
import time

SOAK = os.environ.get("PETREL_SOAK_DIR", "/tmp/soak")
B = os.environ.get("PETREL_HOME", "/opt/petrel")
COMMON = B + "/common"
# REC_DIR / DB 跟随 det_cfg.yaml 的生产布局（/opt/petrel/data/...）。
# 可用 env 覆盖以匹配现场配置漂移。
REC_DIR = os.environ.get("PETREL_REC_DIR", B + "/data/recordings")
DB = os.environ.get("PETREL_QUEUE_DB", B + "/data/state/sync_queue.db")
SAMPLE_SEC = int(os.environ.get("SOAK_SAMPLE_SEC", "300"))
INJECT_SEC = int(os.environ.get("SOAK_INJECT_SEC", "7200"))
COMPONENTS = ["pipe_rgb", "pipe_nir", "det_rgb", "det_nir", "ctrl"]

sys.path.insert(0, COMMON)
try:
    from proto import (PipeClient, PRT_STATS, PRT_START_REC, PRT_STOP_REC)
except Exception as e:
    print("sampler: cannot import proto: %r" % (e,), file=sys.stderr)
    sys.exit(2)


def log(msg):
    line = "[%s] %s" % (time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), msg)
    with open(os.path.join(SOAK, "sampler.log"), "a") as f:
        f.write(line + "\n")


def uds_stats(cam):
    try:
        with PipeClient(cam, timeout=5.0) as c:
            r = c.call(PRT_STATS, {})
        if not r.get("ok"):
            return {"error": r.get("error")}
        out = {}
        for k in ("status", "fps_avg", "frames_captured", "frames_dropped",
                  "reconnects", "errors", "last_frame_age_ms",
                  "frames_encoded", "feed_consec_fail",
                  "last_encode_age_ms", "pipeline_dead"):
            out[k] = r.get(k)
        return out
    except Exception as e:
        return {"error": repr(e)}


def proc_state(name):
    pf = os.path.join(SOAK, "proc_%s.json" % name)
    if not os.path.exists(pf):
        return {"alive": False, "reason": "no state file"}
    try:
        d = json.load(open(pf))
    except Exception as e:
        return {"alive": False, "reason": repr(e)}
    pid = d.get("pid")
    alive = bool(pid) and os.path.exists("/proc/%d" % pid)
    rss_kb = 0
    if alive:
        try:
            for line in open("/proc/%d/status" % pid):
                if line.startswith("VmRSS:"):
                    rss_kb = int(line.split()[1])
                    break
        except Exception:
            pass
    return {"pid": pid, "alive": alive, "restarts": d.get("restarts", 0),
            "rss_kb": rss_kb}


def queue_state():
    try:
        db = sqlite3.connect("file:%s?mode=ro" % DB, uri=True)
        states = dict(db.execute(
            "SELECT state, COUNT(*) FROM sync_tasks GROUP BY state").fetchall())
        total = db.execute("SELECT COUNT(*) FROM sync_tasks").fetchone()[0]
        db.close()
        return {"states": states, "total": total}
    except Exception as e:
        return {"error": repr(e)}


def recs_state():
    mp4 = inc = 0
    oldest_inc_age = 0
    now = time.time()
    for root, _dirs, files in os.walk(REC_DIR):
        for f in files:
            if f.endswith(".incomplete"):
                inc += 1
                try:
                    age = now - os.path.getmtime(os.path.join(root, f))
                    oldest_inc_age = max(oldest_inc_age, int(age))
                except Exception:
                    pass
            elif f.endswith(".mp4"):
                mp4 += 1
    return {"mp4_final": mp4, "incomplete": inc, "oldest_inc_age": oldest_inc_age}


def count_line(path, needle):
    n = 0
    try:
        with open(path) as f:
            for line in f:
                if needle in line:
                    n += 1
    except Exception:
        pass
    return n


def disk_free_kb():
    try:
        st = os.statvfs("/")
        return st.f_bavail * st.f_frsize // 1024
    except Exception:
        return -1


def inject_soak_rec():
    """6s UDS soak recording on each cam (validates record->finalize)."""
    res = {}
    for cam in ("rgb", "nir"):
        try:
            with PipeClient(cam, timeout=8.0) as c:
                s = c.call(PRT_START_REC, {"event": "soak"})
                time.sleep(6)
                s2 = c.call(PRT_STOP_REC, {})
                res[cam] = {"ok": s2.get("ok"), "bytes": s2.get("bytes"),
                            "empty": s2.get("empty")}
        except Exception as e:
            res[cam] = {"error": repr(e)}
    return res


def sample(seq):
    row = {"t": time.time(),
           "ts": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
           "seq": seq}
    for name in COMPONENTS:
        row["procs_" + name] = proc_state(name)
    row["pipe_rgb_stats"] = uds_stats("rgb")
    row["pipe_nir_stats"] = uds_stats("nir")
    row["queue"] = queue_state()
    row["recs"] = recs_state()
    row["logs"] = {
        "det_rgb_events": count_line(SOAK + "/log_det_rgb.log", "EVENT START"),
        "det_nir_events": count_line(SOAK + "/log_det_nir.log", "EVENT START"),
        "det_rgb_traceback": count_line(SOAK + "/log_det_rgb.log", "Traceback"),
        "det_nir_traceback": count_line(SOAK + "/log_det_nir.log", "Traceback"),
        "det_rgb_watchdog": count_line(SOAK + "/log_det_rgb.log", "WATCHDOG"),
        "det_nir_watchdog": count_line(SOAK + "/log_det_nir.log", "WATCHDOG"),
        "ctrl_synced": count_line(SOAK + "/log_ctrl.log", "SYNCED"),
        "ctrl_traceback": count_line(SOAK + "/log_ctrl.log", "Traceback"),
        "pipe_rgb_recon": count_line(SOAK + "/log_pipe_rgb.log", "reconnect"),
        "pipe_nir_recon": count_line(SOAK + "/log_pipe_nir.log", "reconnect"),
        "pipe_rgb_dead": count_line(SOAK + "/log_pipe_rgb.log", "PIPELINE DEAD"),
        "pipe_nir_dead": count_line(SOAK + "/log_pipe_nir.log", "PIPELINE DEAD"),
        "pipe_rgb_memguard": count_line(SOAK + "/log_pipe_rgb.log", "MEM LEAK GUARD"),
        "pipe_nir_memguard": count_line(SOAK + "/log_pipe_nir.log", "MEM LEAK GUARD"),
    }
    row["disk_free_kb"] = disk_free_kb()
    return row


def main():
    os.makedirs(SOAK, exist_ok=True)
    seq = 0
    last_inject = 0.0
    log("sampler started sample_every=%ds inject_every=%ds" % (SAMPLE_SEC, INJECT_SEC))
    while True:
        seq += 1
        row = sample(seq)
        with open(os.path.join(SOAK, "samples.jsonl"), "a") as f:
            f.write(json.dumps(row) + "\n")
        # compact summary line
        def rss(n):
            return row["procs_" + n].get("rss_kb", 0)
        log("sample seq=%d rss={rgb_pipe=%d nir_pipe=%d rgb_det=%d nir_det=%d ctrl=%d}"
            % (seq, rss("pipe_rgb"), rss("pipe_nir"), rss("det_rgb"),
               rss("det_nir"), rss("ctrl")))
        now = time.time()
        if now - last_inject >= INJECT_SEC:
            inj = inject_soak_rec()
            with open(os.path.join(SOAK, "samples.jsonl"), "a") as f:
                f.write(json.dumps({"t": now, "ts": time.strftime(
                    "%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "seq": seq,
                    "soak_inject": inj}) + "\n")
            log("soak inject seq=%d: %s" % (seq, json.dumps(inj)))
            last_inject = now
        time.sleep(SAMPLE_SEC)


if __name__ == "__main__":
    main()
