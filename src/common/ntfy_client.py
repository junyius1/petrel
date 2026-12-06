# -*- coding: utf-8 -*-
"""ntfy 告警客户端（纯标准库 urllib，py3.6 兼容；PRD §7）。

设计原则（PRD §7/§10）：
  - ntfy 不可用**绝不影响**采集/检测/录像/同步：所有 send 调用只记录失败，
    不抛异常到调用方，不无限阻塞（timeout + 有限重试）。
  - 事件级去重 + 限频：同一 (cam, kind) 在 dedup_window 内只发一次；
    同 topic 全局最短间隔 min_interval（避免多路同时告警刷屏）。
  - 调用方决定语义：人物事件（live.py）与系统告警（ctrl）都用本类。

ntfy 协议（https://docs.ntfy.sh/publish/）：
  POST {url}/{topic}，body = 消息文本，头 Title/Priority/Tags；
  访问令牌用 Authorization: Bearer <token>。
"""
from __future__ import print_function
import json
import socket
import time
import urllib.request
import urllib.error

DEFAULT_TIMEOUT = 5.0


class NtfyNotifier(object):
    def __init__(self, url, topic, token=None, timeout=DEFAULT_TIMEOUT,
                 max_retries=2, retry_base=0.5, enabled=True, log=None):
        self.url = (url or "").rstrip("/")
        self.topic = topic or "petrel"
        self.token = token or None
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

    def _do_post(self, title, message, priority, tags):
        """单次 POST。返回 (ok, reason)。"""
        data = message.encode("utf-8") if isinstance(message, str) else message
        req = urllib.request.Request(
            self.url + "/" + self.topic, data=data, method="POST")
        req.add_header("Content-Type", "text/plain; charset=utf-8")
        req.add_header("User-Agent", "petrel/1.0")
        if title:
            req.add_header("Title", title)
        if priority:
            req.add_header("Priority", priority)
        if tags:
            req.add_header("Tags", tags if isinstance(tags, str) else ",".join(tags))
        if self.token:
            req.add_header("Authorization", "Bearer " + self.token)
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as resp:
                code = getattr(resp, "getcode", lambda: 200)()
                return (200 <= int(code) < 300), "http %s" % code
        except urllib.error.HTTPError as e:
            return False, "HTTP %s %s" % (e.code, e.reason)
        except (urllib.error.URLError, socket.timeout, socket.error, OSError) as e:
            return False, repr(e)[:160]

    def send(self, title, message, priority="default", tags=None,
             dedup_key=None, dedup_window=60.0, min_interval=30.0,
             now=None):
        """发送告警。返回 (sent, reason)。永不抛异常、不无限阻塞。
        dedup_key 非 None 时在 dedup_window 内重复发送被跳过（去重）。"""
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
        # 有限重试（0.5s / 1.0s 退避；总阻塞 <= timeout*(1+retries)+退避）
        ok, reason = False, "no-attempt"
        for attempt in range(self.max_retries + 1):
            if attempt:
                time.sleep(self.retry_base * attempt)
            ok, reason = self._do_post(title, message, priority, tags)
            if ok:
                break
        if ok:
            self.sent_count += 1
            self._last_global = time.time()
            if dedup_key is not None:
                self._last_by_key[dedup_key] = self._last_global
            self.log("ntfy SENT title=%r prio=%s" % (title, priority))
        else:
            self.fail_count += 1
            self.log("ntfy FAIL (not retrying further) title=%r: %s" % (title, reason))
        return ok, reason

    # ---- 便捷构造（语义固定，调用方少传参）----
    def event_start(self, cam, n_persons, top_conf, event_id):
        return self.send(
            "Petrel: person detected [%s]" % cam,
            "%d person(s) detected at %s (top conf %.2f). Event %s started; recording."
            % (n_persons, time.strftime("%Y-%m-%d %H:%M:%S"), top_conf or 0.0, event_id),
            priority="high", tags="running",
            dedup_key="ev_start_%s" % cam, dedup_window=300.0, min_interval=10.0)

    def event_end(self, cam, duration_s, event_id, file_name=None):
        return self.send(
            "Petrel: person gone [%s]" % cam,
            "Person event %s ended after %.0fs.%s" % (
                event_id, duration_s,
                (" Recording: %s" % file_name) if file_name else ""),
            priority="default", tags="white_check_mark",
            dedup_key="ev_end_%s" % cam, dedup_window=60.0, min_interval=5.0)

    def system(self, kind, message, priority="default", tags=None):
        """系统类告警（NAS 离线/恢复、低空间、同步积压、detector 离线）。
        kind 参与去重键。"""
        return self.send(
            "Petrel: %s" % kind, message, priority=priority, tags=tags,
            dedup_key="sys_%s" % kind, dedup_window=600.0, min_interval=30.0)
