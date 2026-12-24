# -*- coding: utf-8 -*-
"""petrel-ctrl — NAS SMB 同步服务 + 存储监控 + 系统 ntfy（PRD §6.3/§6.4/§7.1）。

单一职责（每相机 detector 管事件/录像；本进程管"录像->NAS"与系统告警）：
  1. 扫描 recordings 目录里**封装完成**的 .mp4（*.incomplete/.pid 忽略），
     入持久化队列（SQLite，重启不丢）。
  2. 按固定流水线同步（PRD §6.3 顺序）：
     上传 .part -> ls 验 size -> get 回读验 SHA-256 -> rename 正式名 ->
     确认远端存在 -> **删本地** -> 记 SYNCED。
     铁律：远端正式文件验证通过前，绝不删本地（PRD 禁止项）。
  3. 崩溃恢复：启动时把 UPLOADING/VERIFYING 的悬挂任务对账
     （远端正式 OK 则补 SYNCED 删本地；只有 .part 则删 .part 重传）。
  4. NAS 不可用：保留本地+任务，指数退避（10s 起 2x 上限 300s），
     恢复自动续传；不重复上传（rename 前 .part 重传即幂等覆盖）。
  5. 存储监控：录像盘低空间 ntfy 告警（dedup 1h）。
  6. 系统 ntfy：nas_offline / nas_recovered / low_storage / sync_backlog。

凭据：credentials.local.yaml（nas 段）→ /run/petrel/nas_auth.txt（600）。
Python 3.6 兼容，仅标准库 + common/ + 同目录 smb_sync.py。
"""
from __future__ import print_function
import argparse
import glob
import hashlib
import os
import signal
import sqlite3
import sys
import time
from datetime import datetime

_HERE = os.path.dirname(os.path.abspath(__file__))
_ROOT = os.path.abspath(os.path.join(_HERE, "..", ".."))
_COMMON = os.path.join(_ROOT, "src", "common")
for _p in (_ROOT, _HERE, _COMMON,
           os.path.join(_ROOT, "src")):
    if _p not in sys.path:
        sys.path.insert(0, _p)

import yaml  # noqa: E402
from ntfy_client import NtfyNotifier  # noqa: E402
from smb_sync import SmbClient  # noqa: E402

# ---------------------------------------------------------------- 队列状态
SQ_PENDING = "PENDING"
SQ_UPLOADING = "UPLOADING"
SQ_VERIFYING = "VERIFYING"
SQ_SYNCED = "SYNCED"
SQ_RETRY = "RETRY"
# P9.8（长稳事故 2026-12-13）终态：本地丢失且远端缺失的僵尸任务。
# 旧逻辑把这类任务永远留在 RETRY(next_retry_at=0)：take_next 恒取最小 id，
# 每 5s 吃掉唯一任务槽（attempts 8783 实证），饿死后 397 条真实 PENDING
# 三天零消化。LOST 不进任何活动状态查询（take_next/pending_count/stuck）。
SQ_LOST = "LOST"
_ACTIVE = (SQ_PENDING, SQ_UPLOADING, SQ_VERIFYING, SQ_RETRY)

# ---------------------------------------------------------------- 默认值
DEFAULTS = {
    "recording": {"dir": "/tmp/petrel-build/recs",
                  "formats": ["mp4"]},
    "nas": {"enabled": True, "ip": "", "smb_share": "", "smb_path": "",
            "target_dir": "petrel"},
    "ctrl": {"db": "/tmp/petrel-build/ctrl/sync_queue.db",
             "poll_sec": 5,
             "retry_base_sec": 10, "retry_max_sec": 300,
             "backlog_alert": 5,   # P8.7: 3->5，大文件传输期间瞬时排队不再误报
             "storage_warn_gb": 1.0,   # 剩余低于此值告警
             "storage_used_pct": 90,   # 或 使用率高于此值告警
             "verify_readback": True,  # SHA 回读验证（默认开；可关=只验 size）
             "local_retention": "delete",   # delete | keep
             "live_mirror_enabled": False,  # P8.5: 活动录像 .incomplete 实时镜像到 NAS live/（默认关）
             "live_mirror_interval_sec": 30, # 镜像周期（文件增长才重拷；整包重拷，smbclient 无断点续传）
             "live_mirror_subdir": "live",   # NAS 远端镜像子目录
            "file_age_guard_sec": 10},  # 只同步 mtime 超过此秒数的文件（避开 pipe finalize 竞态）
    "ntfy": {"enabled": False, "url": "", "topic": "",
             "dedup_window_sec": 300, "min_interval_sec": 30,
             "max_retries": 2},
}


