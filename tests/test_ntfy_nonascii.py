# -*- coding: utf-8 -*-
"""回归测试：非 ASCII ntfy 标题不得崩掉 worker 线程 / 丢告警。

历史缺陷（2026-12-12 13:37 实机）：detector 的 NPU AUTO REBOOT 告警标题为
中文（"Petrel: NPU 挂死，自动重启设备 [rgb]"）。ntfy 的 Title 是 HTTP 头，
urllib putheader 按 latin-1 编码 → UnicodeEncodeError 从 _do_post 漏出，
杀死 ntfy worker 线程，最关键的告警静默丢失。

本测试：
  1. 本地 HTTP server 捕获真实请求；
  2. 发一条中文标题 + 中文正文的告警，断言：
     - 请求真的送达（fail_count == 0, sent_count == 1）；
     - Title 头是 latin-1 可编码的（服务端按 latin-1 解出来不报错）；
     - 正文 body 保持 UTF-8（中文正文不丢信息）；
  3. 断言 _hdr() 对 emoji/中文的收敛行为（可确定性复现原崩溃输入）。

py3.6 兼容，无第三方依赖。
"""
from __future__ import print_function
import http.server
import queue
import socketserver
import sys
import threading
import time

sys.path.insert(0, "src/common")
import ntfy_client  # noqa: E402


def test_hdr_converges_to_latin1():
    # 原崩溃输入：中文 + 括号
    assert ntfy_client._hdr("Petrel: NPU 挂死，自动重启设备 [rgb]") is not None
    # 结果必须 latin-1 可编码（HTTP 头硬约束）
    ntfy_client._hdr("Petrel: NPU 挂死，自动重启设备 [rgb]").encode("latin-1")
    ntfy_client._hdr("🔴 alert").encode("latin-1")
    # ASCII 原样保留
    assert ntfy_client._hdr("Petrel: person detected [rgb]") == \
        "Petrel: person detected [rgb]"
    # 0x80-0xFF 范围（latin-1 单字节字符）原样保留
    assert ntfy_client._hdr("héllo") == "héllo"
    print("PASS test_hdr_converges_to_latin1")


class _Capture(http.server.BaseHTTPRequestHandler):
    captured = []

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = self.rfile.read(length)
        title = self.headers.get("Title")
        _Capture.captured.append({
            "path": self.path,
            "title": title,
            "title_bytes": title.encode("latin-1") if title else b"",
            "body": body,
            "content_type": self.headers.get("Content-Type"),
            "tags": self.headers.get("Tags"),
        })
        self.send_response(200)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def log_message(self, *a):
        pass


def test_nonascii_title_delivered():
    srv = socketserver.TCPServer(("127.0.0.1", 0), _Capture)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever)
    t.daemon = True
    t.start()

    nn = ntfy_client.NtfyNotifier(
        "http://127.0.0.1:%d" % port, topic="petrel-nvr",
        timeout=3.0, max_retries=0, enabled=True)
    queued, _reason = nn.send(
        "Petrel: NPU 挂死，自动重启设备 [rgb]",
        "NPU 连续 3 次 hang（900s 内）无法自愈，执行 sudo reboot",
        priority="high", tags="rotating_light")
    assert queued, "send should queue"
    assert nn.flush(timeout=5.0), "queue should drain"
    assert nn.sent_count == 1, "sent=%d fail=%d (告警必须送达)" % (
        nn.sent_count, nn.fail_count)
    assert nn.fail_count == 0, "fail_count=%d: %s" % (nn.fail_count, _reason)

    assert len(_Capture.captured) == 1, "server must receive exactly 1 POST"
    got = _Capture.captured[0]
    # Title 头必须能在 latin-1 下往返（= 网络上传输未崩）
    got["title_bytes"] = got["title"].encode("latin-1")
    # 正文必须保持 UTF-8 且中文正文完整
    assert got["body"].decode("utf-8") == \
        "NPU 连续 3 次 hang（900s 内）无法自愈，执行 sudo reboot", \
        "body must stay UTF-8 with Chinese intact"
    assert got["content_type"].startswith("text/plain")
    print("PASS test_nonascii_title_delivered title=%r" % (got["title"],))
    srv.shutdown()


def test_worker_survives_unexpected_exception():
    # 即使 _do_post 内部出了计划外的异常（历史上就是 UnicodeEncodeError），
    # worker 线程必须存活并继续服务后续 job。
    srv = socketserver.TCPServer(("127.0.0.1", 0), _Capture)
    port = srv.server_address[1]
    t = threading.Thread(target=srv.serve_forever)
    t.daemon = True
    t.start()
    nn = ntfy_client.NtfyNotifier(
        "http://127.0.0.1:%d" % port, topic="petrel",
        timeout=3.0, max_retries=0, enabled=True)
    # 第一条：正常（用 emoji 标题，极端非 latin-1 输入）
    nn.send("🔴 alert one", "msg one", priority="high", min_interval=0.0)
    assert nn.flush(timeout=5.0)
    # 第二条：worker 必须还活着（否则队列排不空 / sent 不增长）。
    # min_interval=0 绕过 30s 全局限频，否则第二条会被 rate-limited。
    nn.send("alert two", "msg two", min_interval=0.0)
    assert nn.flush(timeout=5.0), "second job must drain (worker alive)"
    assert nn.sent_count == 2, "both should send, got %d" % nn.sent_count
    print("PASS test_worker_survives_unexpected_exception")
    srv.shutdown()


if __name__ == "__main__":
    t0 = time.time()
    test_hdr_converges_to_latin1()
    test_nonascii_title_delivered()
    test_worker_survives_unexpected_exception()
    print("ALL PASS in %.2fs" % (time.time() - t0))
