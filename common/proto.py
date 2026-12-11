"""
Petrel NVR V1 — UDS 协议（单一事实源，Python 侧）

与 common/proto.h 同步（枚举与 socket 命名由 tests/test_proto_sync.py 校验；
payload 语义以本文件为事实源，C 侧 uds_server.c 实现需与此一致）。
消息帧：
    1 byte type | 4 BE u32 length | payload(JSON 或裸二进制, 见各 type)

response payload 约定：{"ok": true|false, "error": str(仅失败), ...各 type 字段}

各 type 请求/应答（P3 定稿，与 src/pipe/uds_server.c 实测对齐）：
  PING           请求: {}
                 应答: {"ok": true}
  STATS          请求: {}
                 应答: {"ok": true, cam, running, status, frames_captured,
                        frames_dropped, reconnects, errors, fps_avg,
                        last_frame_age_ms, watchdog_ms, reconnect_interval_ms,
                        width, height, fps_target, devpath,
                        frames_encoded, frames_decoded_hw,
                        stage_ms:{decode, rga, encode}, boxes_active,
                        pipeline}
  SET_BOXES      请求: {"boxes": [{"x":int,"y":int,"w":int,"h":int}],
                          "ttl_ms": int(可选, 默认 1000)}
                 坐标为**当前采集/录像分辨率**像素（PRD 2026-12-06 后为 640x480，
                 检测器输入与视频同分辨率 → 坐标恒等映射）；pipe 侧按 ttl_ms 持有，
                 过期自动停止绘制。空 boxes = 立即清除全部框。
                 应答: {"ok": true, "boxes": int, "ttl_ms": int}
  REQUEST_FRAME  请求: {"width": 640, "height": 480}（仅支持 640x480）
                 应答: **裸 NV12 二进制**（非 JSON），640*480*3/2 = 460800 字节。
                 内容为最近一帧**未画框**的 RGA 降采样帧（detector 干净输入）。
                 失败（管线未就绪/尚无帧）时回 JSON {"ok": false, "error": ...}。
  START_REC      请求: {"event": str(可选, 默认 "rec")}
                 应答: {"ok": true, "file": str(正式 .mp4 路径)}
  STOP_REC       请求: {}
                 应答: {"ok": true, "file": str, "bytes": int(raw H.264 字节),
                        "duration_ms": int}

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
PRT_REQUEST_OVERLAY = 7

PRT_SOCKET_DIR = "/run/petrel"

_HEADER = struct.Struct(">BI")  # type(1B) + length(4B BE)

#: request_frame 正常应答的裸 NV12 字节数（640x480 NV12）
REQUEST_FRAME_NV12_SIZE = 640 * 480 * 3 // 2

#: request_overlay 正常应答 = 8B ts_v4l2_ns(BE) + 8B ts_realtime_ns(BE) + NV12
REQUEST_OVERLAY_HDR_SIZE = 16
REQUEST_OVERLAY_SIZE = REQUEST_OVERLAY_HDR_SIZE + REQUEST_FRAME_NV12_SIZE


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


def recv_msg_raw(sock):
    """读一帧 -> (type, payload bytes)。用于二进制应答（REQUEST_FRAME 裸 NV12）。
    调用方自行判断 payload 是否为 JSON（失败应答仍是 JSON）。"""
    t, ln = _HEADER.unpack(recv_exact(sock, _HEADER.size))
    return t, (recv_exact(sock, ln) if ln else b"")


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

    def request_frame(self, width=640, height=480, timeout=None):
        """拉最新未画框帧。成功返回 NV12 bytes（REQUEST_FRAME_NV12_SIZE 字节），
        失败抛 PipeError。"""
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(timeout or self.timeout)
        try:
            s.connect(socket_path(self.cam))
            s.sendall(encode(PRT_REQUEST_FRAME, {"width": width, "height": height}))
            t, data = recv_msg_raw(s)
            if t != PRT_REQUEST_FRAME:
                raise ProtocolError("type mismatch: sent %d got %d"
                                    % (PRT_REQUEST_FRAME, t))
            if len(data) != REQUEST_FRAME_NV12_SIZE:
                resp = json.loads(data.decode("utf-8")) if data else {}
                raise PipeError(resp.get("error", "bad frame payload"), resp)
            return data
        finally:
            s.close()

    def request_overlay(self, timeout=None):
        """拉最新**绘框后** 640x480 NV12（V1.1 RTSP，Probe-3/P9.6）。
        成功返回 16B 头 (ts_v4l2_ns u64be + ts_realtime_ns u64be, ns 直存)
        + 460800B NV12，共 REQUEST_OVERLAY_SIZE 字节；失败抛 PipeError。"""
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(timeout or self.timeout)
        try:
            s.connect(socket_path(self.cam))
            s.sendall(encode(PRT_REQUEST_OVERLAY, {}))
            t, data = recv_msg_raw(s)
            if t != PRT_REQUEST_OVERLAY:
                raise ProtocolError("type mismatch: sent %d got %d"
                                    % (PRT_REQUEST_OVERLAY, t))
            if len(data) != REQUEST_OVERLAY_SIZE:
                resp = json.loads(data.decode("utf-8")) if data else {}
                raise PipeError(resp.get("error", "bad overlay payload"), resp)
            return data
        finally:
            s.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        return False


class PipeError(Exception):
    def __init__(self, msg, resp=None):
        super(PipeError, self)
        self.msg = msg
        self.resp = resp or {}

    def __str__(self):
        return "PipeError(%s): %s" % (self.cam if hasattr(self, "cam") else "", self.msg)


class ProtocolError(Exception):
    pass
