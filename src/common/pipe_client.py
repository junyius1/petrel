# -*- coding: utf-8 -*-
"""
pipe_client — petrel-pipe UDS 客户端（detector/ctrl/验收脚本共用）

与 common/proto.py 同一帧协议。P1 提供 stats/ping；P3 补 set_boxes/request_frame/
start_rec/stop_rec。
"""
import json
import os
import socket
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "common"))
import proto  # noqa: E402

_HDR = struct.Struct(">BI")


class PipeError(Exception):
    pass


def _send(sock, mtype, payload=b""):
    sock.sendall(_HDR.pack(mtype, len(payload)) + payload)


def _recv_full(sock, n):
    buf = b""
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise PipeError("connection closed mid-frame")
        buf += chunk
    return buf


def _request(sock_path, mtype, payload=b"", timeout=10.0):
    if not os.path.exists(sock_path):
        raise PipeError("socket %s not present (petrel-pipe running?)" % sock_path)
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    try:
        s.connect(sock_path)
        _send(s, mtype, payload)
        hdr = _recv_full(s, _HDR.size)
        rtype, rlen = _HDR.unpack(hdr)
        body = _recv_full(s, rlen) if rlen else b""
    finally:
        s.close()
    obj = json.loads(body.decode("utf-8")) if body else {}
    if not obj.get("ok", False):
        raise PipeError("pipe error (%s): %s" % (rtype, obj.get("error", "unknown")))
    obj["type"] = rtype
    return obj


def stats(sock_path, timeout=10.0):
    return _request(sock_path, proto.PRT_STATS, timeout=timeout)


def ping(sock_path, timeout=5.0):
    return _request(sock_path, proto.PRT_PING, timeout=timeout)


def set_boxes(sock_path, boxes, ttl_ms=1000, timeout=10.0):
    """P3 使用。boxes: [{x,y,w,h}] 像素坐标（1024x768 录像坐标系）。"""
    payload = json.dumps({"boxes": boxes, "ttl_ms": ttl_ms}).encode("utf-8")
    return _request(sock_path, proto.PRT_SET_BOXES, payload, timeout=timeout)


def request_frame(sock_path, width=640, height=480, timeout=15.0):
    """P3 使用。返回最新帧 NV12 字节（width*height*3/2）。"""
    payload = json.dumps({"width": width, "height": height}).encode("utf-8")
    rtype, rlen = None, None
    # request_frame 的应答帧 payload 是裸 NV12 二进制（非 JSON），单独处理
    if not os.path.exists(sock_path):
        raise PipeError("socket %s not present" % sock_path)
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    try:
        s.connect(sock_path)
        _send(s, proto.PRT_REQUEST_FRAME, payload)
        hdr = _recv_full(s, _HDR.size)
        rtype, rlen = _HDR.unpack(hdr)
        data = _recv_full(s, rlen) if rlen else b""
    finally:
        s.close()
    if rtype != proto.PRT_REQUEST_FRAME:
        try:
            obj = json.loads(data.decode("utf-8"))
        except Exception:
            obj = {}
        raise PipeError("request_frame failed: %s" % obj.get("error", "type=%s" % rtype))
    return data


if __name__ == "__main__":
    cam = sys.argv[1] if len(sys.argv) > 1 else "rgb"
    cmd = sys.argv[2] if len(sys.argv) > 2 else "stats"
    sp = os.path.join(proto.PRT_SOCKET_DIR, "pipe-%s.sock" % cam)
    try:
        if cmd == "ping":
            print("PING_OK", ping(sp))
        elif cmd == "stats":
            print(json.dumps(stats(sp), indent=2, sort_keys=True))
        else:
            print("unknown cmd %s (ping|stats)" % cmd)
            sys.exit(2)
    except PipeError as e:
        print("PIPE_ERROR: %s" % e)
        sys.exit(1)
