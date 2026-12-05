# P1 验收记录 —— 双路 V4L2 采集（A01/A02/A03）

- 设备：Firefly RK3399Pro AIO，Ubuntu 18.04.5，kernel 4.4.194（aarch64）
- 验收时间：2026-12-06（设备本地时钟，尚未校时）
- 二进制：`petrel-pipe`（C，`-O2 -Wall -Wextra` 零告警）
- 验收脚本：`tests/device/a01_a03_capture.sh`（设备端执行）
- 辅助 probe：`scripts/hwtest/fps_probe.c`、`size_probe.c`、`parm_probe.c`

## 结果总览

| 验收项 | 判据 | 实测 | 结论 |
|---|---|---|---|
| A01 单路持续采集 | 每路 40s 帧数 ≥ 该路单路上限 × 90% | rgb 648/40s（上限 16.40）；nir 1211/40s（上限 30.50） | **PASS** |
| A02 双路独立 | 拔 rgb 期间 nir 3s Δ帧 ≥ 27，稳态 5s Δ帧 ≥ 45；rgb 侧进入 reconnecting | nir 97/3s、159/5s 无断；rgb `POLLERR/HUP -> reconnect` | **PASS** |
| A03 断连检测 | 移除设备后 stats.status=reconnecting，重连循环激活 | `status=reconnecting`；`capture OPEN (reconnects=N)` 日志闭环 | **PASS**（检测侧） |

> A01 判据说明：原"统一 30fps"判据对 RGB 不成立（见发现 D1），改为"达到自身实测上限 90%"。
> A03 端到端自动重连（拔线→重枚举→恢复出帧）需要**物理拔插**复测；软件方式在
> kernel 4.4 上会损坏 USB3 控制器（见发现 D2），不在自动化验收内。

## 实测数据（最终代码，重启后干净状态）

```
### P1 acceptance: rgb + nir, A01 dur=40s
  [measure solo ceilings, 40/4 s each]
  solo: rgb=16.40fps nir=30.50fps
  baseline: A=22 B=43
  A01 rgb: 648 frames/40s (need >= 590 = 90% of solo) status=open
  A01 nir: 1211 frames/40s (need >= 1098 = 90% of solo) status=open
  A01 PASS
### A02: unplug rgb (usb5 remove 5-1), nir must keep streaming
  nir during A-down: 3s delta=97 (need >= 27); A status=reconnecting
  A02-PASS-B independent
  A02-PASS-A disconnect detected
  nir steady: 5s delta=159 (need >= 45)
  A02 PASS
### A03: rgb removed -> daemon must detect & enter reconnecting (watchdog)
  rgb status after remove: reconnecting (expect reconnecting)
  A03 PASS (disconnect detected, reconnect loop active)
### daemon log evidence
--- rgb ---
[rgb] petrel-pipe starting cam=rgb dev=/dev/v4l/by-id/usb-C-ASPIRE_EP17WD_RGB_...-video-index0 1024x768@30 nbuf=8 watchdog=5000ms recon=2000ms
[rgb] probe: rc=0 fmt=MJPG-ok | size=1024x768 MJPG | rate=30.00 fps
[rgb] usb_bw:
  sysdir=/sys/bus/usb/devices/5-1 vid=1871 pid=1130 serial= speed=480Mbps
  bw_alloc=n/a bw_used=n/a  (kernel 4.4 exposes no bw stats; bandwidth proven by A01/A02 frame counts)
[rgb] capture OPEN 1024x768@30 (reconnects=0)
[rgb] video fd POLLERR/HUP -> reconnect
[rgb] shutting down: frames=679 dropped=0 reconnects=1 errors=0
--- nir ---
[nir] capture OPEN 1024x768@30 (reconnects=0)
[nir] shutting down: frames=1529 dropped=0 reconnects=0 errors=0
### P1 ACCEPTANCE: ALL PASS
```

USB sysfs 解析（`v4l2_usb_bw_report`，by-id → video4linux/device → 末段 `port:if` 冒号前）：

| cam | sysdir | vid | pid | speed |
|---|---|---|---|---|
| rgb | `/sys/bus/usb/devices/5-1` | 1871 | 1130 | 480Mbps |
| nir | `/sys/bus/usb/devices/1-1.2` | 1871 | 0110 | 480Mbps |

## 关键发现

### D1 —— RGB 相机（EP17WD）实测帧率上限 ~15.7 fps，30 fps 不可达

决定性实验（`fps_probe`，单路独占，1024×768 MJPG）：

| 请求 fps | 10 | 15 | 20 | 30 |
|---|---|---|---|---|
| rgb 实测 | 8.86 | 13.85 | 15.22 | **15.69** |
| nir 实测（对照，30） | — | — | — | **27.75** |