def load_config(path):
    """与 detector 同款两层 YAML 子集解析 + 默认值合并。"""
    cfg = {}
    if path and os.path.exists(path):
        try:
            with open(path) as f:
                data = yaml.safe_load(f) or {}
            if isinstance(data, dict):
                cfg = data
        except Exception as e:
            print("[cfg] WARN: %s 解析失败(%r)，用默认值" % (path, e))
    for sec, kvs in DEFAULTS.items():
        s = cfg.get(sec) or {}
        for k, v in kvs.items():
            if k not in s:
                s[k] = v
        cfg[sec] = s
    return cfg


def _sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _now():
    return int(time.time())


# ================================================================ 同步队列
class SyncQueue(object):
    """SQLite 持久化队列。每状态变更即 commit（进程崩溃不丢状态）。"""

    def __init__(self, db_path, log):
        self.log = log
        d = os.path.dirname(db_path)
        if d and not os.path.isdir(d):
            os.makedirs(d)
        self.db = sqlite3.connect(db_path)
        self.db.execute("PRAGMA journal_mode=WAL")
        self.db.execute(
            "CREATE TABLE IF NOT EXISTS sync_tasks("
            " id INTEGER PRIMARY KEY AUTOINCREMENT,"
            " cam TEXT, local_path TEXT UNIQUE,"
            " remote_path TEXT, event_id TEXT,"
            " size INTEGER, sha256 TEXT,"
            " state TEXT, attempts INTEGER DEFAULT 0,"
            " next_retry_at INTEGER DEFAULT 0,"
            " error TEXT DEFAULT '',"
            " created_at INTEGER, updated_at INTEGER)")
        self.db.execute(
            "CREATE INDEX IF NOT EXISTS ix_state ON sync_tasks(state)")
        self.db.commit()

    def add(self, cam, local_path, remote_path, event_id, size, sha256):
        if not self.get_by_local(local_path):
            self.db.execute(
                "INSERT INTO sync_tasks(cam,local_path,remote_path,event_id,"
                " size,sha256,state,attempts,next_retry_at,error,created_at,"
                " updated_at) VALUES(?,?,?,?,?,?,?,0,0,'',?,?)",
                (cam, local_path, remote_path, event_id, size, sha256,
                 SQ_PENDING, _now(), _now()))
            self.db.commit()

    def get_by_local(self, local_path):
        c = self.db.execute(
            "SELECT * FROM sync_tasks WHERE local_path=?", (local_path,))
        r = c.fetchone()
        return dict(zip([d[0] for d in c.description], r)) if r else None

    def take_next(self):
        c = self.db.execute(
            "SELECT * FROM sync_tasks WHERE state IN (?,?,?) "
            " AND next_retry_at<=? ORDER BY id LIMIT 1",
            (SQ_PENDING, SQ_RETRY, SQ_UPLOADING, _now()))
        r = c.fetchone()
        if not r:
            return None
        return dict(zip([d[0] for d in c.description], r))

    def set_state(self, tid, state, error="", next_retry_at=0):
        self.db.execute(
            "UPDATE sync_tasks SET state=?, error=?, next_retry_at=?, "
            "updated_at=?, attempts=attempts+1 WHERE id=?",
            (state, error, next_retry_at, _now(), tid))
        self.db.commit()

    def clear_retry(self, tid):
        self.db.execute(
            "UPDATE sync_tasks SET next_retry_at=0, error='' WHERE id=?",
            (tid,))
        self.db.commit()

    def count_state(self, states):
        q = "SELECT COUNT(*) FROM sync_tasks WHERE state IN (%s)" % (
            ",".join("?" * len(states)),)
        return self.db.execute(q, states).fetchone()[0]

    def total_count(self):
        cur = self.db.execute("SELECT COUNT(*) FROM sync_tasks")
        return int(cur.fetchone()[0])

    def pending_count(self):
        return self.count_state((SQ_PENDING, SQ_RETRY, SQ_UPLOADING,
                                 SQ_VERIFYING))

    def stuck_tasks(self):
        c = self.db.execute(
            "SELECT * FROM sync_tasks WHERE state IN (?,?)",
            (SQ_UPLOADING, SQ_VERIFYING))
        return [dict(zip([d[0] for d in c.description], r))
                for r in c.fetchall()]


