#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""probe3.py — V1.1 RTSP Probe-3：pipe PRT_REQUEST_OVERLAY 拉帧开销验证

目的（docs/RTSP_DESIGN.md §3.3）：
  从生产 pipe（rgb + nir）以 UDS 拉**绘框后** 640x480 NV12（PRT_REQUEST_OVERLAY
  新增 op 7），验证帧供给延迟与 CPU 开销，并确认对录像链路无影响。

测量（分段，避免把 pipe 正常的 30fps 编解码 CPU 算进增量）：
  1) baseline 15s：不发 overlay，测 pipe CPU 速率 + STATS（fps/feed_fail/encoded）
  2) test 45s：每路一个线程**背靠背**发 overlay（不人为限速，测 pipe 真实服务率）
     记录：achieved fps、RTT 分布、frame-age（=now - ts_realtime，帧新鲜度）
  3) 汇总：
     A. pipe CPU 增量 = test速率 - baseline速率（< 2%/路）
     B. overlay RTT P99（单线程 pipe 与 DQBUF/编码争用，预期 > 5ms —— 报告实测）
     C. 录像链路：test 期 fps 稳定 + feed_consec_fail==0 + encoded 持续推进

用法（设备端）：
  /usr/bin/python3 probe3.py [--dur 60]
"""
import os
import sys
import time
import threading

ROOT = "/opt/petrel"
sys.path.insert(0, os.path.join(ROOT, "common"))
import proto  # noqa: E402


def read_pipe_cpu(pid):
    """/proc/<pid>/stat utime+stime（时钟节拍，100/s/core）。"""
    try:
        with open("/proc/%d/stat" % pid) as f:
            parts = f.read().split(") ")[1].split()
        return int(parts[11]) + int(parts[12])
    except Exception:
        return None


def find_pipe_pid(cam):
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            with open("/proc/%s/cmdline" % pid, "rb") as f:
                cl = f.read().replace(b"\x00", b" ").decode("utf-8", "replace")
        except Exception:
            continue
        if "petrel-pipe" in cl and ("--cam %s" % cam) in cl:
            return int(pid)
    return None


def pctl(v, p):
    if not v:
        return 0.0
    s = sorted(v)
    return s[min(len(s) - 1, int(round((len(s) - 1) * p)))]


def main():
    dur = 60
    if "--dur" in sys.argv:
        dur = int(sys.argv[sys.argv.index("--dur") + 1])
    base_s = 15
    test_s = max(dur - base_s, 5)
    cams = ["rgb", "nir"]

    pids = {c: find_pipe_pid(c) for c in cams}
    print("[probe3] pids=%s base=%ds test=%ds" % (pids, base_s, test_s), flush=True)
    for c in cams:
        if not pids[c]:
            print("[probe3] FAIL: 找不到 petrel-pipe --cam %s" % c)
            return 2

    clients = {c: proto.PipeClient(c, timeout=15.0) for c in cams}

    # ---------- 1) baseline：无 overlay，测正常 pipe CPU 速率 ----------
    cpu_b0 = {c: read_pipe_cpu(pids[c]) for c in cams}
    st_b0 = {}
    for c in cams:
        try:
            st_b0[c] = clients[c].call(proto.PRT_STATS, {})
        except Exception as e:
            st_b0[c] = {"_err": repr(e)}
    tb0 = time.time()
    time.sleep(base_s)
    tb1 = time.time()
    cpu_b1 = {c: read_pipe_cpu(pids[c]) for c in cams}
    st_b1 = {}
    for c in cams:
        try:
            st_b1[c] = clients[c].call(proto.PRT_STATS, {})
        except Exception as e:
            st_b1[c] = {"_err": repr(e)}
    base_rate = {c: (cpu_b1[c] - cpu_b0[c]) / 100.0 / (tb1 - tb0) for c in cams}

    # ---------- 2) test：每路线程背靠背拉 overlay ----------
    stop = threading.Event()
    res = {c: {"n": 0, "rtt": [], "age": [], "miss": 0} for c in cams}

    def worker(c):
        while not stop.is_set():
            s = time.time()
            try:
                raw = clients[c].request_overlay()
                rt = time.time()
                res[c]["n"] += 1
                res[c]["rtt"].append((rt - s) * 1000.0)
                ts_rt = int.from_bytes(raw[8:16], "big")
                res[c]["age"].append((rt * 1e9 - ts_rt) / 1000000.0)
            except Exception:
                res[c]["miss"] += 1

    tc0 = {c: read_pipe_cpu(pids[c]) for c in cams}
    tt0 = time.time()
    threads = [threading.Thread(target=worker, args=(c,)) for c in cams]
    for t in threads:
        t.start()
    time.sleep(test_s)
    stop.set()
    for t in threads:
        t.join()
    tt1 = time.time()
    tc1 = {c: read_pipe_cpu(pids[c]) for c in cams}

    # ---------- 3) 汇总 ----------
    st_end = {}
    for c in cams:
        try:
            st_end[c] = clients[c].call(proto.PRT_STATS, {})
        except Exception as e:
            st_end[c] = {"_err": repr(e)}

    print("\n=== Probe-3 结果（baseline %ds + test %ds，背靠背拉帧）==="
          % (base_s, int(tt1 - tt0)), flush=True)
    a_ok = b_ok = c_ok = True
    for c in cams:
        rtt, age = res[c]["rtt"], res[c]["age"]
        test_rate = (tc1[c] - tc0[c]) / 100.0 / (tt1 - tt0)
        incr_pct = (test_rate - base_rate[c]) * 100.0
        fps = res[c]["n"] / (tt1 - tt0)
        enc0 = st_b0.get(c, {}).get("frames_encoded", 0) or 0
        enc1 = st_end.get(c, {}).get("frames_encoded", 0) or 0
        enc_rate = (enc1 - enc0) / (tt1 - tt0)
        feed_fail = st_end.get(c, {}).get("feed_consec_fail", 0) or 0
        fps_avg = st_end.get(c, {}).get("fps_avg", 0) or 0
        a_ok = a_ok and incr_pct < 2.0
        b_ok = b_ok and (pctl(rtt, 0.99) < 5.0)
        c_ok = c_ok and (feed_fail == 0) and (enc_rate >= 15.0)
        print("[%s]" % c, flush=True)
        print("  overlay achieved = %.1f fps  (n=%d miss=%d)"
              % (fps, res[c]["n"], res[c]["miss"]), flush=True)
        print("  RTT      min/avg/p99/max = %6.1f/%7.1f/%7.1f/%7.1f ms"
              % (min(rtt) if rtt else 0, sum(rtt) / len(rtt) if rtt else 0,
                 pctl(rtt, 0.99), max(rtt) if rtt else 0), flush=True)
        print("  frame-age min/avg/p99/max = %5.1f/%6.1f/%6.1f/%6.1f ms"
              % (min(age) if age else 0, sum(age) / len(age) if age else 0,
                 pctl(age, 0.99), max(age) if age else 0), flush=True)
        print("  pipe CPU: base=%.1f%%  test=%.1f%%  增量=%.1f%% (A<2%%)"
              % (base_rate[c] * 100, test_rate * 100, incr_pct), flush=True)
        print("  录像: enc_rate=%.1f/s fps_avg=%.1f feed_fail=%d (C)"
              % (enc_rate, fps_avg, feed_fail), flush=True)

    print("\n=== 判定 ===")
    print("A pipe CPU 增量 < 2%%/路:   %s" % ("PASS" if a_ok else "FAIL"))
    print("B overlay RTT P99 < 5ms:    %s" % ("PASS" if b_ok else "FAIL"))
    print("C 录像链路不受影响:         %s" % ("PASS" if c_ok else "FAIL"))
    ok = a_ok and b_ok and c_ok
    print("PROBE3 %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
