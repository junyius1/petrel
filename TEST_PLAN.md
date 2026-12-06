# TEST_PLAN — Petrel NVR V1 测试方案

**原则（PRD §14.8/§14.9）**：不得弱化验收标准；不得虚构测试结果；所有重要
结论记录在档。**正式验收必须在 RK3399Pro 实际硬件上完成**，x86 本地只用于
单元/集成测试与不可用硬件时的逻辑验证（PRD §11.1）。

## 1. 测试分层

| 层 | 环境 | 工具 | 覆盖 |
|---|---|---|---|
| L1 单元 | x86 主机（conda py + numpy） | `live.py --selftest`、`main.py --selfcheck` | 颜色转换/状态机/clamp+过滤/队列/自检 |
| L2 集成 | 设备，真实 NPU + 真实 UDS，静态帧源 | `live.py --replay <npz>` | 推理+事件+录像+ntfy 全链路（无人场景也可打通） |
| L3 活体 | 设备，真实摄像头 | 常驻进程 + 现场观察/日志 | 真实场景检测、断连、故障注入 |
| L4 故障注入 | 设备 | USB deauthorize、错 IP 配置、kill -9、离线 cfg | 恢复/隔离/退避/崩溃对账 |

自动化脚本：`tests/`（`test_proto_sync.py` 协议同步、`uds_smoke.py` UDS 冒烟、
`tests/device/*.sh` 设备端验收脚本）+ 各 P 验收记录内联命令。

## 2. 自检基线（每次改动必跑）

```bash
# L1（主机或设备均可，无需 NPU/pipe）
python3 src/detector/live.py --selftest            # 5/5：NV12 往返/状态机×2/clamp/NIR 排除区
python3 src/detector/main.py --selfcheck           # 设备：NPU 就绪 + 单帧推理
python3 src/ctrl/main.py --selfcheck --config ...  # 依赖/目录/凭据/config
```

自检项语义（见 P4/P5_ACCEPTANCE §2）：NV12↔RGB 往返必须用 **2×2 同色块**
（4:2:0 内容属性）+ **int32**（numpy1.13 int16 溢出坑）；状态机用虚拟时钟
脚本化（normal 周期 / too_short 删除路径）；排除区用例固化 FP 与真人样本
（回归保护：默认 zones=[] 时行为与 P4 一致）。

## 3. 各验收项测试方案（A01–A15）

| # | 项 | 方案 | 判据 |
|---|---|---|---|
| A01 | RGB 采集 | L3：pipe 常驻，`PRT_STATS` 读 fps/last_frame_age | 640×480，AEP=0，持续 ≥28fps，看门狗无触发 |
| A02 | NIR 采集 | 同上 | 同上，记录实际 FPS |
| A03 | 双路并发 | L3：两路同开 30min+，期间拔一路（L4） | 互不影响；拔线侧 `reconnecting`，另一路帧率不掉 |
| A04 | RKNN 推理 | L2：`main.py --selfcheck` + `--replay` | `devices=[('PCIE',...)]`，`run_duration`≈13ms，零输入帧同样耗时（排除 CPU 回退） |
| A05 | 人体检测 | L2：COCO 对照集回放 + L3 真人 | 检出数/conf 与 host torch 参考对齐；空房间 0 误报（含 NIR 排除区） |
| A06 | 自动录像 | L2/L3：EVENT START 后 | `recording START`，文件落 `recs/<cam>/<date>/` |
| A07 | 自动结束 | L2/L3：无人 ≥ `no_person_timeout_sec` | `EVENT END reason=clear` + `recording STOP`；`too_short` 删文件 |
| A08 | 录像含框 | L2：回放带框 → 抽帧数纯绿像素；L3：现场录像同样抽帧 | RGB ~2000–2700 纯绿像素/帧；绿框颜色 (Y=150,U=44,V=21) |
| A09 | 本地存储 | L2/L3 | 录像先落本地 `recs/`，.incomplete→.mp4 rename，ffprobe 可完整解码 |
| A10 | NAS 同步 | L3：真实录像 → ctrl 上传 | 远端 size 一致 + SHA-256 回读一致 + rename 正式名 |
| A11 | 安全删除 | L3 + 代码铁律 | 仅 `verify_readback` 通过后删本地；回读 sha≠ 则 RETRY 且本地保留 |
| A12 | 断线恢复 | L4：NAS 离线（错 IP cfg）→ 恢复 | 离线期本地保留+任务 PENDING/RETRY 退避；恢复自动续传，不重复上传 |
| A13 | ntfy 告警 | L2/L3：事件 start/end；手机/订阅端收 | `ntfy SENT` 日志 + 订阅端收到；dedup 生效 |
| A14 | 故障隔离 | L4：ntfy 不可达 + 人物事件；NAS 不可达 + 录像产生 | 事件/录像/检测周期不受影响；同步失败不删本地（详见 P6） |
| A15 | 重启恢复 | L4：kill -9 各组件后重启 | pipe 清 stale .incomplete；detector 从 IDLE 重建；ctrl 对账队列续传 |

## 4. 故障注入方法（L4，可重复、非破坏）

- **摄像头断连/恢复**：`echo 0|sudo tee /sys/bus/usb/devices/<port>/authorized`
  （deauthorize）→ `echo 1` 恢复。等价拔插但安全可逆（P1 发现 D2：kernel 4.4
  上 `usb5 remove` 软件移除会损坏 USB3 控制器，禁用）。
- **NAS 不可达**：config 显式 `nas.ip` 指向不可达地址（凭据只填充缺省字段，
  config 显式值优先——此机制专为可测试性设计）。
- **ntfy 不可达**：`ntfy.url` 指向 `https://10.255.255.1/ntfy`。
- **进程崩溃**：`kill -9`（pipe/detector/ctrl 各一次，含上传中途 kill 制造
  UPLOADING 悬挂 + 远端 .part）。

## 5. 数据与工件

- 测试帧集（不入库，`/tmp` 工件）：`frames_person.npz`（RGB 16 帧）、
  `frames_nir.npz`（NIR 空房间 16 帧）、COCO val2017 top16 person。
- 每阶段验收记录含：命令、原始输出摘录、日志路径、时间戳。
- 录像/抽帧证据放 `/tmp/petrel-evidence/`（不入库，大媒体）。

## 6. 回归策略

- 每次改 detector：L1 selftest + L2 回放（人物帧召回 + NIR 空房间 0 误报）。
- 每次改 ctrl：L1 selfcheck + A10–A12 关键路径（同步/离线/恢复）抽测。
- 排除区参数变更：必须重跑 120 帧 NIR 实况 sweep + 3min 空房间 live
  （P5 标定流程）。
- P4→P6 已固化回归用例：int32 颜色、frag MP4 可恢复、排除区、异步 ntfy、
  年龄保护、单实例锁（各自对应一次真实踩坑，见 P4/P5/P6_ACCEPTANCE）。
