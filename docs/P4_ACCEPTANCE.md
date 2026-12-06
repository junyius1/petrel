# P4 验收 — 实时检测器集成 + 人物事件状态机 + 自动录像

阶段目标：把 P2 的 YOLOv5n/RKNN 检测器接成**实时闭环**——从 `petrel-pipe`
拉活帧 → NPU 推理 → `set_boxes` 画框 → 人物事件状态机 → `start_rec`/`stop_rec`
自动录像。两路（RGB/NIR）各自独立一个 `petrel-detector` 常驻进程。

**设备**：Firefly RK3399Pro AIO（Ubuntu 18.04.5 / 4.4.194 / aarch64），
RK1808 NPU（PCIe，RKNN 1.7.5 / drv 1.7.3）。
**验收时间**：2026-12-06（USB 链路修复后，640×480 全管线基线 ~29 FPS）。

---

## 0. 结论

| 验收项 | 要求 | 结果 |
|---|---|---|
| A05 人体检测 | 能正确检出 person | ✅ 通过（RGB 回放 10/16 帧检出，conf 0.52–0.81） |
| A06 自动录像 | 检测到人后自动开始对应相机录像 | ✅ 通过（`EVENT START → recording START`） |
| A07 自动结束 | 连续无人达超时后结束录像 | ✅ 通过（`WAITING_FOR_CLEAR → EVENT END clear`） |
| A08 录像框 | 导出的录像文件中真实包含检测矩形框 | ✅ 通过（RGB 每帧 ~2000–2700 纯绿像素；NIR 同） |
| 状态机 4 态 | IDLE/RECORDING/WAITING_FOR_CLEAR/FINALIZING | ✅ 全走通，含抖动恢复（RESUME） |
| 双路独立 | RGB/NIR 各自独立事件与录像 | ✅ 并发运行互不影响 |
| 优雅关停 | SIGTERM 时收尾进行中的录像 | ✅ 录像 finalize 后退出 |
| 自检 | 颜色/状态机/clamp 单元自校验 | ✅ `SELFTEST OK`（4/4） |

实时闭环链路（每相机一进程，`src/detector/live.py`）：

```
loop (自节流 ~250ms/次):
  pipe.request_frame(640×480 NV12)        <- UDS /run/petrel/pipe-<cam>.sock
  -> nv12_to_rgb (numpy, BT.601 int32)
  -> RKNN 推理 (RK1808 NPU, ~13ms)
  -> decode_yolo.person + boxes_to_video(640x480, 恒等)
  -> pipe.set_boxes(boxes, ttl=2000ms)
  -> 事件状态机.on_detection(有人?)
       start_rec / stop_rec（真实 UDS）
```

---

## 1. 关键设计决策

- **每相机一个自治进程**（而非单进程管两路）：与 P3 `petrel-pipe` 对称，
  事件/录像天然按相机隔离（PRD §4.1 要求两路独立管理），一路崩溃不影响另一路。
  systemd 服务 `petrel-detector-rgb/nir.service` 各自 `Wants/After` 对应 pipe。
- **坐标恒等映射（640×480）**：检测器输入与视频同为 640×480，
  `boxes_to_video(640,480,640,480)` 为恒等；P2 时代 ×1.6 映射 1024×768 已作废。
  `clamp_boxes` 只负责截断到画面边界。
- **`poll_interval_ms=250`（2–5 fps 自节流）**：NPU 推理 13ms，瓶颈在
  Python 3.6/NumPy 1.13 的 CPU 后处理（~250ms 端到端）。节流到 2–5 fps 既够
  事件语义（人停留数秒），又把 CPU 让给双路 30fps 视频管线。
- **框 TTL=2000ms**：检测断流/漏检时框最多残留 2s，配合状态机 15s 无人超时，
  框的清除与事件收尾解耦。
- **`min_event_sec`/`no_person_timeout_sec`**：来自 config `event` 段
  （默认 3s / 15s，与 config.example.yaml 一致）。

---

## 2. 自检（`live.py --selftest`，纯单元、不依赖 NPU/设备）

```
[1] nv12 roundtrip (2x2 blocks, 4:2:0 lossless): max=3 mean=0.46 -> PASS
[2] state machine normal cycle: 2 actions, final=IDLE -> PASS
[3] state machine too_short: clear=... too_short=... -> PASS
[4] clamp boxes: [...] -> PASS
SELFTEST OK
```

- **[1] 颜色往返**：必须用 **2×2 块同色图**。4:2:0 中 2×2 块共享一对 UV，
  逐像素随机图相邻像素 UV 不同，往返必然偏差（内容属性，非系数错）。
  系数对齐 ffmpeg（298/409/208/516，BT.601 limited range）。
  **坑：必须 int32**——numpy 1.13（设备）int16 数组 × 标量保持 int16，
  `409*vc` 中间值 ~45808 溢出回绕，曾致"解码全 0"假象。
- **[2]/[3] 状态机**：虚拟时钟驱动。normal=有人→录像→无人 15s→停（clear）；
  too_short=用 `no_person_timeout<min_event` 的构造参数验证"事件过短删文件"路径。
- **[4] clamp**：越界框截断到边界、退化框（<min_size）丢弃。

---

## 3. 设备实测

### 3.1 NPU 自检（`main.py --selfcheck`）
```
rknn api=1.7.5 drv=1.7.3
devices=[('PCIE', '0123456789ABCDEF')]
model in=640x480 (NCHW uint8)
infer 1 frame [<zero input>]: npu_run=13.0ms wall=273.9ms persons=0
SELFCHK_OK
```
NPU 单帧 13ms；端到端 wall ~274ms 主要是 Python/NumPy 后处理（设备 3.6/1.13 无
cv2/PIL，NMS 纯 numpy 标量循环）。