# ================================================================ 同步服务
class SyncService(object):
    def __init__(self, cfg, creds, log, notifier):
        self.cfg = cfg
        self.nas = cfg["nas"]
        self.ctrl = cfg["ctrl"]
        self.rec_dir = os.path.expanduser(cfg["recording"]["dir"])
        self.log = log
        self.ntfy = notifier
        self.smb = SmbClient(self.nas["ip"], self.nas["smb_share"],
                             creds.get("smb_username", ""),
                             creds.get("smb_password", ""),
                             rdir=self.nas.get("smb_path", ""), log=log)
        self.nas_ok = False
        self.nas_down_since = 0
        self.q = SyncQueue(os.path.expanduser(self.ctrl["db"]), log)
        # P8.5 live 镜像游标：local .incomplete 路径 -> (上次镜像 size, 时间戳)
        self._mirror_state = {}

    # ---------- NAS 连接
    def _connect_nas(self):
        if self.nas_ok:
            return True
        ok, detail = self.smb.connect()
        if ok:
            if self.nas_down_since:
                self.ntfy.system_silent("nas_recovered",   # P8.7: 静默送达
                                 "NAS 已恢复（断连 %ds）"
                                 % int(time.time() - self.nas_down_since),
                                 )
            self.nas_down_since = 0
            self.nas_ok = True
            self.log("NAS 已连接 %s/%s" % (self.nas["ip"],
                                           self.nas["smb_share"]))
        else:
            if not self.nas_down_since:
                self.nas_down_since = time.time()
                self.ntfy.system_silent("nas_offline",
                                 "NAS 不可用: %s" % detail)
            self.nas_ok = False
        return self.nas_ok

    # ---------- 扫描
    def scan(self):
        """封装完成的 .mp4 入队（忽略 .incomplete/.pid/0 字节）。"""
        added = 0
        if not os.path.isdir(self.rec_dir):
            return added
        age_guard = self.ctrl.get("file_age_guard_sec", 10)
        now = time.time()
        for pat in ("*.mp4",):
            for f in glob.glob(os.path.join(self.rec_dir, "*", "*", pat)):
                base = os.path.basename(f)
                if base.endswith(".incomplete") or base.endswith(".pid"):
                    continue
                if os.path.getsize(f) == 0:
                    continue
                # 文件年龄保护（P6 A14 实测竞态）：pipe 的 rename .incomplete
                # -> .mp4 是同步的，但录制收尾/moov 落盘可能滞后极短窗口；
                # 太新的文件下轮再扫（poll_sec=5，两三个 poll 周期后必扫到）。
                try:
                    age = now - os.path.getmtime(f)
                except OSError:
                    continue
                if age < age_guard:
                    continue
                if self.q.get_by_local(f):
                    continue
                cam = os.path.basename(os.path.dirname(os.path.dirname(f)))
                try:
                    sha = _sha256_file(f)
                except Exception as e:
                    self.log("scan 跳过 %s: %r" % (f, e))
                    continue
                remote = "%s/%s/%s/%s" % (
                    self.nas.get("target_dir", "petrel"), cam,
                    os.path.basename(os.path.dirname(f)), base)
                event_id = os.path.basename(f).rsplit("_", 1)[0]
                self.q.add(cam, f, remote, event_id, os.path.getsize(f), sha)
                added += 1
                self.log("入队 %s (%d B)" % (base, os.path.getsize(f)))
        return added

    # ---------- 崩溃恢复
    def recover(self):
        """启动对账：UPLOADING/VERIFYING 悬挂任务按远端实况收敛。
        铁律：本地删除只发生在 _finish（远端正式文件验证通过之后）。
        NAS 不可达时只重置状态，由 tick 退避重试（不删任何本地文件）。"""
        for t in self.q.stuck_tasks():
            self.log("恢复悬挂任务 id=%s state=%s %s"
                     % (t["id"], t["state"], t["local_path"]))
            if not os.path.exists(t["local_path"]):
                # 本地已不在：远端正式 OK 则补 SYNCED，否则 RETRY 等人工/重扫
                st, _ = self.smb.stat(t["remote_path"]) if self.nas_ok \
                    else (None, "")
                if st and st[0] is not None and st[0][0] == t["size"]:
                    self.q.set_state(t["id"], SQ_SYNCED)
                else:
                    self.q.set_state(t["id"], SQ_RETRY,
                                     error="local missing after crash")
                continue
            if not self.nas_ok:
                self.q.set_state(t["id"], SQ_PENDING,
                                 error="recover: nas offline, retry via tick")
                continue
            # 对账远端：正式文件已存在且 size 一致
            final, _ = self.smb.stat(t["remote_path"])
            if final and final[0] is not None and final[0][0] == t["size"]:
                if not self.ctrl["verify_readback"]:
                    self._finish(t, verified=True)   # 铁律路径内删本地
                    continue
            # 只有 .part（崩溃于上传/校验中）：删除重传（put 幂等覆盖）
            part, _ = self.smb.stat(t["remote_path"] + ".part")
            if part and part[0] is not None:
                self.smb.delete(t["remote_path"] + ".part")
                self.log("已删远端 .part，重传 %s" % t["local_path"])
            self.q.set_state(t["id"], SQ_PENDING, error="crash recovery")

    # ---------- 单任务流水线
    def _finish(self, t, verified):
        """远端已验证通过 -> SYNCED + 删本地（铁律满足）。"""
        self.q.set_state(t["id"], SQ_SYNCED)
        self._cleanup_live_mirror(t)
        if self.ctrl["local_retention"] == "delete":
            try:
                os.remove(t["local_path"])
                self.log("SYNCED 已删本地 %s" % t["local_path"])
            except OSError as e:
                self.log("WARN 删本地失败 %s: %r" % (t["local_path"], e))
        else:
            self.log("SYNCED (keep) %s" % t["local_path"])

    def _process(self, t):
        """跑一个任务；返回 True=有进展（SYNCED/进入退避）。"""
        if t["state"] in (SQ_PENDING, SQ_RETRY):
            if not os.path.exists(t["local_path"]):
                # P9.8（长稳事故 2026-12-13，A16 期间发现）：本地丢失对账。
                # 远端终稿已验证 -> 补 SYNCED（数据未丢，铁律仍满足：只在对
                # 远端验证后收敛）；否则终态 LOST（本地+远端皆失 = 数据已
                # 丢失，重试无意义，不再占任务槽），并 ntfy 人工知晓。
                # 旧实现无条件 RETRY(next_retry_at=0)：本地丢失+远端缺失的
                # 僵尸任务（id=400，attempts=8783 实证）每 5s 抢占
                # take_next 唯一槽位，其后 397 条 PENDING 三天零上传。
                if self.nas_ok:
                    st, _ = self.smb.stat(t["remote_path"])
                    if st and st[0] == t["size"]:
                        self.log("本地缺失但远端已验证 -> 补 SYNCED %s"
                                 % t["remote_path"])
                        self._cleanup_live_mirror(t)
                        self.q.set_state(t["id"], SQ_SYNCED,
                                         error="local missing; remote verified")
                        return True
                self.log("TASK LOST: 本地缺失且远端缺失 -> 终态 %s (%s)"
                         % (t["local_path"].rsplit("/", 1)[-1],
                            t["remote_path"]))
                self.ntfy.system_silent(
                    "sync_task_lost",
                    "同步任务丢失（本地+远端皆无）: %s" % t["remote_path"])
                self.q.set_state(t["id"], SQ_LOST,
                                 error="local+remote missing")
                # 2026-12-24 清理漏洞修复：LOST 任务（本地被删/丢失）同样要清
                # live/ 里的进行中镜像——此前只有 SYNCED 路径清，LOST 的 part
                # 永久残留（9.7GB 事件 151920Z 实证）。best-effort。
                self._cleanup_live_mirror(t)
                return True
            # 重算本地 sha（防文件被改动/损坏）
            try:
                sha = _sha256_file(t["local_path"])
                if sha != t["sha256"]:
                    self.log("本地文件已变化，重算 sha %s" % t["local_path"])
                    t["sha256"] = sha
                    t["size"] = os.path.getsize(t["local_path"])
            except Exception as e:
                self._backoff(t, "local read: %r" % e)
                return True
            self.q.set_state(t["id"], SQ_UPLOADING)
            self.log("上传 %s (%d B)" % (t["remote_path"], t["size"]))
        # ---- UPLOADING: put .part
        part = t["remote_path"] + ".part"
        ok, detail = self.smb.put(t["local_path"], part)
        if not ok:
            self._backoff(t, "put: %s" % detail)
            return True
        self.q.set_state(t["id"], SQ_VERIFYING)
        # ---- VERIFYING: size + sha
        st, _ = self.smb.stat(part)
        if not st or st[0] != t["size"]:
            self._backoff(t, "size mismatch remote=%s" % (st and st[0]))
            return True
        if self.ctrl["verify_readback"]:
            tmp = t["local_path"] + ".readback"
            ok, detail = self.smb.get(part, tmp)
            if ok:
                try:
                    rsha = _sha256_file(tmp)
                finally:
                    if os.path.exists(tmp):
                        os.remove(tmp)
                if rsha != t["sha256"]:
                    self._backoff(t, "sha mismatch")
                    return True
            else:
                self._backoff(t, "readback: %s" % detail)
                return True
        # rename .part -> final（同目录，原子）
        ok, detail = self.smb.rename(part, t["remote_path"])
        if not ok:
            self._backoff(t, "rename: %s" % detail)
            return True
        # 确认正式文件存在
        st, _ = self.smb.stat(t["remote_path"])
        if not st or st[0] != t["size"]:
            self._backoff(t, "final confirm failed")
            return True
        self._finish(t, verified=True)
        return True

    def _backoff(self, t, error):
        n = t["attempts"] + 1
        wait = min(self.ctrl["retry_base_sec"] * (2 ** (n - 1)),
                   self.ctrl["retry_max_sec"])
        self.q.set_state(t["id"], SQ_RETRY, error=error,
                         next_retry_at=_now() + wait)
        self.log("RETRY id=%s (%s) 下次 %ds 后: %s"
                 % (t["id"], t["local_path"].rsplit("/", 1)[-1], wait,
                    error))
        # 连续失败告警
        if n in (3, 10, 30):
            self.ntfy.system_silent(
                "sync_backlog",
                "同步失败 x%d: %s (%s)" % (n,
                                          t["local_path"].rsplit("/", 1)[-1],
                                          error))

    # ---------- P8.5 live 镜像（2026-12-09 用户要求：边录边同步 NAS）
    def _live_remote(self, local_inc):
        """本地 .incomplete 全路径 -> NAS live/ 镜像远端路径。

        P8.6（2026-12-09 用户要求）：未上载完成/进行中的录像命名
        *.part.mp4（而非终稿 *.mp4，也非 *.mp4.part）——
          - 以 .mp4 结尾：NAS 客户端按扩展名识别，fMP4 任何时刻可打开播放；
          - 与终稿 xxx.mp4 显式区分：live/ 目录里看到的 xxx.part.mp4
            就是"正在录、边录边同步"的文件，事件结束同步终稿后清理。
        """
        base = os.path.basename(local_inc)
        cam = os.path.basename(os.path.dirname(os.path.dirname(local_inc)))
        date = os.path.basename(os.path.dirname(local_inc))
        # 本地名 xxx.mp4.incomplete -> 进行中镜像名 xxx.part.mp4
        # （注意 outname 已含 .mp4，须先剥离再拼 .part.mp4，否则双重扩展）
        outname = base[:-len(".incomplete")]
        stem = (outname[:-len(".mp4")]
                if outname.endswith(".mp4") else outname)
        return "%s/%s/%s/%s/%s.part.mp4" % (
            self.nas.get("target_dir", "petrel"),
            self.ctrl.get("live_mirror_subdir", "live"),
            cam, date, stem)

    def mirror_live(self):
        """活动录像 .incomplete 周期性整包重拷到 NAS live/ 子目录。

        碎片化 MP4（moof+mdat 独立片段）任何时刻都可播放（P8.5 实证：正在
        录的 518MB 文件抽帧正常），NAS 侧即可回看正在发生的事件。
        - 整包重拷（smbclient 无断点续传），仅当文件自上次镜像**增长**且
          距上次 >= interval 才拷；put 直接覆盖 xxx.part.mp4（smbclient
          put 覆盖写，2026-12-09 连续多周期实测）。put 中断留截断 part
          由下周期重拷自愈（fMP4 已完成片段仍可播，尾段至多花屏）。
        - 纯旁路：不删/不改本地、不进主同步队列、失败只记日志下周期再来。
        - 写者（pipe）与拷贝者并发：拷的是增长中的文件，尾部可能有未写完的
          片段；fMP4 已完成的片段仍可播，尾部至多花屏——live 预览可接受。
        - 2026-12-24 起 live/ **只存进行中的 .part.mp4**（终稿不再镜像进
          live/，见 _cleanup_live_mirror 头注）；每周期附带兜底扫描删无主
          part 与历史终稿残留（见下方 active 集合逻辑）。
        """
        if not self.ctrl.get("live_mirror_enabled", False):
            return
        interval = self.ctrl.get("live_mirror_interval_sec", 30)
        if not os.path.isdir(self.rec_dir):
            return
        now = time.time()
        # 清理已 finalize/删除的游标
        for k in list(self._mirror_state.keys()):
            if not os.path.exists(k):
                del self._mirror_state[k]
        # 兜底扫描（2026-12-24 清理漏洞修复）：live/ 里的 .part.mp4 必须对应
        # 本地**正在录**的 .incomplete；本地已无（finalize/删除/LOST/手动删）
        # 则删远端 part。覆盖所有非 SYNCED 路径——此前 part 清理只挂在
        # SYNCED 上，LOST/手动删除的事件 part 永久残留（151920Z 9.7GB 实证）。
        # 每周期一次目录列表，目录小（每 cam/date 几个 part），开销可忽略。
        active = set()
        for _f in glob.glob(os.path.join(self.rec_dir, "*", "*",
                                         "*.mp4.incomplete")):
            _cam = os.path.basename(os.path.dirname(os.path.dirname(_f)))
            _date = os.path.basename(os.path.dirname(_f))
            _stem = os.path.basename(_f)[:-len(".mp4.incomplete")]
            active.add((_cam, _date, _stem + ".part.mp4"))
        try:
            for _cam in ("rgb", "nir"):
                _lcam = "%s/%s/%s" % (
                    self.nas.get("target_dir", "petrel"),
                    self.ctrl.get("live_mirror_subdir", "live"), _cam)
                # 日期目录以**远端**为准（本地目录已删但远端残留的也要清）
                _dates = self.smb.listdir(_lcam)
                if _dates is None:
                    continue
                for _date in _dates:
                    if not _date or _date.startswith("."):
                        continue
                    _lsub = _lcam + "/" + _date
                    entries = self.smb.listdir(_lsub)
                    if not entries:
                        continue
                    for _name in entries:
                        if _name.startswith("."):
                            continue
                        if _name.endswith(".mp4") and not _name.endswith(
                                ".part.mp4"):
                            # 终稿形态（P8.6r1 历史残留）：live/ 不再保留终稿
                            self.smb.delete(_lsub + "/" + _name)
                            self.log("live 历史终稿残留已删 %s/%s"
                                     % (_cam + "/" + _date, _name))
                        elif (_cam, _date, _name) not in active:
                            self.smb.delete(_lsub + "/" + _name)
                            self.log("live 无主 part 已删 %s/%s"
                                     % (_cam + "/" + _date, _name))
        except Exception as e:
            self.log("live 兜底扫描失败(忽略) %r" % (e,))
        for f in glob.glob(os.path.join(self.rec_dir, "*", "*",
                                        "*.mp4.incomplete")):
            if not f.endswith(".mp4.incomplete"):
                continue
            try:
                size = os.path.getsize(f)
            except OSError:
                continue
            if size == 0:
                continue
            prev = self._mirror_state.get(f)
            if prev is not None:
                if size <= prev[0]:
                    continue   # 无新增数据
                if (now - prev[1]) < interval:
                    continue   # 未到周期
            remote = self._live_remote(f)
            # P8.6r1（2026-12-09 用户要求）：put 直接覆盖 xxx.part.mp4，
            # 不留 .tmp 暂存名（smbclient put 对已存在目标是覆盖写，
            # 2026-12-09 连续多周期实测确认）。中断的 part 由下周期
            # 重拷自愈；live/ 目录任意时刻只出现 xxx.part.mp4。
            ok, detail = self.smb.put(f, remote)
            if not ok:
                self.log("live mirror put 失败 %s: %s（下周期重试）"
                         % (os.path.basename(f), detail))
                self._mirror_state[f] = (size, now)
                continue
            self._mirror_state[f] = (size, now)
            stem = os.path.basename(f)[:-len(".incomplete")]
            if stem.endswith(".mp4"):
                stem = stem[:-len(".mp4")]
            self.log("live mirror %s.part.mp4 (%d B)"
                     % (stem, size))

    def _cleanup_live_mirror(self, t):
        """事件收尾（SYNCED / LOST / 手动删除后对账）删 live 里的进行中镜像。
        best-effort，失败不影响主状态（残留由 mirror_live 兜底扫描清）。

        2026-12-24 起（用户定案）：live/ **只临时存 .part.mp4**（事件进行
        中的预览），终稿**不再**写进 live/（推翻 P8.6r1 的"终稿镜像进 live/"
        ——NAS 容量双倍、且 live/ 与归档目录内容混淆）。终稿只看归档目录
        nir/、rgb/。live/ 常态应为空。"""
        if not self.ctrl.get("live_mirror_enabled", False):
            return
        try:
            lp = t["local_path"]
            if not lp.endswith(".mp4"):
                return
            cam = os.path.basename(os.path.dirname(os.path.dirname(lp)))
            date = os.path.basename(os.path.dirname(lp))
            base = os.path.basename(lp)              # 终稿 xxx.mp4
            stem = (base[:-len(".mp4")]
                    if base.endswith(".mp4") else base)
            dirpref = "%s/%s/%s/%s/" % (
                self.nas.get("target_dir", "petrel"),
                self.ctrl.get("live_mirror_subdir", "live"),
                cam, date)
            # 删 live 残留（当前 part / 历史 .tmp / 双重扩展 bug 残留）
            removed = []
            for name in (dirpref + stem + ".part.mp4",
                         dirpref + stem + ".part.mp4.tmp",
                         dirpref + base + ".part.mp4"):
                st, _ = self.smb.stat(name)
                if st and st[0] is not None:
                    self.smb.delete(name)
                    removed.append(os.path.basename(name))
            if removed:
                self.log("live 进行中已清理 %s" % ", ".join(removed))
            self._mirror_state.pop(lp + ".incomplete", None)
        except Exception as e:
            self.log("live mirror 清理失败(忽略) %s: %r" % (
                t["local_path"], e))

    # ---------- 存储监控
    def check_storage(self):
        try:
            st = os.statvfs(self.rec_dir)
        except Exception:
            return
        free_gb = st.f_bavail * st.f_frsize / 1e9
        used_pct = (st.f_blocks - st.f_bfree) * 100.0 / max(st.f_blocks, 1)
        if free_gb < self.ctrl["storage_warn_gb"] or \
                used_pct > self.ctrl["storage_used_pct"]:
            self.ntfy.system_silent(
                "low_storage",
                "录像盘空间不足: 剩余 %.2f GB (使用率 %.0f%%)"
                % (free_gb, used_pct))

    # ---------- 主循环一步
    def tick(self):
        if not self.nas.get("enabled", True):
            return
        self.check_storage()
        self.scan()
        if not self._connect_nas():
            return
        # P8.5 live 镜像（NAS 已连接）
        self.mirror_live()
        # 积压告警
        pc = self.q.pending_count()
        if pc >= self.ctrl["backlog_alert"]:
            self.ntfy.system_silent("sync_backlog", "同步积压 %d 个文件" % pc)
        t = self.q.take_next()
        if t:
            self._process(t)


