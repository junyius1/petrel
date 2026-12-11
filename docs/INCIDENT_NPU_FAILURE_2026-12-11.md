# INCIDENT: RK1808 NPU 硬件故障 → CPU ONNX Runtime 降级（2026-12-11）

## TL;DR

外部 Aveo S11 / RK1808 NPU（vendor 1871，USB 接入）于 2026-12-11 07:54 前后
发生**硬件级故障**（USB 断连，error -71），固件重刷/驱动升级均无效。
detector 已切换至 **ONNX Runtime CPU 推理**降级路线，全链路（检测→事件→
录像→NAS 同步）真人过场验证通过。残留 NPU 栈（`npu-S11.service` +
`npu_transfer_proxy`）已停并 mask，消除 ~67% 的无效 CPU 占用，系统 load
从 ~12 降至 ~4。

**当前生产状态（2026-12-12 01:24 起）：detector 已切回 `.rknn`/NPU**
（散热改进后 30000 帧高负载烤机 0 错误，见 §7；`detector.backend` 标记
一键切换 NPU/CPU，commit 23a3f06）。2026-12-11 13:2x 时点的降级口径
（`npu-S11` masked + `.onnx`）已作废；当日 07:54 的 -71 断连未再复发。

## 1. 时间线

| 时间 (2026-12-11) | 事件 |
|---|---|
| ~07:43:47 | 最后一条正常 NPU 推理日志（`person n=1 npu=13ms`） |
| ~07:54 | 故障开始：内核 `usb 6-1: device descriptor read/64, error -71`、`USB disconnect, device number 2` |
| 07:54 后 | 仅剩空 `npu_acm` ACM 设备；每次开机 `npu-S11.service` 重刷固件 + 拉起 `npu_transfer_proxy`，NPU 始终不可用 |
| 上午 | NPU hang 触发 `npu_reboot_threshold=3` 自动重启 → 设备陷入重启循环（`/tmp` 被清空，Round 8 soak 数据与 Probe-2 部署丢失） |
| 应急 | `config.local.yaml`: `npu_reboot_threshold: 3 → 999`（备份 `.bak-npu-loop-*`）止住重启循环 |
| ~10:22 | 部署 CPU ONNX 路线（`onnx_bind.py` + `main.py` 后端选择 + `live.py` `is_npu` 门控 + 模型切 `.onnx`），detector 重启 |
| 10:29 | `systemctl stop npu-S11` + `systemctl mask npu-S11`；`npu_transfer_proxy` 消失，load 12.4 → 4.2 |
| 13:18–13:22 | 真人过场验证：RGB/NIR 均检出 person 并进入 `RECORDING`（详见 §4） |

## 2. 根因判定（硬件故障，已排除其他假设）

**内核证据（直接）：**
- `usb 6-1: device descriptor read/64, error -71`（EPIPE，设备无应答）
- `usb 6-1: USB disconnect, device number 2`
- 故障前更早出现 `xhci-hcd: ERROR Transfer event TRB DMA ptr not part of current TD ep_index 2`
- 之后仅出现空 `npu_acm` ACM 设备（链路在但设备本体失能）

**排除 OOM：** 可用 journal 内无 OOM killer 记录、无 page allocation failure /
ENOMEM；内存健康（total 1893 MB / used ~430 MB / available ~1340 MB / swap 0）。

**排除固件损坏：**
- 已装驱动 `firefly-3399pronpu-driver` 1.7.3 = apt 最新候选，无更新版本
- firmware 镜像 2023-08-05，overlay 副本与 base 副本 MD5 一致
- 每次开机 `npu-S11.service` 均重刷固件并启动 `npu_transfer_proxy`，NPU 始终不可用
  → 重刷无效，指向硬件（USB/PCIe 链路或 RK1808 本体）

**结论：** USB 控制器层 / 设备硬件故障。软件侧（firmware/driver）无修复手段，
需硬件更换（RMA）或换 NPU 卡。journal 证据已留存于设备，供报修引用。

## 3. 软件处置

### 3.1 CPU ONNX Runtime 降级路线（已上线）

