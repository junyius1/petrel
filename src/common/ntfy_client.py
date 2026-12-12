# -*- coding: utf-8 -*-
"""ntfy 告警客户端（纯标准库 urllib，py3.6 兼容；PRD §7）。

设计原则（PRD §7/§10）：
  - ntfy 不可用**绝不影响**采集/检测/录像/同步：所有 send 调用只记录失败，
    不抛异常到调用方，不无限阻塞（timeout + 有限重试）。
  - 事件级去重 + 限频：同一 (cam, kind) 在 dedup_window 内只发一次；
    同 topic 全局最短间隔 min_interval（避免多路同时告警刷屏）。
  - 调用方决定语义：人物事件（live.py）与系统告警（ctrl）都用本类。

  ntfy 协议（https://docs.ntfy.sh/publish/）：
    POST {url}/{topic}，body = 消息文本，头 Title/Priority/Tags。
    本部署目标为设备自建 ntfy（无认证、无公共配额），不带访问令牌。
"""
from __future__ import print_function
import queue
import socket
import threading
import time
import urllib.request
import urllib.error

DEFAULT_TIMEOUT = 5.0
MAX_QUEUE = 32


def _hdr(value):
    """把 HTTP 头值收敛为 latin-1 安全字符串。

    urllib/http.client 的头一律按 latin-1 编码；若 Title/Tags 里带中文、emoji
    等非 latin-1 字符，putheader 会抛 UnicodeEncodeError，崩掉 ntfy worker 线程
    并丢失整条告警（P8.7 实测：NPU AUTO REBOOT 中文标题触发，设备该报警时反而
    静默无告警）。策略：latin-1 范围（0x00-0xFF）原样保留，其余替换为 '?'。
    告警正文 body 仍走 UTF-8（见 _do_post），信息不丢，只有头退化为 ASCII。"""
    if not isinstance(value, str):
        value = str(value)
    return value.encode("latin-1", "replace").decode("latin-1")


class _Job(object):
    __slots__ = ("title", "message", "priority", "tags", "ts")

    def __init__(self, title, message, priority, tags, ts):
        self.title, self.message = title, message
        self.priority, self.tags, self.ts = priority, tags, ts