### 3.2 A05/A06/A07 端到端（`--replay` 回放 P2 人帧集，真实 NPU + 真实 UDS）
回放 `frames_person.npz`（16 帧，step 1.0s 虚拟时钟），走完整 UDS 链路：
```
EVENT START person_...Z_1 (no_person_timeout=15s)
recording START file=.../rgb_person_...Z_1_....mp4.incomplete
vframe 1   person n=2 top=(500,77 67x159 0.69)
no person -> WAITING_FOR_CLEAR (keep recording 15s)
EVENT RESUME (person re-appeared, timer reset)
vframe 3   person n=3 top=(564,48 76x198 0.72)
...
EVENT END reason=clear (idle=15.0s, dur=29.0s)
recording STOP file=...mp4 bytes=330333 dur=3000ms
replay done: vframes=16 person_frames=10 final_state=IDLE
```
- **A05**：10/16 帧检出 person（conf 0.52–0.81），坐标在 640×480 内。
- **A06**：首帧检出 → `EVENT START` + `recording START`（自动开录）。
- **A07**：无人 15s → `EVENT END clear` + `recording STOP`（自动收尾，文件封装）。
- **抖动**：`WAITING_FOR_CLEAR → EVENT RESUME`（人重现重置计时）正确触发。

### 3.3 A08 录像绿框（主机 ffmpeg 解码抽帧 + 像素统计，非"实时预览")
```
RGB p4_a08_person.mp4 frame0..3: pure-green ≈ 2027 / 2040 / 2038 / 2689
NIR p4_nir_rec.mp4     frame50: pure-green = 288
```
绿框为 RGA 真绿 `0xff2c9615`（Y150/U44/V21，见 P3），**真正写入编码视频**
（H.264 640×480），不是 Web UI 或 JSON。两路均验证。

### 3.4 双路并发 + 优雅关停
`live.py --cam rgb` 与 `--cam nir` 同机并发 60s：
- 两路独立进程、独立 UDS、独立事件与录像目录，互不影响。
- RGB 无人保持 IDLE；NIR 触发事件（见 §4 误检）。
- 对录像中的 NIR 发 `SIGTERM` → 日志
  `shutdown: stopping active recording` → `recording STOP ... bytes=11882364`
  正常 finalize → 进程退出。
- VmRSS：live 进程 ~165MB（含 NPU 上下文 + 模型），无泄漏迹象（60s 平稳）。

---

## 4. 已知问题与调优项（诚实记录）

### 4.1 NIR 空房间误检（需调阈值，非代码缺陷）
60s 并发中 NIR 在**无人**场景持续检出右缘一个 `~45×174` 薄框（conf 0.45–0.61），
疑似灯光/三脚架被 YOLOv5n 当 person，导致 `WAITING_FOR_CLEAR ↔ RESUME` 抖动、
事件反复开。状态机本身正确（最终仍会按 15s 无人超时收尾）。
- **根因**：`conf_threshold_nir=0.45` 偏低 + YOLOv5n 对高对比细长物体易误报。
- **调优方向**（后续，不在本次改动）：提高 NIR 阈值到 0.5–0.55；或加最小框
  面积/宽高比过滤（人通常比 45px 宽）；或对同一框位置做时间维一致性判定。
- 本次**未**加魔法过滤器——避免用未经验证的启发式误伤真实小目标，留待有
  足够 NIR 真/假样本后标定。

### 4.2 `min_event_sec` 默认 3s < `no_person_timeout` 15s，正常路径不会"too_short"
`too_short`（事件过短删文件）需要 `事件时长 < min_event_sec`。正常参数下事件
时长 ≥ 15s（因为要等无人 15s 才停），恒 > 3s，故生产默认下 `too_short` 不会触发
（属预期：真正的人停留不会 <3s）。`too_short` 路径由 selftest [3] 用构造参数
覆盖验证。若业务想要"过短即丢"，应调小 `no_person_timeout` 或调大 `min_event_sec`。

### 4.3 端到端后处理 ~250ms 是 Python/NumPy 成本
NPU 仅 13ms，瓶颈在设备 Python 3.6 + NumPy 1.13 的 NMS/解码（无 cv2）。
2–5 fps 自节流下可接受；若未来要提速，需 C 扩展 NMS 或升 NumPy。

---

## 5. 复现

```sh
# 设备 /tmp/petrel-build（部署后）
# 自检（单元，无需 NPU）
cd src/detector && python3 live.py --selftest
# NPU 自检
python3 main.py --model /tmp/petrel-build/yolov5n_640x480.rknn --selfcheck
# 实时闭环（需对应 petrel-pipe 在跑）
python3 live.py --cam rgb --config /tmp/petrel-build/det_cfg.yaml
# 回放全链路验证（真实 NPU+UDS，虚拟时钟加速事件）
python3 live.py --cam rgb --config ... --replay frames_person.npz --replay-step-sec 1.0
```

模型：`yolov5n_640x480.rknn`
（SHA256 `6d6f280007808e917e187ab2536cd2bf22c9ff403193fd1853aa87ffb6c27bae`，
见 docs/MODEL_PROVENANCE.md）。`.rknn` 不入 git。

## 6. 变更文件（P4）
- `src/detector/live.py`（新增）：实时闭环 + 人物事件状态机 + 回放/自检
- `deploy/systemd/petrel-detector-rgb.service`、`petrel-detector-nir.service`（新增）
  替换单进程 `petrel-detector.service`
- `docs/P4_ACCEPTANCE.md`（本文件）