- `src/detector/onnx_bind.py`（新）：ONNX 后端封装。RGB NHWC uint8 入，
  NCHW float32 /255 前处理（yolov5 训练口径），3 个 raw 张量 + run_us 出，
  与 RKNN 路径输出契约一致，`decode_yolo` 零改动。
- `src/detector/main.py`：`Detector` 按模型扩展名选后端（`.onnx` → onnx_bind，
  其余 → rknn_bind），`live.py` 对后端无感知；`--selfcheck` 双后端适配。
- `src/detector/live.py`：`is_npu = not model.endswith(".onnx")` 门控——
  CPU 路径的 init/infer hang **不记 NPU hang state**、不触发 AUTO REBOOT
  （否则 CPU 抖动会误触发整机重启）；告警文案区分后端。
- `config`：`detector.model` 切 `/opt/petrel/models/yolov5n_640x480_sim.onnx`。
  `npu_reboot_threshold` 保留 3（对 CPU 后端无效，NPU 恢复后自动生效）。

### 3.2 设备 Python 环境（firefly user site，不动系统）

- `onnxruntime 1.10.0`（aarch64 cp36 轮子；1.11+ 无 cp36 aarch64 构建）
- `numpy 1.19.5` **源码编译、不链 OpenBLAS**：预编译轮子内嵌 OpenBLAS 含
  `dotprod` 指令（本板 2×A72+4×A53 无 dotprod），import 即 SIGILL；系统
  numpy 1.13.3 过旧。
- 依赖：`flatbuffers` / `protobuf`；编译期 `python3-dev` + `cython 0.29.37`

### 3.3 线程策略与性能

- `intra_op_num_threads=2`、`inter_op_num_threads=1`（ORT 1.10 cp36 无
  `set_*` setter，属性赋值）；**不绑核**（调度器落 A72 快核：实测 A72
  615 ms vs A53 1535 ms，绑核反而可能落慢核）。
- 单帧推理实测（含前处理墙钟）：1 线程 639 ms；4 线程 364 ms；**2 线程
  360 ms**（>2 无增益）。
- 生产实测（真人过场）：`363–708 ms/帧`，detector 有效推理 ~1.5–2.5 fps。

### 3.4 NPU 栈拆除

- `sudo systemctl stop npu-S11`；`sudo systemctl mask npu-S11`
  （`/etc/systemd/system/npu-S11.service → /dev/null`，开机不再重刷固件/拉起 proxy）
- 效果：`npu_transfer_proxy`（空转 ~67% CPU）消失，load ~12 → ~4。

## 4. 验证（真人过场，2026-12-11 13:18–13:22）

- **RGB**：`person n=1 top=(198,449 26x31)` 连续检出，363–708 ms/帧，
  `cycle60s state=RECORDING person_frames=~100/60s`
- **NIR**（conf 0.45）：`state=RECORDING person_frames=13–25/60s`
- 两路均进入 `RECORDING`（事件 start_rec 触发）→ 检测→状态机→录像链路端到端可用
- 全程 0 重启、0 FATAL、0 WATCHDOG；detector RSS 稳态 ~109 MB 无增长
- 全 7 unit active、`NRestarts=0`；mem available ~1340 MB

## 5. 恢复 NPU 的操作路径（硬件更换后）

1. 换新 NPU 卡 / 修好 USB 链路，确认内核可枚举（`lsusb` 见 vendor 1871，
   `dmesg` 无 -71/disconnect）
2. `sudo systemctl unmask npu-S11 && sudo systemctl start npu-S11`
3. `--selfcheck` 确认 RKNN 路径可用
4. `config.local.yaml`: `detector.model` 换回 `..._640x480.rknn`，重启 detector
5. 观察 `npu=xx ms` 恢复 ~13 ms 量级、NPU hang 计数不再增长

## 6. 遗留 / 备注

- `npu_reboot_threshold: 999` 仅为重启循环应急值（设备 `config.local.yaml`
  未改回；仓库 example 保留 3 + 注释说明 CPU 路径不受其影响）。NPU 恢复后
  一并归 3。
- 日志字段 `npu=xxms` 在 ONNX 路径下实为 CPU 墙钟（字段名遗留，未改名以免
  破坏日志解析习惯）。
- Round 8 soak 数据与 `/tmp` 内 Probe-2 部署因重启循环丢失（`/tmp` 易失），
  最终 soak 报告需包含本节事故时间线；稳定后补一轮新 soak。