class NtfyNotifier(object):
    """异步发送：send() 只做 dedup/限频预检（微秒级）+ 入队后立即返回，
    HTTP POST 与有限重试在守护 worker 线程内执行——ntfy 宕机时**不阻塞
    调用方**（P6 A14 实测：同步版在不可达端点阻塞检测主循环 10-27s）。
    队列有界，满则丢弃并计数（告警可丢，主路径不可卡）。"""
    def __init__(self, url, topic, timeout=DEFAULT_TIMEOUT,
                 max_retries=2, retry_base=0.5, enabled=True, log=None):
        self.url = (url or "").rstrip("/")
        self.topic = topic or "petrel"
        self.timeout = timeout
        self.max_retries = max(0, int(max_retries))
        self.retry_base = retry_base
        self.enabled = bool(enabled)
        self.log = log or (lambda m: None)
        self._last_by_key = {}      # dedup_key -> ts
        self._last_global = 0.0     # 全局限频
        self.sent_count = 0
        self.fail_count = 0
        self.dedup_skip_count = 0
        self.dropped_count = 0      # 队列满丢弃
        self._queue = queue.Queue(maxsize=MAX_QUEUE)
        self._inflight = 0          # worker 已取出、尚在发送中的 job 数
        self._worker = None
        self._wlock = threading.Lock()

    def _do_post(self, title, message, priority, tags):
        """单次 POST。返回 (ok, reason)。"""
        data = message.encode("utf-8") if isinstance(message, str) else message
        req = urllib.request.Request(
            self.url + "/" + self.topic, data=data, method="POST")
        req.add_header("Content-Type", "text/plain; charset=utf-8")
        req.add_header("User-Agent", "petrel/1.0")
        # 头一律过 _hdr() 收敛为 latin-1 安全；body 保持 UTF-8（ntfy 文档
        # charset=utf-8）。标题/标签里的中文会被降级为 '?'——可接受的代价，
        # 换来"任何内容都不崩、告警必达"（正文 UTF-8 仍带完整中文信息）。
        if title:
            req.add_header("Title", _hdr(title))
        if priority:
            req.add_header("Priority", _hdr(priority))
        if tags:
            req.add_header("Tags", _hdr(tags if isinstance(tags, str) else ",".join(tags)))
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as resp:
                code = getattr(resp, "getcode", lambda: 200)()
                return (200 <= int(code) < 300), "http %s" % code
        except urllib.error.HTTPError as e:
            return False, "HTTP %s %s" % (e.code, e.reason)
        except (urllib.error.URLError, socket.timeout, socket.error, OSError) as e:
            return False, repr(e)[:160]
        except Exception as e:
            # 兜底：任何编码/协议层意外（历史上 UnicodeEncodeError 正是从这里
            # 漏出去、杀死 worker 线程导致告警静默丢失）降级为一次失败记录。
            return False, "unexpected: %r" % (e,)

    def send(self, title, message, priority="default", tags=None,
             dedup_key=None, dedup_window=60.0, min_interval=30.0,
             now=None):
        """入队发送。返回 (queued, reason)。永不抛异常、**不阻塞**（HTTP 与有限
        重试在守护 worker 线程内；ntfy 宕机不卡调用方——P6 A14 实测同步版会
        阻塞检测主循环 10-27s）。dedup_key 非 None 时 dedup_window 内重复被
        跳过（去重）。队列有界（MAX_QUEUE），满则丢弃并计数（告警可丢，
        主路径不可卡）。"""
        if not self.enabled or not self.url:
            return False, "disabled"
        now = now if now is not None else time.time()
        if dedup_key is not None:
            last = self._last_by_key.get(dedup_key, 0.0)
            if now - last < dedup_window:
                self.dedup_skip_count += 1
                return False, "dedup (%.0fs < %.0fs)" % (now - last, dedup_window)
        if now - self._last_global < min_interval:
            self.dedup_skip_count += 1
            return False, "rate-limited (%.0fs < %.0fs)" % (now - self._last_global, min_interval)
        # 入队即标记 dedup/限频窗口（而非投递成功后）：窗口内重复告警
        # 不再入队，避免 ntfy 宕机时 worker 队列被同一告警灌满。
        if dedup_key is not None:
            self._last_by_key[dedup_key] = now
        self._last_global = now
        job = _Job(title, message, priority, tags, now)
        try:
            self._queue.put_nowait(job)
        except queue.Full:
            self.dropped_count += 1
            self.log("ntfy queue FULL, dropped title=%r" % (title,))
            return False, "queue-full"
        self._ensure_worker()
        return True, "queued"

    def _ensure_worker(self):
        with self._wlock:
            if self._worker is None or not self._worker.is_alive():
                t = threading.Thread(target=self._worker_loop)
                t.daemon = True          # 不阻塞进程退出；未发完的告警可丢
                t.name = "ntfy-worker"
                self._worker = t
                t.start()

    def _worker_loop(self):
        while True:
            job = self._queue.get()
            if job is None:
                return
            self._inflight += 1
            try:
                # 有限重试（0.5s / 1.0s 退避；阻塞只发生在 worker 线程）
                ok, reason = False, "no-attempt"
                for attempt in range(self.max_retries + 1):
                    if attempt:
                        time.sleep(self.retry_base * attempt)
                    ok, reason = self._do_post(job.title, job.message,
                                               job.priority, job.tags)
                    if ok:
                        break
                if ok:
                    self.sent_count += 1
                    self._last_global = time.time()
                    self.log("ntfy SENT title=%r prio=%s" % (job.title, job.priority))
                else:
                    self.fail_count += 1
                    self.log("ntfy FAIL (not retrying further) title=%r: %s"
                             % (job.title, reason))
            except Exception as e:
                # 兜底：单条 job 的任何意外（编码/日志/统计）只计失败，
                # 绝不杀死 worker 线程（否则后续告警全部静默丢失）。
                self.fail_count += 1
                try:
                    self.log("ntfy WORKER-EXC title=%r: %r"
                             % (getattr(job, "title", "?"), e))
                except Exception:
                    pass
            finally:
                self._inflight -= 1

    def flush(self, timeout=10.0):
        """阻塞至队列排空**且无 in-flight job**或超时（测试/关停收尾用）。

        历史上只查 queue.empty()：worker 可能已 get() 走最后一条 job 却还没
        发完，flush 便提前返回——AUTO REBOOT 场景下进程紧接着 exit，最后一条
        告警（往往是最关键的那条）没发出去。现在同时等 _inflight 归零。"""
        t0 = time.time()
        while time.time() - t0 < timeout:
            if self._queue.empty() and self._inflight == 0:
                return True
            time.sleep(0.05)
        return False

    # ---- 便捷构造（语义固定，调用方少传参）----
    # 震动策略（P8.7，2026-12-10 用户要求"只看到人才震动"）：
    #   high = 手机长震动 + 声音：person detected（人事件开始）、
    #          detector crash / RSS guard（设备进程要重启，用户保留震动）
    #   low  = 无震动无声音，通知静默进抽屉（仍送达，不是不发）：
    #          person gone、全部系统类告警
    # 消息无字体颜色字段（Android 通知不渲染颜色），person 消息用
    # red_circle tag 让 App 在标题前拼 🔴 作为"红色"视觉标识。
    def event_start(self, cam, n_persons, top_conf, event_id):
        return self.send(
            "Petrel: person detected [%s]" % cam,
            "%d person(s) detected at %s (top conf %.2f). Event %s started; recording."
            % (n_persons, time.strftime("%Y-%m-%d %H:%M:%S"), top_conf or 0.0, event_id),
            priority="high", tags="running,red_circle",
            dedup_key="ev_start_%s" % cam, dedup_window=300.0, min_interval=10.0)

    def event_end(self, cam, duration_s, event_id, file_name=None):
        return self.send(
            "Petrel: person gone [%s]" % cam,
            "Person event %s ended after %.0fs.%s" % (
                event_id, duration_s,
                (" Recording: %s" % file_name) if file_name else ""),
            priority="low", tags="white_check_mark",
            dedup_key="ev_end_%s" % cam, dedup_window=60.0, min_interval=5.0)

    def system(self, kind, message, priority="default", tags=None):
        """系统类告警（NAS 离线/恢复、低空间、同步积压、detector 离线）。
        kind 参与去重键。"""
        return self.send(
            "Petrel: %s" % kind, message, priority=priority, tags=tags,
            dedup_key="sys_%s" % kind, dedup_window=600.0, min_interval=30.0)

    def system_silent(self, kind, message, tags=None):
        """系统类告警（静默送达）：P8.7——用户"只看到人才震动"，系统告警
        priority=low（Android 无震动/无声音，通知进抽屉）。消息照常发送。"""
        return self.system(kind, message, priority="low", tags=tags)
