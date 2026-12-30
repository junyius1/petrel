#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
petrel-detector live — P4 起活帧检测 + 事件状态机 + 自动录像
（V1.2 2026-12-18：录像触发 = 像素变动；YOLO 降为画框 + 人员告警）

每相机一个常驻进程（与 petrel-pipe 对称，事件两路独立，PRD §4.1）：
    python3 live.py --cam rgb --config <cfg>
    python3 live.py --cam nir --config <cfg>

轮询循环（检测周期自节流 2–5 fps，无需外部定时器）：
    request_frame（干净 NV12 640x480，未画框）
      -> 像素变动检测（V1.2，在 Y 平面做，不依赖 YOLO）：
           背景模型（alpha 缓慢更新）+ 逐像素差分阈值
           -> 变动像素比例 ratio
           -> 录像事件状态机（PRD §4.2）：
               IDLE --ratio>=trigger--> RECORDING（start_rec,
                   event_id=motion_<北京时间>_<seq>）
               RECORDING --ratio>=end--> 刷新 last_active
               RECORDING --ratio<end--> WAITING_FOR_CLEAR（继续录像，
                   开始无变动倒计时）
               WAITING_FOR_CLEAR --ratio>=end--> RECORDING（重置）
               WAITING_FOR_CLEAR --无变动 >= no_motion_timeout_sec-->
                   stop_rec -> IDLE；事件时长 < min_event_sec 时删除
                   录像文件（防抖触发，PRD event.min_event_sec）
                   任意录制态 --持续 >= max_event_sec--> stop_rec
                       (reason=max_duration, 保留文件) -> IDLE 滚动新段
                       （PRD V1.3 §4.3，防持续活动单文件失控）
      -> NV12 -> RGB（numpy 向量化，BT.601 limited，检测用途色度近似）
      -> YOLO 推理（onnx ~470-590ms CPU / rknn ~13ms NPU）+ person 解码
      -> 坐标映射到视频分辨率 + clamp 到帧内
      -> set_boxes（ttl_ms=2000：检测断流时框 2s 内自动消失）
      -> 人员告警状态机（V1.2：独立于录像，只发 ntfy，不驱动 start/stop）：
           NONE --有人--> ALERTING
           ALERTING --无人--> WAITING
           WAITING --无人 >= no_alert_timeout_sec--> NONE（发 person_end）

验证模式（场景无人时打通全链路）：
    --replay <npz>...  帧源换静态帧（RGB NHWC），其余全走真实 UDS
        （set_boxes/start_rec/stop_rec 都打到活着的 petrel-pipe），
        状态机用虚拟时钟：每帧推进 --replay-step-sec（默认 1.0s），
        15s 无变动/无人超时在几秒真实时间内走完。
    --selftest   NV12<->RGB 往返误差 + 人员/像素变动状态机脚本断言
        + clamp 边界 + 像素变动判定，不需要设备/NPU/pipe，
        主机可跑（python3 + numpy）。