- 硬件报修材料：§2 内核日志 + 故障时间线（§1）。

  ## 7. 2026-12-11 晚 复测：散热改进后 NPU 高负载烤机（推翻 §2 硬件结论）

  **用户改进散热后要求复测"RKNN 跑 YOLO 会不会死"。结论：NPU 未死，
  30000 帧高占空比烤机 0 错误、0 重启，"需硬件更换/RMA"（§2/§5）在
  当前散热状态下不成立。当日 07:54 的 -71 断连为一次性事件（热致），
  复测全程未复发。**

  ### 7.1 设备状态（复测前，22:46 手动重启后）

  - `npu-S11` 由 masked 恢复为 active（unmask + start，重刷固件 + 拉
    `npu_transfer_proxy`），ntb 设备 `0123456789ABCDEF` 枚举，
    `--selfcheck --model .rknn` 通过：NPU run 13.6ms。
  - **生产 detector 仍跑 `.onnx`（CPU）**——复测只验证 NPU 存活，
    未切回生产（见 §7.4 待办）。

  ### 7.2 烤机结果（`scripts/hwprobe/npu_burn.py`，日志 `/userdata/nputest/burn.log`）

  | 项 | 值 |
  |---|---|
  | 帧数 | 30000 / 30000 ok，**0 错误**，`SUMMARY ... DONE_OK` |
  | 墙钟 | 1332.7s（~22min），e2e 22.5 fps |
  | NPU run | 13.3–13.6ms 恒定（perf_run），无退化 |
  | soc-thermal | 42–48°C（稳态），gpu 40–43°C |
  | 重启/hang | 0；`npu_hang.json` 无新增（仍为当日 09:38 的 10 条旧记录） |
  | dmesg | NPU 口（usb 4-1）烤机窗口内 **0 条** disconnect / -71；
    仅开机 6–19s 固件自举期间的正常重枚举（error -71×1 发生在
    t=8.4s boot，非负载期） |

  ### 7.3 负载口径（为什么这次是"真烤"）

  - 生产 `rknn_bind.infer` 路径 e2e ~657ms/帧，其中 **NPU 只占 13.4ms
    （占空比 ~2%）**，其余是 Python 层 921KB 输入拷贝（~463ms，
    ctypes 逐元素赋值）——naive stress 只压得动 CPU 压不动 NPU。
  - `npu_burn.py` 用常量输入 `memmove` 一次 + 每帧完整复刻生产 API 序列
    （每帧新建 input/output 结构体——驱动契约：`inputs_set` 必须与 `run`
    每帧配对，跨帧复用结构体实测会卡死在 `outputs_get`），e2e 降至
    ~44ms，NPU 占空比 ~30%、22fps 持续 22min。
  - 期间 SoC 仅 42–48°C：**新散热足够**，NPU 远未触及降频/热保护区。

  ### 7.4 遗留 / 待办

  - **生产已切回 RKNN**（2026-12-12 01:24，用户指令）：新增后端标记
    `detector.backend`（`rknn`/`onnx` 一键切换，`main.resolve_model`，
    commit 23a3f06），`config.local.yaml` 置 `backend: rknn` + 模型回
    `.rknn`，`npu_reboot_threshold` 999→3，清空 hang state（备份
    `.bak-onnx-*`），双 detector 以 `.rknn` 重启、NPU 后端运行正常。
    `npu-S11` 为复测手动 unmask 拉起（开机自启已恢复 active）。
  - 当日 22:46 的重启是**人工 `sudo /sbin/reboot`（本地 tty2）**，
    非热保护/非 NPU hang 自动重启（journal 实证），勿归因于散热。
  - **新故障（2026-12-12 ~01:22，独立于 NPU）**：RGB 相机（EP17WD，
    usb 5-1）USB 断连重枚举后 `VIDIOC_STREAMON: Protocol error`
    （petrel-pipe-rgb 反复重连失败、ffmpeg 直接抓流同样报错、USB
    软复位无效）→ RGB 路 detector 无帧可检（NIR 路正常 29.9fps）。
    处置：拔插 RGB 相机 USB / 检查供电；持续则报修相机。