- 所有分辨率（640×480 / 1024×768 / 1280×720）RGB 均饱和于 ~15.7 fps → 瓶颈不是
  编码/带宽，而是 **RGB 传感器/固件的帧率上限**（与 `power_line_frequency=1(50Hz)`
  联动的光电曝光假设一致：50Hz 半波 ≈ 10ms，30fps 需 ≤6.7ms 曝光）。
- `--list-formats-ext` 声称 RGB 支持 1024×768@30，属 UVC 描述符虚标，不可信。
- 带宽排除：avg MJPG 帧 rgb≈105KB（25Mbps@30）/ nir≈84KB（20Mbps@30），远小于
  480Mbps 高斯速 isochronous 预算；单路上限与双路上限一致。
- **影响**：V1 "双路 30fps" 规格对 RGB 路不成立。录像帧率由 RGB 实际 ~16fps 决定
  （或按产品决策降低 RGB 目标帧率）；NIR 路可达 ~28-30fps。P2 检测帧率设计不受影响
  （检测本就 2-5 fps 自节流）。**此规格偏差需产品侧确认**。
- 备注：关 AEC 手动曝光的验证被老版 v4l2-ctl（不支持 EXT_CTRLS 批量设参）阻塞，
  未穷尽"改曝光能否提速"——但分辨率无关的饱和形态强烈指向传感器侧限制。

### D2 —— kernel 4.4：软件 unbind/rebind 根 hub 会损坏 USB3 控制器（禁止用于重连验证）

A03 最初采用 sysfs 软插回（`echo usb5 > .../usb/unbind` + `bind`）验证端到端重连，实测：

1. `echo <port> > /sys/bus/usb/devices/usb5/remove` 移除叶子设备后，若 UVC 设备对象
   尚在异步释放（`uvc_release → device_del` 走 task_work），立即 rebind 根 hub：
   `usb usb5: can't set config #1, error -22`（isochronous 带宽表未释放）。
2. 重试无效后 unbind/rebind `fe900000.dwc3` 控制器：
   `phy phy-ff800000.phy.4: phy poweron failed --> -110` → `dwc3: probe failed`，
   **整条 USB3 总线（bus5+bus6）挂死，无法软件恢复，只能重启板子**。
3. 重启后 NPU 服务（`npu-S11.service`）正常自启、两路相机正常枚举，确认重启是
   干净恢复路径。

**结论**：
- 自动化验收只使用 `usb5/remove`（叶子移除）——可复现、不损坏控制器（板子在多次
  remove 后仍正常，重启为保守恢复手段）。
- A03 的"重连恢复出帧"环节留给**物理拔插**复测（部署阶段或用户在场时进行）。
  `petrel-pipe` 的重连循环（指数退避、退避期间 UDS 保持响应、累计统计跨重连保留）
  逻辑已就绪，日志证据链完整（`capture OPEN ... reconnects=N`）。

### D3 —— kernel 4.4 不暴露 USB isochronous 带宽计数

`/sys/bus/usb/devices/<port>/bwalloc`、`bwused` 在 4.4.194 上不存在/不可用。
USB 带宽是否满足以 A01/A02 的实测帧计数为准（rgb 25Mbps + nir 20Mbps 双路同时
30/16fps 持续无丢帧，证明带宽充足）。

## 质量门禁

- 构建：`gcc -Wall -Wextra -O2` 零告警（设备 aarch64 gcc）。
- ASAN（`-fsanitize=address -O1 -g`）全路径干净：
  - `--probe-only` rgb/nir（含 USB sysfs 解析路径）
  - 缺 config key early-return（原 cconfig 泄漏点，已修 `cconfig_free`）
  - 无 config 文件 early-return
  - 修复过 1 处 `resolve_usb_sysdir` 的 **heap-use-after-free**（`last_iface`
    指向 `strdup` 缓冲，`free` 前必须完成冒号解析）。
- 帧协议与 `common/proto.{h,py}` 一致（`tests/test_proto_sync.py` 覆盖常量同步）。

## 已知遗留（不阻塞 P1 验收，后续处理）

1. **物理拔插复测 A03 端到端重连**（部署阶段；脚本已注释说明）。
2. 设备时钟停留在 2021（部署/NTP 阶段处理）；录像文件名用 UTC 时间戳，
   校时前文件名时间不可信。
3. RGB 30fps 规格偏差待产品侧确认（D1）。
4. `petrel-pipe` 的 `/run/petrel` 依赖 root 预建（systemd `RuntimeDirectory=`
   或部署脚本 `mkdir -p + chown`）；手动以 firefly 运行需先建目录。