# ================================================================ selfcheck
def selfcheck(cfg, creds):
    fails = []

    def chk(name, fn):
        try:
            fn()
            print("  [OK] %s" % name)
        except Exception as e:
            fails.append(name)
            print("  [FAIL] %s: %r" % (name, e))

    def c1():
        import sqlite3  # noqa: F401
    def c2():
        import smb_sync  # noqa: F401
    def c3():
        import ntfy_client  # noqa: F401
    def c4():
        assert os.path.isdir(os.path.expanduser(cfg["recording"]["dir"])), \
            "recordings dir missing"
    def c5():
        nsec = creds.get("nas") or {}
        assert nsec.get("smb_username") and nsec.get("smb_password"), \
            "nas credentials missing in credentials.local.yaml (nas 段)"
    def c6():
        # cfg 在 main() 里已与凭据文件合并（ip/smb_share 来自 credentials.local）
        assert cfg["nas"].get("ip") and cfg["nas"].get("smb_share"), \
            "nas.ip/smb_share not configured (credentials.local.yaml nas 段?)"
    print("petrel-ctrl selfcheck:")
    chk("sqlite3", c1)
    chk("import smb_sync", c2)
    chk("import ntfy_client", c3)
    chk("recordings dir", c4)
    chk("nas credentials", c5)
    chk("nas config", c6)
    print("\nSELFRESULT: %s" % ("FAIL(%d)" % len(fails) if fails else "PASS"))
    return 0 if not fails else 1