设备依赖：numpy + ctypes + PyYAML（设备自带）。Python 3.6 兼容
（无 f-string、无 capture_output、无 walrus）。
"""
from __future__ import print_function

import argparse
import json
import os
import signal
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
COMMON = os.path.abspath(os.path.join(HERE, "..", "..", "common"))
sys.path.insert(0, HERE)       # rknn_bind / decode_yolo / main
sys.path.insert(0, COMMON)     # proto

DET_W = 640
DET_H = 480
BOX_TTL_MS = 2000              # 检测断流容忍：框 2s 内自动清除


# ----------------------------------------------------------------------------
# 日志
# ----------------------------------------------------------------------------
def make_log(cam):
    def log(msg):
        line = "[%s] %s %s" % (cam, time.strftime("%Y-%m-%dT%H:%M:%S"), msg)
        sys.stderr.write(line + "\n")
        sys.stderr.flush()
    return log


# ----------------------------------------------------------------------------
# NV12 -> RGB
# ----------------------------------------------------------------------------
def nv12_to_rgb(nv12, w, h):
    """NV12（Y: h*w + 交错 UV: h/2 行 × w 字节）-> (h, w, 3) uint8 RGB。
    BT.601 limited range 整数近似（与 ffmpeg nv12->rgb24 同系数 298/516/208/409，
    误差 <2/255，检测用途足够）。numpy 全向量化，无逐像素 Python 循环。"""
    import numpy as np
    y = np.frombuffer(nv12, dtype=np.uint8, count=h * w).reshape(h, w).astype(np.int16)
    # UV 平面：h/2 行 × w 字节（每行 w/2 个 U + w/2 个 V 交错）-> (h/2, w/2, 2)
    uv = np.frombuffer(nv12, dtype=np.uint8, offset=h * w,
                       count=(h // 2) * w).reshape(h // 2, w // 2, 2)
    # UV 最近邻 2x 上采样（先 y 后 x）。
    # 注意：必须 int32——numpy 1.13（设备）int16 数组 × 标量保持 int16，
    # 409*vc 中间值 ~45808 溢出回绕（曾致解码全 0 假象）。
    u = np.repeat(np.repeat(uv[:, :, 0].astype(np.int32), 2, axis=0), 2, axis=1)
    v = np.repeat(np.repeat(uv[:, :, 1].astype(np.int32), 2, axis=0), 2, axis=1)
    yc = y.astype(np.int32) - 16
    uc = u - 128
    vc = v - 128
    r = (298 * yc + 409 * vc + 128) >> 8
    g = (298 * yc - 100 * uc - 208 * vc + 128) >> 8
    b = (298 * yc + 516 * uc + 128) >> 8
    return np.stack([r, g, b], axis=-1).clip(0, 255).astype(np.uint8)


def rgb_to_nv12(rgb, w, h):
    """RGB -> NV12（selftest 往返验证用）。BT.601 limited range，
    系数与 nv12_to_rgb 的 298/409/208/516 解码对精确互逆。"""
    import numpy as np
    # int32：numpy 1.13 下 int16 数组 × 标量保持 int16，129*255 溢出（同 nv12_to_rgb）
    rgb = rgb.astype(np.int32)
    # limited range：Y 16..235，U/V 16..240（中心 128）
    y = (((66 * rgb[:, :, 0]) + (129 * rgb[:, :, 1]) + (25 * rgb[:, :, 2]) + 128) >> 8) + 16
    u = (((-38 * rgb[:, :, 0]) - (74 * rgb[:, :, 1]) + (112 * rgb[:, :, 2]) + 128) >> 8) + 128
    v = (((112 * rgb[:, :, 0]) - (94 * rgb[:, :, 1]) - (18 * rgb[:, :, 2]) + 128) >> 8) + 128
    out = np.empty(h * w + (h // 2) * (w // 2) * 2, dtype=np.uint8)
    out[:h * w] = y.clip(0, 255).ravel()
    uv = np.empty((h // 2, w // 2, 2), dtype=np.uint8)
    uv[:, :, 0] = u[::2, ::2].clip(0, 255)
    uv[:, :, 1] = v[::2, ::2].clip(0, 255)
    out[h * w:] = uv.ravel()
    return out


# ----------------------------------------------------------------------------
# 像素变动检测（PRD V1.2 §4.1）：录像触发，与 YOLO 解耦
# ----------------------------------------------------------------------------
PA_NONE = "PA_NONE"            # 人员告警状态机（只发 ntfy，不驱动录像）
PA_ALERTING = "PA_ALERTING"
PA_WAITING = "PA_WAITING"


class MotionDetector(object):
    """逐帧灰度变动检测：自适应背景（EMA）+ 逐像素差分。

    背景模型（PRD §4.1"参考帧策略"选定的稳健方案）：
      - background 为下采样灰度 float32，指数滑动平均（alpha 越小基线越稳）。
      - **只更新非变动像素**（运动目标区冻结）：运动目标不被吸收 -> 持续运动
        期间持续判定为"有变动"；静止背景（含 IR 补光/自动曝光的全局亮度变化）
        被 EMA 全局吸收 -> 不产生持续的误触发（PRD A07b 误触发抑制）。
      - **内容静止吸收**（2026-12-30 背景锁死事故）：纯"冻结变动像素"有一个
        死角——场景发生一次大变化（人走过/IR 跳变）后，与旧背景差 >diff 的
        静止区域永远被标"变动"、永远不进 EMA -> 恒定 ratio 持续误录
        （12-30 NIR 实证：18.9% 恒定、45 分钟、person=0、画面静止）。对策：
        变动像素若**内容**连续 bg_stability_sec 秒不变（帧间差 <= bg_noise_
        thresh，只有传感器噪声）-> 判定为静止场景而非运动 -> 恢复 EMA 吸收，
        背景数十秒内收敛到真实场景，ratio 回落，垃圾事件正常收尾。代价（已
        确认接受）：人站立超过 stability 窗口会并入背景（一动立刻重新产生
        变动；YOLO 人员告警通道不受影响）。
      - 空房间 = 基线；人进入 = 相对基线的持续变动；人离开 = 回落基线 = 无变动。
    on_frame(y, w, h) 每帧一次，y = 灰度 (h,w)（直接取 NV12 的 Y 平面，省 CPU）。
    返回变动像素比例 (0.0-1.0)：|y-bg| > diff_thresh 的像素占比。
    downsample>1 时在下采样灰度上算（比例语义不变，省 CPU，写入日志）。
    numpy 全向量化（设备 numpy 1.13 兼容，无逐像素 Python 循环）。"""

    def __init__(self, diff_thresh, alpha, downsample=1, log=None,
                 stability_sec=15.0, noise_thresh=8.0, now_fn=None):
        self.diff_thresh = float(diff_thresh)
        self.alpha = float(alpha)
        self.downsample = max(1, int(downsample))
        self.log = log or (lambda m: None)
        # 内容静止吸收（见类 docstring）。now_fn 仅做时间戳比较（无 sleep），
        # 时钟回拨只会让"静止时长"虚增 -> 背景提前收敛到当前场景，无害。
        self.stability_sec = float(stability_sec)
        self.noise_thresh = float(noise_thresh)
        self._now = now_fn or time.time
        self._bg = None
        self._prev = None            # 上一帧灰度（内容静止判据的参照）
        self._last_change = None     # 每像素"最近一次内容变化"时刻
        self._last_ratio = 0.0

    def last_ratio(self):
        """最近一次 on_frame 的变动像素比例（监控/报表用；未初始化 = 0）。"""
        return self._last_ratio

    def rebaseline(self):
        """重置背景模型（相机断流恢复后调用）：outage 期间场景/光照可能已
        变化，用旧背景判定会产生一次性尖峰误报。下一帧 on_frame 重建基线
        （返回 0.0，不触发）。同时清内容静止判据的参照帧/变化时刻表。"""
        self._bg = None
        self._prev = None
        self._last_change = None
        self._last_ratio = 0.0

    def on_frame(self, y, w, h):
        import numpy as np
        d = self.downsample
        if d > 1:
            y = y[:h - h % d, :w - w % d].reshape(h // d, d, w // d, d)
            y = y.mean(axis=(1, 3))
        yg = y.astype("float32")
        now = self._now()
        if self._bg is None or self._bg.shape != yg.shape:
            self._bg = yg.copy()
            self._prev = yg.copy()
            self._last_change = np.full(yg.shape, now, dtype="float32")
            self.log("motion baseline init size=%dx%d downsample=%d "
                     "diff_thresh=%d alpha=%.2f stability=%.0fs noise=%.0f"
                     % (yg.shape[1], yg.shape[0], d,
                        int(self.diff_thresh), self.alpha,
                        self.stability_sec, self.noise_thresh))
            self._last_ratio = 0.0
            return 0.0
        diff = np.abs(yg - self._bg)
        changed = diff > self.diff_thresh
        ratio = float(changed.mean())
        # 背景更新：非变动区照常 EMA；变动区里"内容持续静止"的像素（见类
        # docstring）恢复 EMA 吸收，打破"锁死变动永不收敛"的死角。
        dprev = np.abs(yg - self._prev)
        moved = dprev > self.noise_thresh
        stable = changed & (~moved) & (
            (now - self._last_change) >= self.stability_sec)
        a = self.alpha
        upd = (~changed) | stable
        if upd.any():
            self._bg[upd] += a * (yg[upd] - self._bg[upd])
        if moved.any():
            self._last_change[moved] = now
        self._prev = yg.copy()
        self._last_ratio = ratio
        return ratio


# ----------------------------------------------------------------------------
# 事件状态机（PRD §4.2）
# ----------------------------------------------------------------------------
ST_IDLE = "IDLE"
ST_RECORDING = "RECORDING"
ST_WAITING = "WAITING_FOR_CLEAR"
ST_FINALIZING = "FINALIZING"   # 概念态：stop_rec 同步返回后直接回 IDLE


class PersonEventState(object):
    """纯逻辑状态机：不碰 I/O。now_fn 注入时钟（live=realtime，replay=虚拟）。
    on_detection(has_person) 每帧一次，返回动作列表：
        [("start_rec", event_id)] / [("stop_rec", reason)] / []
    reason ∈ {"clear", "too_short"}（too_short 由调用方删除录像文件）。"""

    def __init__(self, no_person_timeout_s, min_event_s, now_fn, log, cam):
        self.timeout = float(no_person_timeout_s)
        self.min_event = float(min_event_s)
        self.now = now_fn
        self.log = log
        self.cam = cam
        self.state = ST_IDLE
        self.last_seen = None
        self.rec_start = None
        self.seq = 0

    def _event_id(self, now):
        self.seq += 1
        # 北京时间（设备 TZ=Asia/Shanghai，无 DST）；"Z" 仅保持文件名格式，
        # 不代表 UTC
        return "person_%s_%d" % (time.strftime("%Y%m%dT%H%M%SZ",
                                               time.localtime(now)), self.seq)

    def on_detection(self, has_person):
        now = self.now()
        actions = []
        if has_person:
            if self.state == ST_IDLE:
                self.state = ST_RECORDING
                self.rec_start = now
                self.last_seen = now
                eid = self._event_id(now)
                self.log("EVENT START %s (no_person_timeout=%.0fs)" % (eid, self.timeout))
                actions.append(("start_rec", eid))
            else:
                if self.state == ST_WAITING:
                    self.log("EVENT RESUME (person re-appeared, timer reset)")
                self.state = ST_RECORDING
                self.last_seen = now
        else:
            if self.state == ST_RECORDING:
                self.state = ST_WAITING
                self.log("no person -> WAITING_FOR_CLEAR (keep recording %.0fs)"
                         % self.timeout)
            elif self.state == ST_WAITING:
                idle = now - self.last_seen
                if idle >= self.timeout:
                    dur = now - self.rec_start
                    reason = "clear" if dur >= self.min_event else "too_short"
                    self.log("EVENT END reason=%s (idle=%.1fs, dur=%.1fs)"
                             % (reason, idle, dur))
                    actions.append(("stop_rec", reason))
                    self.state = ST_IDLE
                    self.last_seen = None
                    self.rec_start = None
        return actions


# ----------------------------------------------------------------------------
# 坐标：检测分辨率 -> 视频分辨率 + clamp
# ----------------------------------------------------------------------------
def clamp_boxes(vboxes, w, h, min_size=2, min_area=0, min_wh=0, max_wh=0,
                zones=None):
    """vboxes: [(x,y,ww,hh,score)]（视频分辨率浮点）-> set_boxes 请求体。
    截断到 [0,w)x[0,h)，小于 min_size 的退化框丢弃。

    误检过滤（P5 NIR 标定，PRD detector.box_filter）：
      zones   排除区列表 [[x1,y1,x2,y2],...]：框**中心**落入任一区即丢弃。
              这是本场景唯一可靠判别（实测依据见下）。
      min_area / min_wh / max_wh  可选的次级几何过滤（0=关）。

    标定实测（2026-12-06，120 帧 NIR 空房间实况 sweep + 16 帧人物 sweep）：
      右缘灯/三脚架 FP 的 area[6472,10077]、wh[0.23,0.40]、conf[0.287,0.668]
      三者都与真实人物**重叠**（真人最窄 67x160 area≈10.8k、wh≈0.38 落在
      FP 带内）——单凭面积/宽高比/置信度都无法分离（曾按 area=9000/
      min_wh=0.30 调参，空房间仍 10 次误触发，已证伪）。唯一完美判别是
      **空间位置**：FP 框中心全部聚在右下角（center x∈[611,619],
      y∈[388,398]，55/55 落入角区），37 个人物框 0/37 落入——FP 是固定在
      右缘灯/三脚架的静态误检区，用配置化排除区消除。"""
    zones = zones or []
    out = []
    for x, y, ww, hh, _sc in vboxes:
        x1 = max(0, int(round(x)))
        y1 = max(0, int(round(y)))
        x2 = min(w, int(round(x + ww)))
        y2 = min(h, int(round(y + hh)))
        cw, ch = x2 - x1, y2 - y1
        if cw < min_size or ch < min_size:
            continue
        if min_area and cw * ch < min_area:
            continue
        if min_wh and (cw / float(ch)) < min_wh:
            continue
        if max_wh and (cw / float(ch)) > max_wh:
            continue
        cx = (x1 + x2) / 2.0
        cy = (y1 + y2) / 2.0
        in_zone = False
        for z in zones:
            if z[0] <= cx <= z[2] and z[1] <= cy <= z[3]:
                in_zone = True
                break
        if in_zone:
            continue
        out.append({"x": x1, "y": y1, "w": cw, "h": ch})
    return out


class MotionEventState(object):
    """纯逻辑状态机（PRD V1.2 §4.2 像素变动事件）：录像由运动比例驱动，
    与 YOLO 人员检测**解耦**（YOLO 只管画框与人员 ntfy，见 PersonAlertState）。
    on_motion(ratio) 每帧一次（ratio=变动像素比例 0.0-1.0），返回动作列表：
        [("start_rec", event_id)] / [("stop_rec", reason)] / []
    结束双阈值（PRD §4.2）：ratio < end_thresh 才开始计 no_motion 超时，
    回到 [end_thresh, trigger) 区间只暂停计时（WAITING_FOR_CLEAR），
    再次 >= trigger 则重置计时。
    max_event_s（PRD V1.3 §4.3，>0 生效）：事件最长时长上限——持续活动场景
    （motion 长期高于阈值，人/物在画面内不离开）不再产生"永不结束"的单一
    录像（2026-12-24 实证：15h/9.7GB 孤儿，期间零同步 + 本地盘写满）。
    到点强制 stop_rec(reason=max_duration，保留文件正常入队同步)；运动仍在
    则下一帧直接 start 新事件 = 滚动分段，漏帧间隙 <1 个检测间隔。"""

    def __init__(self, trigger, end_thresh, no_motion_s, min_event_s,
                 now_fn, log, cam, confirm_n=1, max_event_s=0.0):
        self.trigger = float(trigger)
        self.end_thresh = float(end_thresh)
        self.timeout = float(no_motion_s)
        self.min_event = float(min_event_s)
        # <=0 = 不启用（旧行为，向后兼容）
        self.max_event = float(max_event_s)
        self.now = now_fn
        self.log = log
        self.cam = cam
        # V1.3 连续帧确认（噪声抑制）：IDLE 下需连续 confirm_n 帧 ratio>=trigger
        # 才进入 RECORDING（单帧尖峰=传感器噪声/闪光不触发）。confirm_n=1
        # = 旧行为（向后兼容）。确认延迟 = (confirm_n-1) 个检测间隔（默认
        # 250ms 下 1 帧 = +250ms），事件前预卷（recording.prebuffer_sec）
        # 完全吸收该延迟。已在 RECORDING 后不受此限（见 on_motion）。
        self.confirm_n = max(1, int(confirm_n))
        self._confirm = 0
        self.state = ST_IDLE
        self.last_motion = None
        self.rec_start = None
        self.seq = 0

    def _event_id(self, now):
        self.seq += 1
        # 北京时间（设备 TZ=Asia/Shanghai，无 DST）；"Z" 仅保持文件名格式，
        # 不代表 UTC
        return "motion_%s_%d" % (time.strftime("%Y%m%dT%H%M%SZ",
                                               time.localtime(now)), self.seq)

    def on_motion(self, ratio):
        now = self.now()
        actions = []
        # 事件最长时长（V1.3 §4.3）：到点强制收尾。保留文件（reason !=
        # too_short -> do_actions 不删除），正常入队同步；若运动仍在，
        # 下一帧 ratio>=trigger 会从 IDLE 直接 start 新事件（滚动分段）。
        if (self.max_event > 0 and self.state != ST_IDLE
                and self.rec_start is not None
                and now - self.rec_start >= self.max_event):
            dur = now - self.rec_start
            self.log("MOTION EVENT STOP reason=max_duration (dur=%.0fs >= "
                     "max_event=%.0fs, ratio=%.1f%%; roll to next segment)"
                     % (dur, self.max_event, ratio * 100))
            actions.append(("stop_rec", "max_duration"))
            self.state = ST_IDLE
            self.last_motion = None
            self.rec_start = None
            self._confirm = 0
            # 本帧 ratio 继续走下方分支：运动仍在 -> 同帧内直接起新事件
        if ratio >= self.trigger:
            if self.state == ST_IDLE:
                # V1.3 连续帧确认：累计连续 >= trigger 的帧数，满 confirm_n
                # 才启动（单帧尖峰不触发）。
                self._confirm += 1
                if self._confirm >= self.confirm_n:
                    self.state = ST_RECORDING
                    self.rec_start = now
                    self.last_motion = now
                    eid = self._event_id(now)
                    self.log("MOTION EVENT START %s (ratio=%.1f%% >= "
                             "trigger=%.1f%%, confirm=%d/%d, "
                             "no_motion_timeout=%.0fs)"
                             % (eid, ratio * 100, self.trigger * 100,
                                self._confirm, self.confirm_n, self.timeout))
                    actions.append(("start_rec", eid))
            else:
                if self.state == ST_WAITING:
                    self.log("MOTION EVENT RESUME (ratio=%.1f%% >= trigger, "
                             "timer reset)" % (ratio * 100,))
                self.state = ST_RECORDING
                self.last_motion = now
        else:
            # ratio < trigger（含中间区 [end, trigger)）：IDLE 下确认计数
            # 归零（连续语义被打破）。
            if self.state == ST_IDLE:
                self._confirm = 0
            if ratio < self.end_thresh:
                if self.state == ST_RECORDING:
                    self.state = ST_WAITING
                    self.log("low motion (ratio=%.1f%% < end=%.1f%%) -> "
                             "WAITING_FOR_CLEAR (keep recording %.0fs)"
                             % (ratio * 100, self.end_thresh * 100,
                                self.timeout))
                elif self.state == ST_WAITING:
                    idle = now - self.last_motion
                    if idle >= self.timeout:
                        dur = now - self.rec_start
                        reason = "clear" if dur >= self.min_event else "too_short"
                        self.log("MOTION EVENT END reason=%s (idle=%.1fs, "
                                 "dur=%.1fs, last_ratio=%.1f%%)"
                                 % (reason, idle, dur, ratio * 100))
                        actions.append(("stop_rec", reason))
                        self.state = ST_IDLE
                        self.last_motion = None
                        self.rec_start = None
        return actions


class PersonAlertState(object):
    """YOLO 人员**告警**状态机（V1.2：录像触发已移交 MotionEventState，
    本类只管 ntfy 人员通知，不再驱动 start_rec/stop_rec）。
    on_detection(has_person) 每帧一次，返回事件边界动作：
        [("person_start", event_id)] / [("person_end", event_id)] / []
    结束条件与录像解耦：连续 no_alert_s 无人（独立于运动事件是否仍在进行）。"""

    def __init__(self, no_alert_s, now_fn, log, cam):
        self.timeout = float(no_alert_s)
        self.now = now_fn
        self.log = log
        self.cam = cam
        self.state = PA_NONE
        self.last_seen = None
        self.ev_start = None
        self.seq = 0
        self._last_eid = "?"

    def _event_id(self, now):
        self.seq += 1
        # 北京时间（设备 TZ=Asia/Shanghai，无 DST）；"Z" 仅保持文件名格式，
        # 不代表 UTC
        return "person_%s_%d" % (time.strftime("%Y%m%dT%H%M%SZ",
                                               time.localtime(now)), self.seq)

    def on_detection(self, has_person):
        now = self.now()
        actions = []
        if has_person:
            if self.state == PA_NONE:
                self.state = PA_ALERTING
                self.ev_start = now
                self.last_seen = now
                eid = self._event_id(now)
                self._last_eid = eid
                self.log("person alert START %s (no_alert_timeout=%.0fs)"
                         % (eid, self.timeout))
                actions.append(("person_start", eid))
            else:
                if self.state == PA_WAITING:
                    self.log("person alert RESUME (re-appeared)")
                self.state = PA_ALERTING
                self.last_seen = now
        else:
            if self.state == PA_ALERTING:
                self.state = PA_WAITING
            elif self.state == PA_WAITING:
                idle = now - self.last_seen
                if idle >= self.timeout:
                    self.log("person alert END %s (idle=%.1fs, dur=%.1fs)"
                             % (self._last_eid, idle, now - self.ev_start))
                    actions.append(("person_end", self._last_eid))
                    self.state = PA_NONE
                    self.last_seen = None
                    self.ev_start = None
        return actions


def box_filter_spec(dsec, cam):
    """detector.box_filter 配置：base + 按相机覆盖 -> {zones,min_area,min_wh,max_wh}。
    zones 为 [[x1,y1,x2,y2],...]（视频分辨率坐标），按相机覆盖。"""
    bf = dsec.get("box_filter") or {}
    spec = {"zones": list(bf.get("zones") or []),
            "min_area": float(bf.get("min_area", 0) or 0),
            "min_wh": float(bf.get("min_wh", 0) or 0),
            "max_wh": float(bf.get("max_wh", 0) or 0)}
    ov = bf.get(cam) or {}
    if ov.get("zones"):
        spec["zones"] = list(ov["zones"])
    for k in ("min_area", "min_wh", "max_wh"):
        if ov.get(k):
            spec[k] = float(ov[k])
    return spec



# ----------------------------------------------------------------------------
# 配置
# ----------------------------------------------------------------------------
def load_sections(path, *names):
    """按 names 顺序返回各配置段（dict，缺段为 {}）。
    返回元组以支持 `dsec, esec = load_sections(...)` 解包。"""
    if not path or not os.path.exists(path):
        return tuple({} for _ in names)
    import yaml
    with open(path) as f:
        cfg = yaml.safe_load(f) or {}
    return tuple((cfg.get(n) or {}) for n in names)


def conf_for_cam(dsec, cam):
    if cam == "nir":
        return float(dsec.get("conf_threshold_nir",
                              dsec.get("conf_threshold", 0.5)))
    return float(dsec.get("conf_threshold", 0.5))


# ----------------------------------------------------------------------------
# 动作执行（真实 UDS）
# ----------------------------------------------------------------------------
class InferWatchdog(object):
    """NPU inference watchdog (P8, 2026-12-07 soak defect #1).

    Soak evidence: after RKNN 1.x driver corruption, infer() blocks
    forever (main thread stuck in C-layer futex, SIGTERM never
    delivered, kill -TERM cannot kill it); a fresh process's infer
    hangs the same way. The watchdog runs infer in a worker thread
    and the main thread waits with a timeout: on timeout/exception it
    sends ntfy (best effort) then os._exit(1) (skip all destructors;
    the main thread may already be unkillable, so a graceful exit is
    impossible). Timeout default 15s (normal infer ~50-150ms; soak
    measured a hang >90s with no return)."""

    def __init__(self, detector, timeout=15.0, on_dead=None, log=None):
        self.det = detector
        self.timeout = timeout
        self.on_dead = on_dead
        self.log = log

    def run(self, img):
        import threading
        box = {"out": None, "err": None}

        def worker():
            try:
                box["out"] = self.det.infer(img)
            except Exception as e:
                box["err"] = e

        t = threading.Thread(target=worker)
        t.daemon = True
        t.start()
        t.join(self.timeout)
        if t.is_alive():
            self._dead("infer timeout >%ds (NPU driver suspected hang)"
                       % int(self.timeout))
        if box["err"] is not None:
            self._dead("infer exception: %r" % (box["err"],))
        return box["out"]

    def _dead(self, reason):
        if self.log:
            try:
                self.log("WATCHDOG %s -> os._exit(1)" % reason)
            except Exception:
                pass
        if self.on_dead:
            try:
                self.on_dead(reason)
            except Exception:
                pass
        os._exit(1)


def _watchdog_notify(notifier, cam, reason, log):
    """Watchdog ntfy (synchronous best effort; failures never block exit)."""
    if notifier is None:
        return
    try:
        notifier.send(
            "Petrel: detector crash [%s]" % cam,
            "NPU watchdog: %s. detector exit(1); systemd restart expected. "
            "Repeated occurrences need a device reboot." % reason,
            priority="high", tags="rotating_light",
            dedup_key="wdog_%s" % cam, dedup_window=120.0)
    except Exception as e:
        log("watchdog ntfy failed (ignored): %r" % (e,))


def _self_rss_mb():
    try:
        for line in open("/proc/%d/status" % os.getpid()):
            if line.startswith("VmRSS:"):
                return int(line.split()[1]) / 1024.0
    except Exception:
        pass
    return -1.0


def _rss_guard_notify(notifier, cam, mb, log):
    """RSS guard ntfy (best effort)."""
    if notifier is None:
        return
    try:
        notifier.send(
            "Petrel: detector RSS guard [%s]" % cam,
            "VmRSS %.0fMB > limit: detector exit(1); supervisor/systemd "
            "restart expected. Repeated occurrences => V2 memory fix."
            % mb,
            priority="high", tags="warning",
            dedup_key="rssg_%s" % cam, dedup_window=120.0)
    except Exception as e:
        log("rss guard ntfy failed (ignored): %r" % (e,))


# ----------------------------------------------------------------------------
# NPU hang -> 自动 reboot（P8.8，2026-12-10 用户要求"不自愈就自动重启"）
# ----------------------------------------------------------------------------
# 实证（2026-12-10 round7 + 12-09 长稳）：RKNN / npu_transfer_proxy 挂死后，
# 看门狗 os._exit(1) 只杀 Python 进程，NPU 驱动状态**不受影响**；supervisor 拉起
# 新进程，新进程 init 仍连到挂死的 proxy -> 60s INIT WATCHDOG 超时 -> exit(1)
# -> 无限 ~63s/次重启循环，进程级重启**无法自愈**，唯一复位手段是整机 reboot。
# 策略：detector 每次 NPU hang（init 或 infer 看门狗）追加一条时间戳到状态文件
# （跨进程持久，reboot 后 /tmp 或窗口过滤都会重置）。窗口内有 >= threshold 条
# 即判定"不自愈" -> sudo reboot。成功的 init 不追加，旧时间戳自然老出窗口 ->
# 偶发单次抖动（能自愈的）达不到阈值，不误触发。
def _npu_state_path(dsec):
    """状态文件：模型目录(=部署根) 下 state/npu_hang.json，部署路径自适应。"""
    model = dsec.get("model") or "/tmp/petrel-model"
    root = os.path.dirname(os.path.abspath(model))
    return os.path.join(root, "state", "npu_hang.json")


def _boot_uptime_sec():
    """系统 uptime（秒）；读 /proc/uptime，失败返回大值（不误判为 boot 期）。"""
    try:
        with open("/proc/uptime") as f:
            return float(f.read().split()[0])
    except Exception:
        return 1e9


# P9.2（2026-12-10 重启循环实证，r2 修正）：boot 宽限期。boot 后 NPU 栈
# 就绪耗时实测 ~2-5min（固件烧写 + proxy 重建），连番快速 reboot 后可能
# 长达 15min+（NPU 芯片从半坏态恢复）。此间 detector 的 init 必挂（proxy
# 未就绪）；这段 init_hang 是启动竞态不是驱动故障，不得写入 P8.8 判定
# 状态（r2 关键修正：原先宽限期内仍写 state，宽限期一过"幽灵时间戳"
# 直接跨阈值触发 AUTO REBOOT，实测 300s 时第 5/6 分钟触发二次 reboot）。
# 宽限期内 init_hang 只记日志不写 state，systemd 重试直至 NPU 就绪。
# 2026-12-18 夜实证后 600s -> 1500s：AIO-RK3399ProC/20.04 上 NPU 栈 boot 后
# 就绪时间波动大——好的 boot ~2min，坏的 boot 10-25min（RK1808 USB 反复
# 重枚举/EMI，板级电源事件）。600s 宽限期一过，init_hang 开始计数，
# NPU 没就绪就攒满 3 次 -> P8.8 整机 AUTO REBOOT，形成 ~11min/轮重启
# 死循环（2026-12-18 23:59:41-00:00:56 journal 实锤 count 1/3->4/3）。
# 1500s 覆盖坏 boot 恢复上限（15min+，P9.2 实证）；超过 25min 仍挂死
# 的 NPU 半坏场景按真实故障处理，P8.8 计数重启仍是兜底（行为保留）。
BOOT_GRACE_SEC = 1500


def _npu_hang_maybe_reboot(cam, reason, state_path, threshold, window_sec,
                           notifier, log):
    """追加一条 hang 时间戳；窗口内累计 >= threshold -> 整机 reboot。
    永不抛异常（reboot best-effort；失败则记录"需人工重启"，仍照常 exit）。

    P9.2r2 boot 宽限期（2026-12-10 两轮重启循环实证）：boot 后 NPU 栈就绪
    耗时远超预期——固件烧写 ~2-3min + proxy 重建 + NPU 芯片从连番快速
    reboot 中恢复，实测 init 在 boot 后 16min 才成功。就绪前的每次
    Detector() 都挂 60s 被 init 看门狗记 hang，这些 init_hang 是**启动
    竞态不是驱动故障**，若写入状态文件会在宽限期结束后留下"幽灵时间戳"
    ——下一次 init_hang 直接跨阈值触发 AUTO REBOOT（实测 grace=300s 时
    第 5/6 分钟就因此触发二次 reboot）。故宽限期内 init_hang **只记日志、
    完全不写 state**；systemd Restart=always 持续重试，NPU 就绪后 init
    成功即收敛。infer_hang 不受影响（只能发生在 init 成功后 = 真实运行
    期 hang，照常计数判定）。"""
    if reason.startswith("init_hang") and _boot_uptime_sec() < BOOT_GRACE_SEC:
        log("boot grace (uptime < %ds): init_hang NOT recorded (NPU stack "
            "still recovering at boot; no state accumulation); systemd "
            "restart will retry until NPU ready" % BOOT_GRACE_SEC)
        return
    import json
    import subprocess
    now = time.time()
    times = []
    try:
        with open(state_path) as f:
            data = json.load(f)
            if isinstance(data, list):
                times = [float(t) for t in data]
    except Exception:
        times = []
    times.append(now)
    times = [t for t in times if now - t < window_sec]  # 只保留窗口内
    times.sort()
    try:
        d = os.path.dirname(state_path)
        if d and not os.path.isdir(d):
            os.makedirs(d)
        with open(state_path, "w") as f:
            json.dump(times, f)
    except Exception as e:
        log("NPU hang state write failed (ignored): %r" % (e,))
    log("NPU hang recorded reason=%s count_in_window=%d/%d"
        % (reason, len(times), threshold))
    if len(times) < threshold:
        return
    # 阈值达到 -> 判定不自愈 -> 整机 reboot
    log("NPU hang x%d within %ds -> 判定不自愈, sudo reboot"
        % (len(times), int(window_sec)))
    try:
        if notifier is not None:
            # 标题必须 ASCII：ntfy 的 Title 是 HTTP 头（latin-1），中文标题会
            # 让 urllib putheader 抛 UnicodeEncodeError，历史上直接崩掉 worker
            # 线程、丢掉这条最关键的告警。正文走 UTF-8 body，可保留中文。
            notifier.send(
                "Petrel: NPU hung, auto-reboot [%s]" % cam,
                "NPU 连续 %d 次 hang（%ds 内）无法自愈，执行 sudo reboot；"
                "重启后全部组件自动拉起。"
                % (len(times), int(window_sec)),
                priority="high", tags="rotating_light",
                dedup_key="npureboot_%s" % cam, dedup_window=120.0)
            # send 是异步入队；紧接着 reboot 会杀掉本进程，daemon worker 里
            # 最后这条（=最关键告警）可能来不及发出。flush 阻塞到真正 POST
            # 完成（最多 10s），确保重启前告警已送达。本路径本就要退出，
            # 这里阻塞无副作用。
            notifier.flush(timeout=10.0)
    except Exception as e:
        log("npu reboot ntfy failed (ignored): %r" % (e,))
    try:
        subprocess.call(["sudo", "-n", "reboot"],
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    except Exception as e:
        # reboot 二进制缺失时退而求其次 systemctl reboot
        try:
            subprocess.call(["sudo", "-n", "systemctl", "reboot"],
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
        except Exception as e2:
            log("AUTO REBOOT FAILED: %r / %r -> 需人工重启" % (e, e2))
            return
    log("AUTO REBOOT invoked; waiting for shutdown")
    time.sleep(3)  # 给 systemd 时间接收 reboot 请求（随后进程被 os._exit 杀掉）


def do_actions(client, actions, log):
    """执行状态机动作。start_rec/stop_rec 失败不致命：记日志，状态机已推进
    （pipe 恢复后下一事件正常；残留 .incomplete 由 pipe 启动清理兜底）。"""
    import proto
    for act, arg in actions:
        try:
            if act == "start_rec":
                r = client.call(proto.PRT_START_REC, {"event": arg})
                log("recording START file=%s" % r.get("file", "?"))
            elif act == "stop_rec":
                r = client.call(proto.PRT_STOP_REC, {})
                f = r.get("file", "?")
                log("recording STOP file=%s bytes=%s dur=%sms"
                    % (f, r.get("bytes", "?"), r.get("duration_ms", "?")))
                if arg == "too_short" and f and f != "?" and os.path.exists(f):
                    os.unlink(f)
                    log("event too short (< min_event_sec) -> deleted %s" % f)
        except Exception as e:
            log("ACTION %s(%s) FAILED: %r (continue; pipe 重启会清理残留)"
                % (act, arg, e))


# ----------------------------------------------------------------------------
# ntfy（P5 事件告警；缺配置/缺依赖一律降级为静默，不影响主路径）
# ----------------------------------------------------------------------------
def build_notifier(nsec, log):
    if not nsec.get("enabled", False):
        return None
    url = (nsec.get("url") or "").strip()
    topic = (nsec.get("topic") or "").strip()
    if not url or not topic:
        log("ntfy disabled (config ntfy.url/topic missing)")
        return None
    try:
        sys.path.insert(0, os.path.abspath(os.path.join(HERE, "..", "common")))
        from ntfy_client import NtfyNotifier
    except Exception as e:
        log("ntfy disabled (import failed: %r)" % (e,))
        return None
    n = NtfyNotifier(url=url, topic=topic,
                     max_retries=int(nsec.get("max_retries", 2)),
                     enabled=True, log=log)
    log("ntfy enabled url=%s topic=%s" % (url, topic))
    return n


def notify_person(notifier, action, arg, cam, vboxes, t_person_start, log):
    """人员告警边界 ntfy（V1.2：只发人员通知，不驱动录像）。
    永不抛异常（调用方再包一层双保险）。"""
    if notifier is None:
        return
    try:
        if action == "person_start":
            top = max(vboxes, key=lambda b: b[4]) if vboxes else (0, 0, 0, 0, 0.0)
            notifier.event_start(cam, len(vboxes), top[4], arg)
        elif action == "person_end":
            dur = (time.time() - t_person_start) if t_person_start else 0.0
            notifier.event_end(cam, dur, arg)
    except Exception as e:
        log("ntfy notify error (ignored): %r" % (e,))


# ----------------------------------------------------------------------------
# live 主循环
# ----------------------------------------------------------------------------
def run_live(cam, cfg_path, stop_evt, log):
    from main import Detector, resolve_model
    import proto
    from proto import PipeClient, PipeError

    dsec, esec, nsec, msec = load_sections(
        cfg_path, "detector", "event", "ntfy", "motion")
    # V1.2：录像触发 = 像素变动（PRD §4.1）。阈值/参考帧参数在 motion 段，
    # 缺省即生效（trigger 5% / diff 12 / alpha 0.05 / 1x）；
    # event.* 保留 no_motion_timeout_sec / min_event_sec（旧键兼容回退）。
    trig = float(msec.get("trigger_ratio", 0.05))
    end_thr = float(msec.get("end_ratio", 0.02))
    diff_thr = float(msec.get("diff_threshold", 12))
    m_alpha = float(msec.get("bg_alpha", 0.05))
    m_ds = int(msec.get("downsample", 1))
    # 内容静止吸收（2026-12-30 背景锁死）：变动区内容连续静止超过
    # bg_stability_sec 且帧间差 <= bg_noise_thresh -> 判为静止场景恢复吸收。
    m_stability = float(msec.get("bg_stability_sec", 15))
    m_noise = float(msec.get("bg_noise_thresh", 8))
    # V1.3 连续帧确认（噪声抑制）：默认 2 帧（= 2 个检测间隔 ~500ms），
    # 单帧尖峰（传感器噪声/闪光）不再触发录像；=1 恢复旧行为。
    confirm_n = int(msec.get("confirm_frames", 2))
    no_motion_s = float(esec.get("no_motion_timeout_sec",
                                 esec.get("no_person_timeout_sec", 15)))
    min_event_s = float(esec.get("min_event_sec", 3))
    # V1.3 §4.3 事件最长时长（秒）；<=0 不启用。默认 600s=10 分钟：
    # 持续活动被切成 <=10min 分段逐段同步，杜绝 15h/9.7GB 单文件失控。
    max_event_s = float(esec.get("max_event_sec", 600))
    no_alert_s = float(esec.get("no_alert_timeout_sec", 15))
    try:
        # 后端标记：backend 取 rknn/onnx 时决定实际跑哪个模型（见 main.resolve_model）
        model = resolve_model(dsec.get("model"), dsec)
    except ValueError as e:
        log("FATAL: %s" % e)
        return 2
    if not model or not os.path.exists(model):
        log("FATAL: model missing: %s" % model)
        return 2
    interval_ms = int(dsec.get("poll_interval_ms", 250))
    conf = conf_for_cam(dsec, cam)
    bspec = box_filter_spec(dsec, cam)
    notifier = build_notifier(nsec, log)
    t_ev_start = None

    log("detector live starting cam=%s model=%s conf=%.2f filter=%s "
        "interval=%dms | motion-trigger: trigger=%.1f%% end=%.1f%% "
        "diff>=%d alpha=%.2f ds=%d confirm=%d no_motion_timeout=%.0fs "
        "min_event=%.0fs max_event=%.0fs | person-alert: "
        "no_alert_timeout=%.0fs"
        % (cam, model, conf, bspec, interval_ms, trig * 100, end_thr * 100,
           int(diff_thr), m_alpha, m_ds, confirm_n, no_motion_s, min_event_s,
           max_event_s, no_alert_s))

    rpath = (dsec.get("npu") or {}).get("rpath") or "/usr/lib"
    # P8.8: NPU hang -> 自动 reboot（阈值/窗口，默认 3 次 / 300s）
    npu_state = _npu_state_path(dsec)
    npu_threshold = int(dsec.get("npu_reboot_threshold", 3))
    npu_window = float(dsec.get("npu_reboot_window_sec", 300))
    # P8.2 init 看门狗（2026-12-09 长稳缺陷 3 修复）：RKNN 模型初始化经
    # npu_transfer_proxy（系统级 NPU 传输守护）unix socket 传数据，该 recv
    # 无超时。实证：proxy 失能时 Detector() 永久挂起——进程在启动第 1 秒
    # 即死（无检测/无 ntfy/无画框/无录像），InferWatchdog 尚未构建、
    # SIGTERM 也杀不掉挂死的 C 层 recv，无任何自愈。修法：worker 线程
    # init + 主线程限时 join，超时 ntfy + os._exit(1)（kill 全部线程）
    # 交 supervisor/systemd 重启；重启后 proxy 若已恢复即自愈。
    import threading
    init_timeout = float(dsec.get("init_timeout_sec", 60))
    # 2026-12-11 NPU 硬件故障降级：.onnx = CPU(ONNX Runtime) 后端。CPU init
    # 无 NPU proxy 依赖，hang 不是 NPU 故障信号，不记 NPU hang state（否则
    # CPU 抖动会误触发 AUTO REBOOT）。后端判定与 main.Detector 一致：按扩展名。
    is_npu = not (model.endswith(".onnx"))
    det_box = {}
    def _init_worker():
        det_box["det"] = Detector(model, rpath=rpath, conf_thres=conf,
                                  iou_thres=float(dsec.get("iou_threshold", 0.45)),
                                  max_det=int(dsec.get("max_det", 30)),
                                  onnx_threads=dsec.get("onnx_intra_op_threads"))
    iw = threading.Thread(target=_init_worker)
    iw.daemon = True
    iw.start()
    iw.join(init_timeout)
    if "det" not in det_box:
        log("INIT WATCHDOG: Detector() not finished in %ds (%s backend) "
            "-> ntfy + exit(1)"
            % (init_timeout, "NPU/rknn" if is_npu else "CPU/onnx"))
        if is_npu:
            # P8.8: 记一次 NPU hang；窗口内累计 >= 阈值 => 判定不自愈 => 整机 reboot
            # （reboot 成功则进程被 shutdown 带走；失败则照常走下面的 os._exit(1)
            #  交 supervisor 重试，并保留"需人工重启"日志）
            _npu_hang_maybe_reboot(cam, "init_hang", npu_state, npu_threshold,
                                   npu_window, notifier, log)
            try:
                if notifier is not None:
                    notifier.send("[%s] NPU init hang" % cam,
                                  "detector rknn init >%ds 无返回 (npu_transfer_proxy "
                                  "疑似失能), 进程自退, 等待重启" % init_timeout)
            except Exception as ex:
                log("init watchdog ntfy failed (ignored): %r" % (ex,))
        else:
            try:
                if notifier is not None:
                    notifier.send("[%s] detector init 超时" % cam,
                                  "detector onnx init >%ds, 进程自退等待重启" % init_timeout)
            except Exception as ex:
                log("init watchdog ntfy failed (ignored): %r" % (ex,))
        os._exit(1)
    det = det_box["det"]
    # V1.2：录像 = 像素变动事件状态机；人员告警 = 独立状态机（不再驱动录像）
    # V1.3：confirm_n 连续帧确认（motion.confirm_frames，默认 2）
    sm = MotionEventState(trig, end_thr, no_motion_s, min_event_s,
                          time.time, log, cam, confirm_n=confirm_n,
                          max_event_s=max_event_s)
    alert_sm = PersonAlertState(no_alert_s, time.time, log, cam)
    motion = MotionDetector(diff_thr, m_alpha, m_ds, log,
                            stability_sec=m_stability, noise_thresh=m_noise)
    client = PipeClient(cam, timeout=5.0)
    # 启动对账（2026-12-18 现场实证）：detector 是唯一决定录像生命周期的进程，
    # 但 recorder(ffmpeg) 跑在 pipe 里且**无 max-duration**——detector 异常退出
    # （os._exit / 未捕获异常，如 last_ratio bug）时没来得及 stop_rec，pipe 会
    # 留下孤儿 .incomplete **无限写盘**，且新实例从 IDLE 启动不知道 pipe 还在
    # 录、停不掉（nir 061404Z 孤儿 266MB 实证）。启动时发一次 STOP_REC 对账：
    # pipe 未在录 -> "not recording"（无副作用）；在录（= 孤儿）-> 收尾落盘
    # （rename 成正式 .mp4，内容保留、入队同步 NAS），新实例从干净状态接管。
    try:
        r = client.call(proto.PRT_STOP_REC, {})
        log("startup reconcile: stopped orphan recording file=%s bytes=%s"
            % (r.get("file", "?"), r.get("bytes", "?")))
    except Exception as e:
        log("startup reconcile: no orphan recording (stop_rec: %s)" % e)
    # P8: NPU inference watchdog (hang -> ntfy + os._exit(1), see InferWatchdog)
    # P8.8: on_dead 先记一次 NPU hang（窗口内累计 >= 阈值 => 自动 reboot），
    # 再发看门狗 ntfy。infer hang 是 NPU 变坏的首要信号；若 hang 能自愈，
    # 下一轮 init 成功即不追加，时间戳老出窗口，单次抖动不会触发 reboot。
    def _on_npu_dead(r):
        if is_npu:
            # P8.8: infer hang 是 NPU 变坏的首要信号；窗口内累计 >= 阈值 => 自动 reboot。
            _npu_hang_maybe_reboot(cam, "infer_hang: %s" % r, npu_state,
                                   npu_threshold, npu_window, notifier, log)
        _watchdog_notify(notifier, cam, r, log)
    watchdog = InferWatchdog(
        det, timeout=float(dsec.get("infer_watchdog_sec", 15)),
        on_dead=_on_npu_dead,
        log=log)

    # P8: detector RSS 守护（RKNN/推理路径内存缓涨 → 到水位自退重启回收）
    rss_limit_mb = float(dsec.get("rss_limit_mb", 300))
    n_det = 0
    t_last_report = time.time()
    t_last_rss = time.time()
    # P8.4（缺陷 #4）：frame-stale 状态（pipe 拒绝过期帧时的日志节流）
    stale = {"active": False, "last_log": 0.0}
    import numpy as np
    t_person_start = None
    try:
        while not stop_evt.is_set():
            t0 = time.time()
            try:
                nv12 = client.request_frame(DET_W, DET_H)
                was_stale = stale["active"]
                stale["active"] = False
                if was_stale:
                    # 相机流恢复：背景重设（outage 期间场景/光照可能已变化，
                    # 用旧背景判会产生一次性尖峰误报）
                    motion.rebaseline()
                    log("frame stream recovered -> motion baseline reset")
                # V1.2：像素变动驱动录像（在 NV12 的 Y 平面直接算，先于推理，
                # 不依赖 YOLO）
                y_plane = np.frombuffer(nv12, dtype=np.uint8,
                                        count=DET_H * DET_W).reshape(DET_H, DET_W)
                ratio = motion.on_frame(y_plane, DET_W, DET_H)
                rec_actions = sm.on_motion(ratio)
                if rec_actions:
                    if any(a == "start_rec" for a, _ in rec_actions):
                        t_ev_start = time.time()
                    do_actions(client, rec_actions, log)
                # YOLO：画框 + 人员告警（不再驱动录像，PRD V1.2 §4）
                img = nv12_to_rgb(nv12, DET_W, DET_H)
                boxes, run_us = watchdog.run(img)
                vboxes = det.to_video(boxes, DET_W, DET_H)
                req = clamp_boxes(vboxes, DET_W, DET_H,
                                  min_area=bspec["min_area"],
                                  min_wh=bspec["min_wh"],
                                  max_wh=bspec["max_wh"],
                                  zones=bspec["zones"])
                client.call(proto.PRT_SET_BOXES, {"boxes": req, "ttl_ms": BOX_TTL_MS})
                alert_actions = alert_sm.on_detection(len(req) > 0)
                if alert_actions:
                    for a, arg in alert_actions:
                        if a == "person_start":
                            t_person_start = time.time()
                        notify_person(notifier, a, arg, cam, vboxes,
                                      t_person_start, log)
                if req:
                    n_det += 1
                    top = req[0]
                    log("person n=%d top=(%d,%d %dx%d) npu=%.0fms motion=%.1f%%"
                        % (len(req), top["x"], top["y"], top["w"], top["h"],
                           run_us / 1000.0, ratio * 100))
            except PipeError as e:
                # P8.4（缺陷 #4，2026-12-09 实证）：pipe 帧龄超看门狗拒绝
                # REQUEST_FRAME（"frame stale"）= 相机流已死。旧行为"状态机
                # 不动作"-> 死帧上最后一次 person 永不清除 -> 事件永不结束、
                # 录像永不 finalize（21min 幽灵识人实证）。现在：清框 + 状态机
                # 按"无人"推进（15s 无人超时后 stop_rec -> 事件正常收尾落盘
                # 同步）；日志节流（进入时 1 条 + 每 60s 1 条）。
                if "frame stale" in e.msg:
                    if not stale["active"]:
                        stale["active"] = True
                        stale["last_log"] = time.time()
                        log("frame stale: %s -> 按无变动/无人处理, 事件将正常收尾"
                            % e.msg)
                    elif time.time() - stale["last_log"] > 60:
                        stale["last_log"] = time.time()
                        log("frame stale continues (相机流仍断) -> 保持无变动/无人")
                    try:
                        client.call(proto.PRT_SET_BOXES,
                                    {"boxes": [], "ttl_ms": 0})
                    except Exception:
                        pass
                    # V1.2：流断 = 无帧可比 -> 按"无变动 + 无人"推进两个状态机
                    # （no_motion_timeout 到期 stop_rec -> 事件正常收尾落盘同步）
                    rec_actions = sm.on_motion(0.0)
                    if rec_actions:
                        do_actions(client, rec_actions, log)
                    alert_actions = alert_sm.on_detection(False)
                    if alert_actions:
                        for a, arg in alert_actions:
                            notify_person(notifier, a, arg, cam, [],
                                          t_person_start, log)
                else:
                    log("pipe unavailable: %s (retry; 状态机不动作)" % e)
            except Exception as e:
                log("cycle error: %r (retry)" % e)
            # P8 RSS 守护：每 5s 查一次（比 pipe 的 5s deadwatch 同频）
            t_now = time.time()
            if t_now - t_last_rss > 5.0:
                t_last_rss = t_now
                rss_mb = _self_rss_mb()
                if rss_mb > rss_limit_mb:
                    log("RSS GUARD: VmRSS %.0fMB > %.0fMB -> exit(1) "
                        "(supervisor/systemd restart recovers)"
                        % (rss_mb, rss_limit_mb))
                    _rss_guard_notify(notifier, cam, rss_mb, log)
                    os._exit(1)
            # 自节流：检测周期本身 ~250-400ms；快于 interval 时补睡
            elapsed_ms = (time.time() - t0) * 1000.0
            if elapsed_ms < interval_ms and not stop_evt.is_set():
                time.sleep((interval_ms - elapsed_ms) / 1000.0)
            # 周期报表（60s）。遥测失败不得打死主循环（2026-12-18 现场教训：
            # last_ratio 方法缺失 -> AttributeError -> 重启循环 + 孤儿录像）
            if time.time() - t_last_report > 60:
                st = None
                try:
                    st = client.call(proto.PRT_STATS, {})
                except Exception:
                    pass
                try:
                    log("cycle60s: state=%s motion=%.1f%%(trig=%.1f%%) "
                        "person_frames=%d pipe_fps=%s"
                        % (sm.state, motion.last_ratio() * 100, trig * 100,
                           n_det, st.get("fps_avg", "?") if st else "?"))
                except Exception as te:
                    log("cycle60s: state=%s (telemetry error: %r)"
                        % (sm.state, te))
                n_det = 0
                t_last_report = time.time()
    finally:
        # 2026-12-18 现场教训：detector 崩溃（如遥测 bug）时若不停录像，
        # pipe 会留下孤儿 .incomplete，下一实例 start_rec 被拒（already
        # recording）-> 事件永不收尾。任何退出路径都必须强制收尾。
        try:
            if sm.state in (ST_RECORDING, ST_WAITING):
                log("exit path: force stopping active recording")
                do_actions(client, [("stop_rec", "shutdown")], log)
                sm.state = ST_IDLE
        except Exception as fe:
            log("exit-path force stop failed: %r" % (fe,))

    # graceful：仍在录像则停（强制收尾；事件按 shutdown 记录，保留文件）
    if sm.state in (ST_RECORDING, ST_WAITING):
        log("shutdown: stopping active recording")
        do_actions(client, [("stop_rec", "shutdown")], log)
        sm.state = ST_IDLE      # 关停即终结事件，退出日志状态一致
    # V1.2：像素变动录像 = 本进程核心功能，shutdown 路径必须显式收尾
    if notifier is not None:
        try:
            notifier.flush(2.0)   # 给在途 ntfy 告警最多 2s 排空（超时可丢）
        except Exception:
            pass
    det.release()
    log("detector live stopped (state=%s)" % sm.state)
    return 0


# ----------------------------------------------------------------------------
# replay：静态帧源 + 虚拟时钟（验证全链路）
# ----------------------------------------------------------------------------
class VirtualClock(object):
    def __init__(self, step_s):
        self.t = time.time()
        self.step = float(step_s)

    def __call__(self):
        return self.t

    def advance(self):
        self.t += self.step


def load_npz_frames(path):
    import numpy as np
    z = np.load(path)
    return z["frames"]


def _y_plane_from_rgb(img, w, h):
    """RGB NHWC uint8 -> 亮度 Y 平面（2D uint8）。replay 帧源是 RGB，
    取加权亮度近似 NV12 的 Y（仅用于 replay 的 motion 验证，非生产路径）。"""
    import numpy as np
    f = img.astype(np.int32)
    y = (38 * f[:, :, 0] + 75 * f[:, :, 1] + 15 * f[:, :, 2] + 64) // 128
    return y.clip(0, 255).astype(np.uint8)[:h, :w]


def run_replay(cam, cfg_path, npz_paths, step_s, log):
    from main import Detector, resolve_model
    import proto
    from proto import PipeClient

    dsec, esec, nsec, msec = load_sections(
        cfg_path, "detector", "event", "ntfy", "motion")
    try:
        model = resolve_model(dsec.get("model"), dsec)
    except ValueError as e:
        log("FATAL: %s" % e)
        return 2
    if not model or not os.path.exists(model):
        log("FATAL: model missing: %s" % model)
        return 2
    conf = conf_for_cam(dsec, cam)
    bspec = box_filter_spec(dsec, cam)
    trig = float(msec.get("trigger_ratio", 0.05))
    end_thr = float(msec.get("end_ratio", 0.02))
    diff_thr = float(msec.get("diff_threshold", 12))
    m_alpha = float(msec.get("bg_alpha", 0.05))
    m_ds = int(msec.get("downsample", 1))
    m_stability = float(msec.get("bg_stability_sec", 15))
    m_noise = float(msec.get("bg_noise_thresh", 8))
    confirm_n = int(msec.get("confirm_frames", 2))
    no_motion_s = float(esec.get("no_motion_timeout_sec",
                                 esec.get("no_person_timeout_sec", 15)))
    min_event_s = float(esec.get("min_event_sec", 3))
    max_event_s = float(esec.get("max_event_sec", 600))
    no_alert_s = float(esec.get("no_alert_timeout_sec", 15))
    notifier = build_notifier(nsec, log)
    t_ev_start = None
    t_person_start = None

    det = Detector(model, rpath=(dsec.get("npu") or {}).get("rpath", "/usr/lib"),
                   conf_thres=conf,
                   iou_thres=float(dsec.get("iou_threshold", 0.45)),
                   max_det=int(dsec.get("max_det", 30)),
                   onnx_threads=dsec.get("onnx_intra_op_threads"))
    clk = VirtualClock(step_s)
    sm = MotionEventState(trig, end_thr, no_motion_s, min_event_s,
                          clk, log, cam, confirm_n=confirm_n,
                          max_event_s=max_event_s)
    alert_sm = PersonAlertState(no_alert_s, clk, log, cam)
    motion = MotionDetector(diff_thr, m_alpha, m_ds, log,
                            stability_sec=m_stability, noise_thresh=m_noise,
                            now_fn=clk)
    client = PipeClient(cam, timeout=5.0)

    log("replay starting cam=%s npz=%d files step=%.1fs/vframe "
        "trigger=%.1f%% no_motion_timeout=%.0fs(min_event=%.0fs) filter=%s"
        % (cam, len(npz_paths), step_s, trig * 100, no_motion_s,
           min_event_s, bspec))

    total = 0
    n_person = 0
    for path in npz_paths:
        frames = load_npz_frames(path)
        log("replay file=%s frames=%d" % (os.path.basename(path), len(frames)))
        for i, img in enumerate(frames):
            t0 = time.time()
            # V1.2：像素变动驱动录像
            y_plane = _y_plane_from_rgb(img, DET_W, DET_H)
            ratio = motion.on_frame(y_plane, DET_W, DET_H)
            rec_actions = sm.on_motion(ratio)
            if rec_actions:
                if any(a == "start_rec" for a, _ in rec_actions):
                    t_ev_start = time.time()
                do_actions(client, rec_actions, log)
            # YOLO：画框 + 人员告警
            boxes, run_us = det.infer(img)
            vboxes = det.to_video(boxes, DET_W, DET_H)
            req = clamp_boxes(vboxes, DET_W, DET_H,
                              min_area=bspec["min_area"],
                              min_wh=bspec["min_wh"],
                              max_wh=bspec["max_wh"],
                              zones=bspec["zones"])
            client.call(proto.PRT_SET_BOXES, {"boxes": req, "ttl_ms": BOX_TTL_MS})
            alert_actions = alert_sm.on_detection(len(req) > 0)
            if alert_actions:
                for a, arg in alert_actions:
                    if a == "person_start":
                        t_person_start = time.time()
                    notify_person(notifier, a, arg, cam, vboxes,
                                  t_person_start, log)
            if req:
                n_person += 1
                top = req[0]
                log("vframe %-3d person n=%d top=(%d,%d %dx%d) "
                    "motion=%.1f%% realt=%.0fms vclock=%.1fs"
                    % (i, len(req), top["x"], top["y"], top["w"], top["h"],
                       ratio * 100, (time.time() - t0) * 1000.0, clk.t))
            total += 1
            clk.advance()
    # 收尾：若仍在事件内，补 enough 无变动帧强制结束（验证 stop 路径）。
    # 喂 0.0 比例（不跑 NPU——空输入必 0 检出，省算力且结果确定）。
    if sm.state != ST_IDLE:
        log("replay: %d no-motion frames to flush event"
            % (int(no_motion_s / step_s) + 1))
        client.call(proto.PRT_SET_BOXES, {"boxes": [], "ttl_ms": BOX_TTL_MS})
        for _ in range(int(no_motion_s / step_s) + 1):
            rec_actions = sm.on_motion(0.0)
            if rec_actions:
                do_actions(client, rec_actions, log)
            alert_sm.on_detection(False)
            clk.advance()
    det.release()
    log("replay done: vframes=%d person_frames=%d final_state=%s"
        % (total, n_person, sm.state))
    return 0 if sm.state == ST_IDLE else 1


# ----------------------------------------------------------------------------
# selftest：主机可跑，不需要设备
# ----------------------------------------------------------------------------
def selftest():
    import numpy as np
    ok = True

    # 1) NV12<->RGB 往返（4:2:0 无损情形）
    # 注意：不能用逐像素随机图——4:2:0 中 2×2 块共享一对 UV，相邻像素 UV 不同
    # 时往返必然偏差（内容属性，非系数错误）。用 2×2 块同色图（块内 UV 恒定
    # → 理论无损），误差只来自编码/解码取整 + limited-range 裁剪（≤3/255）。
    rng = np.random.RandomState(42)
    blocks = rng.randint(0, 256, (240, 320, 3), dtype="uint8")
    rgb = np.repeat(np.repeat(blocks, 2, axis=0), 2, axis=1)   # (480,640,3)
    rt = nv12_to_rgb(rgb_to_nv12(rgb, 640, 480), 640, 480)
    diff = np.abs(rt.astype(int) - rgb.astype(int))
    maxd = int(diff.max())
    meand = float(diff.mean())
    t1 = maxd <= 3 and meand < 1.0
    print("  [1] nv12 roundtrip (2x2 blocks, 4:2:0 lossless): max=%d mean=%.2f -> %s"
          % (maxd, meand, "PASS" if t1 else "FAIL"))
    ok = ok and t1

    # 2) 状态机脚本（虚拟时钟，1s/帧）
    events = []

    class Ck(object):
        t = 1000.0

        def __call__(self):
            return Ck.t

        def advance(self, s=1.0):
            Ck.t += s

    logs = []
    sm = PersonEventState(no_person_timeout_s=15, min_event_s=3,
                          now_fn=Ck(), log=lambda m: logs.append(m), cam="t")

    def feed(has, n=1):
        for _ in range(n):
            events.extend(sm.on_detection(has))
            Ck.advance(1.0)

    feed(True, 1)                       # IDLE -> RECORDING
    feed(True, 5)                       # 保持
    feed(False, 10)                     # WAITING，10s < 15s 不结束
    feed(True, 1)                       # 重置
    feed(False, 16)                     # 16s > 15s -> stop (dur=33s >= 3)
    t2 = (events == [("start_rec", events[0][1]), ("stop_rec", "clear")]
          and sm.state == ST_IDLE)
    print("  [2] state machine normal cycle: %d actions, final=%s -> %s"
          % (len(events), sm.state, "PASS" if t2 else "FAIL"))
    ok = ok and t2

    # 3) too_short：人只出现 2s（< min_event 3s）
    events2 = []
    Ck.t = 2000.0
    sm2 = PersonEventState(no_person_timeout_s=15, min_event_s=3,
                           now_fn=Ck(), log=lambda m: None, cam="t")

    def feed2(has, n=1):
        for _ in range(n):
            events2.extend(sm2.on_detection(has))
            Ck.advance(1.0)

    feed2(True, 2)                      # 出现 2s
    feed2(False, 16)                    # 消失 -> dur=17s? 不：rec_start 到 stop
    # dur = stop_t - rec_start = (2+16) - 0 = 18s >= 3 -> clear。
    # 真正 too_short 需要 no_person_timeout < min_event 之外的时序，
    # 用 timeout=2 构造：出现 1s + 无人 2s = dur 3s... 仍 >=3。
    # 用 min_event=5, timeout=2: 出现 1s + 无人 2s -> dur=3 <5 -> too_short
    events3 = []
    Ck.t = 3000.0
    sm3 = PersonEventState(no_person_timeout_s=2, min_event_s=5,
                           now_fn=Ck(), log=lambda m: None, cam="t")

    def feed3(has, n=1):
        for _ in range(n):
            events3.extend(sm3.on_detection(has))
            Ck.advance(1.0)

    feed3(True, 1)
    feed3(False, 3)
    t3 = (events2 == [("start_rec", events2[0][1]), ("stop_rec", "clear")]
          and events3 == [("start_rec", events3[0][1]), ("stop_rec", "too_short")]
          and sm3.state == ST_IDLE)
    print("  [3] state machine too_short: clear=%s too_short=%s -> %s"
          % (events2[-1], events3[-1], "PASS" if t3 else "FAIL"))
    ok = ok and t3

    # 4) clamp 边界
    cs = clamp_boxes([(10.4, -5.0, 100, 50, 0.9),
                      (590.0, 470.0, 100, 50, 0.8),
                      (1.0, 1.0, 1.0, 5.0, 0.7)], 640, 480)
    t4 = (cs == [{"x": 10, "y": 0, "w": 100, "h": 45},
                 {"x": 590, "y": 470, "w": 50, "h": 10}])
    print("  [4] clamp boxes: %s -> %s" % (cs, "PASS" if t4 else "FAIL"))
    ok = ok and t4

    # 5) NIR 排除区（P5 标定：area/wh/conf 均无法分离 FP 与真人，空间位置才是
    #    完美判别——FP 中心聚在右下角 [611..619, 388..398]，真人 0/37 落入）
    fp_box = (593.0, 300.0, 45.6, 182.2, 0.65)    # 右缘灯/三脚架持续 FP（center≈611,391）
    person_box = (500.0, 77.0, 67.5, 159.8, 0.69)  # 真实人物（center≈534,157）
    zone = [[590, 360, 640, 480]]                 # 标定出的右下角排除区
    cs = clamp_boxes([fp_box, person_box], 640, 480, zones=zone)
    # round(500+67.5)=568 -> w=68; round(77+159.8)=237 -> h=160
    t5 = (len(cs) == 1 and cs[0]["w"] == 68 and cs[0]["h"] == 160)
    # 关闭过滤（无 zones）时两者都保留（回归保护：默认行为与 P4 一致）
    cs_off = clamp_boxes([fp_box, person_box], 640, 480)
    t5 = t5 and (len(cs_off) == 2)
    # 近缘真人（右上角 x~555 y~62，远离排除区）必须保留
    near_person = (555.0, 62.0, 83.2, 184.6, 0.60)  # center≈597,154（在 zone 上方）
    cs_near = clamp_boxes([near_person], 640, 480, zones=zone)
    t5 = t5 and (len(cs_near) == 1)
    # box_filter_spec：zones 按相机覆盖，rgb 无 zones
    spec = box_filter_spec({"box_filter": {"nir": {"zones": [[590, 360, 640, 480]]}}}, "nir")
    spec_rgb = box_filter_spec({"box_filter": {"nir": {"zones": [[590, 360, 640, 480]]}}}, "rgb")
    t5 = t5 and (spec["zones"] == [[590, 360, 640, 480]] and spec_rgb["zones"] == [])
    print("  [5] NIR exclusion zone (fp dropped, person kept): %s -> %s"
          % (cs, "PASS" if t5 else "FAIL"))
    ok = ok and t5

    # 6) V1.2 像素变动：MotionDetector 判定 + MotionEventState 状态机
    #    （64x48 小画面，ds=1；16x16 亮块 = 256/3072 ≈ 8.3%）
    md = MotionDetector(12, 0.05, 1, log=lambda m: None)
    base = np.full((48, 64), 128, dtype="uint8")
    r_init = md.on_frame(base, 64, 48)              # 首帧无背景 -> 0
    fr = base.copy()
    fr[10:26, 10:26] = 230                          # 亮块（+102，远超阈值 12）
    r_block = md.on_frame(fr, 64, 48)               # ≈8.3%
    fr2 = base.copy()                               # 小幅全局偏移 +5 < 12 -> 0
    fr2 = np.minimum(fr2.astype(np.int32) + 5, 255).astype("uint8")
    r_small = md.on_frame(fr2, 64, 48)
    t6a = (r_init == 0.0 and r_block > 0.05 and r_small == 0.0)
    print("  [6a] motion detector: init=%.2f block=%.2f small-shift=%.2f -> %s"
          % (r_init, r_block, r_small, "PASS" if t6a else "FAIL"))
    ok = ok and t6a

    # 6a2) last_ratio()/rebaseline() 回归防护（2026-12-18 现场：cycle60s 调
    #      motion.last_ratio() 但方法缺失 -> AttributeError -> systemd 重启
    #      循环 + pipe 侧 already recording 孤儿录像）
    md.last_ratio()                          # 未初始化可安全调用
    md.rebaseline()
    r_reb = md.on_frame(base, 64, 48)        # 重设后下一帧重建基线 -> 0
    t6a2 = (r_reb == 0.0 and md.last_ratio() == 0.0)
    print("  [6a2] motion last_ratio/rebaseline: rebuild=%.2f last_ratio=%.2f -> %s"
          % (r_reb, md.last_ratio(), "PASS" if t6a2 else "FAIL"))
    ok = ok and t6a2

    # 6a3) 内容静止吸收（2026-12-30 背景锁死回归防护）：
    #   场景大变化后，变动区内容连续稳定（无移动、帧间差<=噪声）>= stability
    #   -> 恢复 EMA 吸收 -> 背景收敛到真实场景 -> ratio 回落 0。
    #   反向保障（6a 已覆盖短序列不变性）：stability 窗口内的持续变动区
    #   仍冻结，不吸收。
    class Sk(object):
        t = 1000.0

        def __call__(self):
            return Sk.t

        @staticmethod
        def tick():
            Sk.t += 1.0
    Sk.t = 1000.0
    md2 = MotionDetector(12, 0.5, 1, log=lambda m: None,
                         stability_sec=5.0, noise_thresh=8.0, now_fn=Sk())
    base2 = np.full((48, 64), 128, dtype="uint8")
    blk = base2.copy()
    blk[10:26, 10:26] = 230                       # 场景大变化（+102）
    md2.on_frame(base2, 64, 48)                   # t=1000 首帧建基线
    r = md2.on_frame(blk, 64, 48)                 # 变动区 8.3%
    for _ in range(4):                            # t=1001..1004：稳定<5s，冻结
        Sk.tick()
        r = md2.on_frame(blk, 64, 48)
    r_frozen = r                                  # 仍 8.3%（未被吸收）
    for _ in range(9):                            # t=1005 起稳定>=5s：吸收
        Sk.tick()
        r = md2.on_frame(blk, 64, 48)             # EMA 收敛 -> 0
    r_after = r
    t6a3 = (r_frozen > 0.05 and r_after < 0.01)
    print("  [6a3] motion content-stable absorption: frozen=%.2f after=%.2f -> %s"
          % (r_frozen, r_after, "PASS" if t6a3 else "FAIL"))
    ok = ok and t6a3

    # 6b) 状态机：ratio>=5% 触发 -> 持续 -> 连续无变动 16s(>15) 结束
    events_m = []
    Ck.t = 5000.0
    smm = MotionEventState(0.05, 0.02, 15, 3,
                           now_fn=Ck(), log=lambda m: None, cam="t")

    def feedm(r, n=1):
        for _ in range(n):
            events_m.extend(smm.on_motion(r))
            Ck.advance(1.0)

    feedm(0.0, 3)                                   # IDLE 预热
    feedm(0.08, 1)                                  # IDLE -> RECORDING
    feedm(0.08, 5)                                  # 保持
    feedm(0.01, 10)                                 # WAITING（<2% 计无变动），
                                                    # 10s < 15s 不结束
    feedm(0.08, 1)                                  # 重置
    feedm(0.0, 16)                                  # 16s > 15s -> stop
    t6b = (len(events_m) == 2
           and events_m[0][0] == "start_rec"
           and events_m[1] == ("stop_rec", "clear")
           and smm.state == ST_IDLE)
    print("  [6b] motion state machine cycle: %s -> %s"
          % ([a for a, _ in events_m], "PASS" if t6b else "FAIL"))
    ok = ok and t6b

    # 6b2) V1.3 连续帧确认（confirm_n=2）：单帧尖峰不触发；低 ratio 中断
    #      计数归零；连续 2 帧 >= trigger 才 start。噪声帧(0.03,
    #      在 [end,trigger) 间)不推进也不清零。
    events_c = []
    Ck.t = 5500.0
    smc = MotionEventState(0.05, 0.02, 15, 3, now_fn=Ck(),
                           log=lambda m: None, cam="t", confirm_n=2)

    def feedc(r, n=1):
        for _ in range(n):
            events_c.extend(smc.on_motion(r))
            Ck.advance(1.0)

    feedc(0.0, 3)                 # IDLE
    feedc(0.08)                   # 尖峰 1/2 -> 不触发
    assert not any(a == "start_rec" for a, _ in events_c)
    feedc(0.03)                   # 中间区：不清零（计数保持 1）
    feedc(0.08)                   # 2/2 -> start
    feedc(0.08, 3)                # 保持
    feedc(0.01)                   # WAITING 起点（ratio<2%）
    feedc(0.0, 16)                # 16s > 15s -> stop clear
    t6b2 = (len(events_c) == 2
            and events_c[0][0] == "start_rec"
            and events_c[1] == ("stop_rec", "clear")
            and smc.state == ST_IDLE)
    # 计数中断语义：低 ratio(< end)清零
    Ck.t = 5600.0
    smc2 = MotionEventState(0.05, 0.02, 15, 3, now_fn=Ck(),
                            log=lambda m: None, cam="t", confirm_n=2)
    ev2 = []
    for r in (0.08, 0.0, 0.08):
        ev2.extend(smc2.on_motion(r))
        Ck.advance(1.0)
    t6b2 = t6b2 and (ev2 == [] and smc2.state == ST_IDLE)
    print("  [6b2] motion confirm_n=2: spike-no-trigger + mid-not-reset + "
          "low-reset -> %s" % ("PASS" if t6b2 else "FAIL"))
    ok = ok and t6b2

    # 6b3) V1.3 max_event_s 滚动分段：持续高 motion 不消失时，事件到 max
    #      时长强制 stop(max_duration，保留文件)，同帧 motion 仍在 -> 立即
    #      start 新段；不再产生永不结束的单一事件（2026-12-24 15h 失控）。
    events_x = []
    Ck.t = 6500.0
    smx = MotionEventState(0.05, 0.02, 15, 3, now_fn=Ck(),
                           log=lambda m: None, cam="t", max_event_s=60)

    def feedx(r, n=1):
        for _ in range(n):
            events_x.extend(smx.on_motion(r))
            Ck.advance(1.0)

    feedx(0.0, 3)                 # IDLE 预热
    feedx(0.08, 1)                # -> RECORDING (rec_start=6503)
    feedx(0.08, 60)               # 保持；其中 now=6563 时 dur=60s -> 触发
    n_stop = sum(1 for a, r in events_x if a == "stop_rec" and r == "max_duration")
    n_start = sum(1 for a, r in events_x if a == "start_rec")
    t6b3 = (n_stop == 1 and n_start == 2 and smx.state == ST_RECORDING)
    # max_event 禁用（<=0）时旧行为不变：持续高 motion 永不自动结束
    events_y = []
    Ck.t = 6600.0
    smy = MotionEventState(0.05, 0.02, 15, 3, now_fn=Ck(),
                           log=lambda m: None, cam="t")
    for _ in range(200):
        events_y.extend(smy.on_motion(0.08))
        Ck.advance(1.0)
    t6b3 = t6b3 and (sum(1 for a, r in events_y if a == "stop_rec") == 0
                     and smy.state == ST_RECORDING)
    print("  [6b3] motion max_event roll: stop=%d start=%d state=%s; "
          "disabled-legacy=%d stops -> %s"
          % (n_stop, n_start, smx.state,
             sum(1 for a, r in events_y if a == "stop_rec"),
             "PASS" if t6b3 else "FAIL"))
    ok = ok and t6b3

    # 6c) 人员告警状态机（独立于录像）：人出现发 start、持续无人 16s 发 end
    events_p = []
    Ck.t = 6000.0
    pam = PersonAlertState(15, now_fn=Ck(), log=lambda m: None, cam="t")

    def feedp(has, n=1):
        for _ in range(n):
            events_p.extend(pam.on_detection(has))
            Ck.advance(1.0)

    feedp(True, 1)
    feedp(False, 16)
    t6c = (events_p == [("person_start", events_p[0][1]),
                        ("person_end", events_p[1][1])]
           and pam.state == PA_NONE)
    print("  [6c] person-alert state machine: %s -> %s"
          % ([a for a, _ in events_p], "PASS" if t6c else "FAIL"))
    ok = ok and t6c


    print("SELFTEST %s" % ("OK" if ok else "FAILED"))
    return 0 if ok else 1


# ----------------------------------------------------------------------------
def main(argv=None):
    ap = argparse.ArgumentParser(description="petrel-detector live (P4)")
    ap.add_argument("--cam", choices=["rgb", "nir"], default=None)
    ap.add_argument("--config", default=None)
    ap.add_argument("--replay", nargs="*", default=None,
                    help="静态 .npz 帧源（全链路验证，真实 UDS）")
    ap.add_argument("--replay-step-sec", type=float, default=1.0,
                    help="replay 每帧虚拟时钟推进秒数（默认 1.0）")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args(argv)

    if args.selftest:
        return selftest()
    if not args.cam:
        ap.error("--cam is required (unless --selftest)")

    log = make_log(args.cam)
    import threading
    stop_evt = threading.Event()
    signal.signal(signal.SIGTERM, lambda *a: stop_evt.set())
    signal.signal(signal.SIGINT, lambda *a: stop_evt.set())

    if args.replay:
        return run_replay(args.cam, args.config, args.replay,
                          args.replay_step_sec, log)
    return run_live(args.cam, args.config, stop_evt, log)


if __name__ == "__main__":
    sys.exit(main())
    sys.exit(main())
