# -*- coding: utf-8 -*-
"""
Petrel NVR V1 — UDS 协议（单一事实源，Python 侧）

与 common/proto.h 同步。消息帧：
    1 byte type | 4 BE u32 length | payload(JSON, UTF-8)

response payload 约定：{"ok": true|false, "error": str(仅失败), ...各 type 字段}

各 type payload 字段（V1 定稿）：
  SET_BOXES    请求: {"cam": str, "boxes": [{"x":int,"y":int,"w":int,"h":int,"conf":float}]}
               坐标为 1024x768 录像分辨率像素；pipe 侧按 box_ttl_sec 持有，过期自动清除。
               空 boxes = 立即清除全部框。
  REQUEST_FRAME 请求: {"cam": str, "w": 640, "h": 480}
               应答: {"ok":true, "cam":str, "w":int, "h":int, "frame": b64(NV12 紧凑), "ts": int(µs)}
  START_REC    请求: {"cam": str, "event_id": str, "start_utc": str}
               应答: {"ok":true, "file": str(正式路径)}
  STOP_REC     请求: {"cam": str}
               应答: {"ok":true, "file": str, "size": int, "duration_ms": int}
  STATS        请求: {"cam": str}
               应答: {"ok":true, "fps":float, "dropped":int, "reconnects":int,
                       "enc_queue":int, "last_frame_age_ms":int}
  PING         请求: {}   应答: {"ok":true, "uptime_s":float}

socket 路径：/run/petrel/pipe-<cam>.sock （cam ∈ {rgb, nir}）
"""

import json
import struct
import socket

PRT_SET_BOXES     = 1
PRT_REQUEST_FRAME = 2
PRT_START_REC     = 3
PRT_STOP_REC      = 4
PRT_STATS         = 5
PRT_PING          = 6

PRT_SOCKET_DIR = "/run/petrel"

_HEADER = struct.Struct(">BI")  # type(1B) + length(4B BE)


def socket_path(cam):
    return "%s/pipe-%s.sock" % (PRT_SOCKET_DIR, cam)


def encode(msg_type, payload):
    """msg_type(int) + payload(dict) -> bytes（一个完整帧）"""
    data = json.dumps(payload, separators=(",", ":")).encode("utf-8")
    return _HEADER.pack(msg_type, len(data)) + data


def recv_exact(sock, n):
    buf = b""
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("peer closed")
        buf += chunk
    return buf


def recv_msg(sock):
    """读一帧 -> (type, payload dict)"""
    t, ln = _HEADER.unpack(recv_exact(sock, _HEADER.size))
    data = recv_exact(sock, ln) if ln else b""
    return t, (json.loads(data.decode("utf-8")) if data else {})


class PipeClient(object):
    """同步 UDS 客户端：每个请求独立连接（pipe 侧无状态会话，简单可靠）。

    用法：
        with PipeClient("rgb", timeout=5.0) as c:
            r = c.call(PRT_STATS, {})
            assert r["ok"]
    """

    def __init__(self, cam, timeout=5.0):
        self.cam = cam
        self.timeout = timeout

    def _one(self, msg_type, payload):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(self.timeout)
        try:
            s.connect(socket_path(self.cam))
            s.sendall(encode(msg_type, payload))
            t, resp = recv_msg(s)
            if t != msg_type:
                raise ProtocolError("type mismatch: sent %d got %d" % (msg_type, t))
            return resp
        finally:
            s.close()

    def call(self, msg_type, payload):
        resp = self._one(msg_type, payload)
        if not resp.get("ok"):
            raise PipeError(resp.get("error", "unknown pipe error"), resp)
        return resp


class PipeError(Exception):
    def __init__(self, msg, resp=None):
        super(PipeError, self)
        self.msg = msg
        self.resp = resp or {}

    def __str__(self):
        return "PipeError(%s): %s" % (self.cam if hasattr(self, "cam") else "", self.msg)


class ProtocolError(Exception):
    pass
