# -*- coding: utf-8 -*-
"""
P3 设备侧 UDS 冒烟测试：petrel-pipe 全端点 + 绿框 + 录像生命周期。

在**板端**运行（Python 3.6 兼容，纯标准库；也可在宿主运行连板端 socket 的转发端口）：

    python3 tests/uds_smoke.py rgb          # 单路
    python3 tests/uds_smoke.py rgb nir      # 双路

前提：petrel-pipe --cam <cam> 已启动（/run/petrel/pipe-<cam>.sock 在监听）。

覆盖：PING / STATS / SET_BOXES / REQUEST_FRAME / START_REC / STOP_REC，
并断言：
  - boxes_active 随 set_boxes 更新、clear 后归零（TTL 语义）
  - request_frame = 460800B 未画框 NV12（内容非全黑）
  - start_rec 建 .pid；stop_rec 产正式 .mp4（无 .incomplete/.pid 残留）
退出码 0 = 全 PASS。
"""
import json
import os
import socket
import struct
import sys
import time

PRT_SET_BOXES = 1
PRT_REQUEST_FRAME = 2
PRT_START_REC = 3
PRT_STOP_REC = 4
PRT_STATS = 5
PRT_PING = 6
SOCK_DIR = "/run/petrel"
NV12_SZ = 640 * 480 * 3 // 2

passed = 0
failed = 0


def check(name, cond, detail=""):
    global passed, failed
    if cond:
        passed += 1
        print("PASS %s %s" % (name, detail))
    else:
        failed += 1
        print("FAIL %s %s" % (name, detail))
    return cond


def sock_path(cam):
    return "%s/pipe-%s.sock" % (SOCK_DIR, cam)


def call(cam, msg_type, payload=None, raw=False, timeout=15):
    """发一帧，回 (type, payload)。raw=True 时 payload 为 bytes（REQUEST_FRAME）。"""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    try:
        s.connect(sock_path(cam))
        pl = json.dumps(payload or {}, separators=(",", ":")).encode("utf-8")
        s.sendall(struct.pack(">BI", msg_type, len(pl)) + pl)
        hdr = b""
        while len(hdr) < 5:
            c = s.recv(5 - len(hdr))
            if not c:
                raise ConnectionError("peer closed")
            hdr += c
        t, ln = struct.unpack(">BI", hdr)
        data = b""
        while len(data) < ln:
            c = s.recv(ln - len(data))
            if not c:
                raise ConnectionError("peer closed")
            data += c
        return t, (data if raw else (json.loads(data.decode("utf-8")) if data else {}))
    finally:
        s.close()


def stats(cam):
    t, r = call(cam, PRT_STATS)
    return r


def smoke(cam):
    print("=== smoke: %s (%s) ===" % (cam, sock_path(cam)))

    # PING
    t, r = call(cam, PRT_PING)
    check("ping", t == PRT_PING and r.get("ok"), str(r))

    # STATS 字段
    r = stats(cam)
    for f in ("cam", "running", "status", "frames_captured", "frames_encoded",
              "boxes_active", "stage_ms", "pipeline"):
        if not check("stats." + f, f in r, ""):
            return  # 关键字段缺失，后续无意义
    check("stats.pipeline=on", r["pipeline"] == "on")

    # SET_BOXES（2 框，长 TTL）-> boxes_active 更新
    t, r = call(cam, PRT_SET_BOXES,
                {"boxes": [{"x": 200, "y": 150, "w": 400, "h": 300},
                           {"x": 100, "y": 100, "w": 120, "h": 80}], "ttl_ms": 60000})
    check("set_boxes", t == PRT_SET_BOXES and r.get("ok") and r.get("boxes") == 2, str(r))
    time.sleep(0.5)
    r = stats(cam)
    check("boxes_active==2", r["boxes_active"] == 2, "got %s" % r["boxes_active"])

    # REQUEST_FRAME：460800B NV12，未画框，非全黑
    t, data = call(cam, PRT_REQUEST_FRAME, {"width": 640, "height": 480}, raw=True)
    ok_sz = (t == PRT_REQUEST_FRAME and len(data) == NV12_SZ)
    check("request_frame.size", ok_sz, "len=%d" % len(data))
    if ok_sz:
        nonzero = sum(1 for i in range(0, NV12_SZ, 997) if data[i] > 0)
        check("request_frame.content", nonzero > 20, "nonblack-sample=%d" % nonzero)

    # START_REC：立即建 .pid；录制 3s
    t, r = call(cam, PRT_START_REC, {"event": "smoke"})
    check("start_rec", t == PRT_START_REC and r.get("ok"), str(r))
    mp4_incomplete = r.get("file", "") if r.get("ok") else ""
    check("start_rec.incomplete_name", mp4_incomplete.endswith(".mp4.incomplete"), mp4_incomplete)
    time.sleep(3)
    pid_file = mp4_incomplete + ".pid"
    check("rec.pid_exists", os.path.exists(pid_file), pid_file)

    # STOP_REC：正式 .mp4 出现、无 .incomplete/.pid 残留
    t, r = call(cam, PRT_STOP_REC)
    check("stop_rec", t == PRT_STOP_REC and r.get("ok"), str(r))
    final = r.get("file", "") if r.get("ok") else ""
    time.sleep(0.5)   # rename 后给 ffmpeg finalize 留一点时间
    check("stop_rec.final_name", final.endswith(".mp4") and not final.endswith(".incomplete"), final)
    check("stop_rec.file_on_disk", os.path.exists(final) and os.path.getsize(final) > 0,
          "size=%d" % (os.path.getsize(final) if final and os.path.exists(final) else -1))
    check("stop_rec.no_incomplete", not os.path.exists(mp4_incomplete))
    check("stop_rec.no_pid", not os.path.exists(pid_file))
    check("stop_rec.bytes>0", (r.get("bytes") or 0) > 0, "bytes=%s dur_ms=%s"
          % (r.get("bytes"), r.get("duration_ms")))

    # CLEAR：空 boxes 立即清除
    t, r = call(cam, PRT_SET_BOXES, {"boxes": []})
    check("clear_boxes", t == PRT_SET_BOXES and r.get("ok") and r.get("boxes") == 0, str(r))
    time.sleep(0.5)
    r = stats(cam)
    check("boxes_active==0", r["boxes_active"] == 0, "got %s" % r["boxes_active"])


def main():
    cams = sys.argv[1:] or ["rgb"]
    for cam in cams:
        try:
            smoke(cam)
        except (ConnectionError, socket.error) as e:
            print("FAIL %s socket: %s（petrel-pipe --cam %s 是否已启动？）" % (cam, e, cam))
            return 1
        except (ValueError, KeyError) as e:
            print("FAIL %s protocol: %s" % (cam, e))
            return 1
    print("=== %d passed, %d failed ===" % (passed, failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
