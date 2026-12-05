# -*- coding: utf-8 -*-
"""
petrel-ctrl — 事件控制器（P0 骨架）

职责（P4–P7 逐步实现）：
  1. 人员事件状态机：IDLE -> RECORDING -> WAITING_FOR_CLEAR -> FINALIZING
     （no-person timeout 可配，默认 15s；检测抖动由 pipe 侧 box TTL 承载）
  2. 录像生命周期：经 UDS 调 pipe 的 START_REC/STOP_REC；
     目录 recordings/<cam>/<YYYY-MM-DD>/<cam>_<eventid>_<startUTC>.mp4；元数据 JSON 伴随
  3. 本地存储管理：容量监控 + 低空间告警（未 SYNCED 文件不删）
  4. NAS 同步：SQLite 队列 PENDING->UPLOADING->VERIFYING->SYNCED（失败 RETRY 指数退避）
     事务式 SMB 上传：临时名 .<name>.part -> size 比对 -> SHA-256 远端回读 -> 原子 rename
     -> 写库 SYNCED -> 删本地。崩溃恢复：重启时对账远端正式文件
     （存在且 size+sha 一致 -> 直接 SYNCED；不一致 -> 清 .part 重传）。
  5. ntfy 告警：事件级去重 + 限频；系统类（detector/NPU 离线、低空间、同步积压）；
     失败仅记录，绝不影响采集/录像。

本文件当前为 P0 骨架：依赖自检 + 参数解析 + 就绪横幅 + 状态机常量固化。
"""
from __future__ import print_function
import argparse
import os
import sys

# 事件状态机（四态，P4 实现迁移逻辑；此处为单一事实源）
ST_IDLE = "IDLE"
ST_RECORDING = "RECORDING"
ST_WAITING_FOR_CLEAR = "WAITING_FOR_CLEAR"
ST_FINALIZING = "FINALIZING"
STATES = (ST_IDLE, ST_RECORDING, ST_WAITING_FOR_CLEAR, ST_FINALIZING)

# NAS 同步队列状态（D8 崩溃可恢复状态机，单一事实源）
SQ_PENDING = "PENDING"
SQ_UPLOADING = "UPLOADING"
SQ_VERIFYING = "VERIFYING"
SQ_SYNCED = "SYNCED"
SQ_RETRY = "RETRY"
SYNC_STATES = (SQ_PENDING, SQ_UPLOADING, SQ_VERIFYING, SQ_SYNCED, SQ_RETRY)


def load_config(path):
    if not path or not os.path.exists(path):
        return {}
    import yaml
    with open(path) as f:
        return yaml.safe_load(f) or {}


def selfcheck(cfg, verbose=True):
    """P0 运行时自检：依赖可导入 + 目录可写 + SQLite 可用。"""
    lines, ok = [], True
    for mod in ("yaml", "requests", "sqlite3", "hashlib"):
        try:
            __import__(mod)
            lines.append("import %s OK" % mod)
        except Exception as e:
            ok = False
            lines.append("import %s FAILED: %s" % (mod, e))

    base = cfg.get("base_dir", "/opt/petrel/data")
    recdir = os.path.join(base, "recordings")
    try:
        os.makedirs(recdir, exist_ok=True)
        lines.append("recordings dir OK: %s" % recdir)
    except Exception as e:
        ok = False
        lines.append("recordings dir FAILED: %s" % e)
    return ok, lines


def main(argv=None):
    ap = argparse.ArgumentParser(description="petrel-ctrl (event controller)")
    ap.add_argument("--config", default=None)
    ap.add_argument("--selfcheck", action="store_true")
    args = ap.parse_args(argv)

    cfg = load_config(args.config)

    print("petrel-ctrl: ready (P0 skeleton)")
    print("  event FSM : %s" % " -> ".join(STATES))
    print("  sync FSM  : %s" % " -> ".join(SYNC_STATES))
    print("  no-person timeout : %ss" % cfg.get("event", {}).get("no_person_timeout_sec", 15))
    print("  nas           : %s" % (cfg.get("nas", {}).get("server", "(unset)")) +
          (" (user %s)" % cfg["nas"].get("username", "?") if cfg.get("nas", {}).get("username") else ""))
    print("  ntfy          : %s" % cfg.get("ntfy", {}).get("url", "(unset)"))

    ok, lines = selfcheck(cfg)
    for l in lines:
        print("  selfcheck: %s" % l)

    if args.selfcheck:
        print("SELFCHK_OK" if ok else "SELFCHK_DEGRADED")
        return 0 if ok else 1

    # P4：在此启动 detector 事件监听 + 状态机 + 同步队列 + ntfy
    print("petrel-ctrl: P0 skeleton — no state machine running (P4 pending).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
