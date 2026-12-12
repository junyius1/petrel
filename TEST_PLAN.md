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

## 3. 各验收项测试方案（A01–A29）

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
| A16 | 双路 24h 连续采集（round 9 长稳） | L3：round 9 soak 纳入 rtsp（supervisor 管进程+日志探测，sampler 采 stats UDS/日志计数），`samples.jsonl` 趋势 | pipe 帧率不衰减；rtsp `fps_actual` 稳态 ≈15；RSS 无持续爬升；无异常退出/重启 |
| A17 | 上下布局拼接 | L3：RTSP 流抽 1 帧 → 人工目检 + 半区亮度/色彩统计 | 640×960，上半 RGB 彩色、下半 NIR 灰度 |
| A18 | 检测框保留 | L3：制造 person 事件，RTSP 流抽帧数纯绿像素 + 目检框与画面内容对齐（附加：与同事件录像抽帧对照） | 两路各自保留 YOLO 绿框且与画面对齐（同源 `nv12_bo`，`PRT_REQUEST_OVERLAY` op7） |
| A19 | RGA 合成实证 | L3：`strace -f` 查 rga 驱动路径（`/dev/dri/renderD128`/rga ioctl）、无 CPU 合成函数调用；`blit_avg`（60s cycle log）；对照组 `rtsp.compositor: cpu` 同跑对比 | strace 见 RGA 路径；DMA→DMA 无全帧 memcpy；`blit_avg < 2ms` 且显著低于 CPU 对照组（耗时差 + 对照组 CPU 高） |
| A20 | MPP 硬编 | L3：strace/日志证 MPP/VPU 路径；`top -p` 看编码线程 CPU；对照 libx264 软编同参数 10s | VPU 在位；编码 CPU 占用低（<5%/核）；显著低于软编同质量 |
| A21 | 外部 RTSP 拉流 | L3：host 侧 `ffprobe rtsp://<device>:8554/combined` | H.264 High / 640×960 / ≈15fps，可连续解码 |
| A22 | 手机 VLC 拉流 | L3（需用户手机）：VLC 打开 rtsp URL 播放 | 流畅播放，无花屏/马赛克（IDR 加入生效） |
| A23 | 手机 tinyCam 拉流 | L3（需用户手机）：tinyCam 播放 | 同上；多连接并存不互踢 |
| A24 | 手机悬浮窗/画中画 | L3（需用户手机）：VLC/tinyCam 小窗或 PiP | 小窗持续播放不黑屏 |
| A25 | 断连重连 | L3：多客户端并发拉流（含手机，如有）→ 断开 → 重连 | 视频恢复播放，服务端不重启；server 不崩；断连不影响其它客户端 |
| A26 | RTSP 进程故障隔离 | L4：`kill -9 petrel-rtsp` | pipe/detector/ctrl/ntfy 全不受影响；systemd 2s 内自动拉起恢复推流 |
| A27 | 24h 长稳（含 RTSP） | L3：round 9 soak（≥24h，同 A16），monitor RSS/fd/sync_diff/编码 stall/客户端断连 | 各进程 RSS 趋势平直、fd 数稳定、无服务异常退出、帧同步时间差无发散；mem_limit 未触发 |
| A28 | 帧同步 | L3：stats UDS `sync_diff` 分布（avg/p99）+ 触发降级路径观察 | 双源健康时 `sync_diff` avg/p99 达 PRD 目标（p99 ≤ 50ms）；降级半屏不卡死 |
| A29 | 单路故障 | L4：stop `petrel-pipe-rgb`（等价拔摄像头，UDS 不可达）~30s → start 恢复 | RTSP 流不中断（该半屏黑 + `SIGNAL LOST` 角标降级）；恢复后自动还原；检测/录像链路按 §10 行为不受影响 |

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