def _make_notifier(cfg):
    from cred import load_credentials
    paths = [os.environ.get("PETREL_CRED_FILE"),
             os.path.join(_ROOT, "credentials.local.yaml"),
             "/tmp/petrel-build/credentials.local.yaml"]
    creds = {}
    for p in paths:
        if p and os.path.exists(p):
            creds = load_credentials(p)
            break
    nt = cfg["ntfy"]
    n = NtfyNotifier(url=nt.get("url", ""), topic=nt.get("topic", ""),
                     max_retries=nt.get("max_retries", 2),
                     enabled=bool(nt.get("enabled", False)))
    return n, creds


def acquire_singleton_lock(lock_path):
    """单实例锁（fcntl.flock 非阻塞）。防两个 ctrl 共享同一队列 DB 互相干扰
    （2026-12-07 崩溃测试实测踩坑：多个 stray 实例交叉恢复同一队列 + 孤儿
    smbclient 上传干扰，导致验证污染）。fd 存活到进程退出（kill -9 也会由
    内核自动释放 flock）。已被占用返回 None。"""
    import fcntl
    d = os.path.dirname(lock_path)
    if d and not os.path.isdir(d):
        os.makedirs(d)
    fd = os.open(lock_path, os.O_CREAT | os.O_RDWR, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        os.close(fd)
        return None
    os.ftruncate(fd, 0)
    os.write(fd, str(os.getpid()).encode("ascii"))
    return fd


def _line_buffered_stdout():
    """stdout 行缓冲（P8）。重定向到文件/journald 时 Python 默认全缓冲，
    心跳/入队/SYNCED 日志会在缓冲区攒够或进程退出才落盘——长稳实证 ctrl
    日志 10h 零字节（除缓冲外无其他输出）。行缓冲保证日志实时可见，
    排障时不丢时间线。3.6 兼容（sys.stdout.reconfigure 是 3.7+）。"""
    import io
    if hasattr(sys.stdout, "fileno"):
        try:
            sys.stdout = io.TextIOWrapper(
                sys.stdout.detach(), encoding=sys.stdout.encoding,
                errors=sys.stdout.errors, line_buffering=True)
        except Exception:
            pass


def main(argv):
    _line_buffered_stdout()
    ap = argparse.ArgumentParser(description="petrel-ctrl: NAS sync service")
    ap.add_argument("--config", default=os.path.join(
        _ROOT, "config", "config.example.yaml"))
    ap.add_argument("--once", action="store_true", help="只跑一轮（测试）")
    ap.add_argument("--selfcheck", action="store_true")
    args = ap.parse_args(argv)
    cfg = load_config(args.config)

    # 凭据合并：NAS 连接参数（ip/share/path/用户名/密码）全在
    # credentials.local.yaml（不入库，PRD §14.13）。凭据只**填充** config 缺省
    # 字段；config 里显式写的值优先（部署可覆盖/测试可指向别处）。
    notifier, creds = _make_notifier(cfg)
    for k in ("ip", "smb_share", "smb_path", "smb_username", "smb_password"):
        if cfg["nas"].get(k):
            continue
        v = (creds.get("nas") or {}).get(k)
        if v:
            cfg["nas"][k] = v
    if not cfg["nas"].get("smb_path"):
        cfg["nas"]["smb_path"] = "/"

    print("=" * 60)
    print("PETREL CTRL (NAS sync) - %s"
          % datetime.now().strftime("%Y-%m-%d %H:%M:%S"))
    print("  nas: %s  recordings: %s" % (cfg["nas"].get("ip", "?"),
                                         cfg["recording"]["dir"]))
    print("=" * 60)
    if args.selfcheck:
        return selfcheck(cfg, creds)

    # 单实例锁：另一个 ctrl 在跑（持有队列）→ 本实例退出 0（不抢队列、
    # 不重启循环）；锁文件放与队列 DB 同目录。
    lock_path = os.path.expanduser(cfg["ctrl"]["db"]) + ".lock"
    lock_fd = acquire_singleton_lock(lock_path)
    if lock_fd is None:
        print("petrel-ctrl: another instance holds %s -> exit (0)" % lock_path)
        return 0

    svc = SyncService(cfg, creds.get("nas") or {}, print, notifier)

    stop = {"run": True}
    signal.signal(signal.SIGTERM,
                  lambda s, f: stop.update(run=False))
    if svc.nas.get("enabled", True):
        svc.recover()
        svc._connect_nas()
    # P8 周期心跳（2026-12-07 长稳：稳态 10h 零日志，进程是否活着/健康
    # 只能事后靠 DB 反推。每 60s 一行：队列 pending/total、NAS 状态、
    # 录像盘剩余 GB、本次启动以来同步完成数。）
    t_last_beat = 0.0
    n_synced_since_boot = 0
    while stop["run"]:
        t0 = time.time()
        try:
            svc.tick()
        except Exception as e:
            print("tick error: %r" % e)
        if args.once:
            break
        if t0 - t_last_beat >= 60:
            t_last_beat = t0
            try:
                st = os.statvfs(svc.rec_dir)
                free_gb = st.f_bavail * st.f_frsize / 1e9
            except Exception:
                free_gb = -1.0
            print("[ctrl] cycle60s: pending=%d total=%d nas=%s disk_free=%.1fGB"
                  % (svc.q.pending_count(), svc.q.total_count(),
                     "ok" if svc.nas_ok else "down", free_gb))
        time.sleep(max(0.2, cfg["ctrl"]["poll_sec"] - (time.time() - t0)))
    print("petrel-ctrl exit (clean)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
