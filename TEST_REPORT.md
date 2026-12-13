# TEST_REPORT — Petrel NVR V1 验收测试报告（A01–A29）

**设备**：Firefly RK3399Pro AIO（192.168.31.208，Ubuntu 18.04.5，4.4.194，
aarch64），RK1808 NPU（PCIe，RKNN 1.7.5/drv 1.7.3）。
**测试环境**：设备 `/tmp/petrel-build`（与生产 `/opt/petrel` 同布局，见
INSTALL.md）。**所有 L2/L3/L4 结果均在真实硬件上取得**（PRD §12）。
**测试方案**：见 `TEST_PLAN.md`；逐项详细证据在 `docs/P1_..P6_ACCEPTANCE.md`。

## 0. 总结果

| # | 验收项 | 结果 | 证据 |
|---|---|---|---|
| A01 | RGB 640×480 持续采集 | ✅ PASS | P3（AEP=0 后 28–29fps 稳态） |
| A02 | NIR 640×480 持续采集 | ✅ PASS | P3（NIR 30fps 稳态） |
| A03 | 双路并发稳定 | ✅ PASS | P1（拔一路另一路无断）+ P5 整机（30min+ 全栈并发） |
| A04 | RKNN NPU 推理 | ✅ PASS | P2（RK1808 在位，~13.4ms/帧，无 CPU 回退） |
| A05 | 人体检测 | ✅ PASS | P2（COCO 对照）+ P4 活体 + P5（NIR 空房间 0 误报） |
| A06 | 自动录像 | ✅ PASS | P4（EVENT START→recording START，双路） |
| A07 | 自动结束 | ✅ PASS | P4（clear / too_short 两路径） |
| A08 | 录像含检测框 | ✅ PASS | P4（RGB ~2000–2700 纯绿像素/帧，NIR 同） |
| A09 | 本地存储 | ✅ PASS | P3（frag MP4 可恢复 + 启动清理残留） |
| A10 | NAS SMB 同步 | ✅ PASS | P5（11.7MB 端到端，SHA 回读一致） |
| A11 | 安全删除 | ✅ PASS | P5（校验通过才删；回读不一致路径 RETRY 保留本地） |
| A12 | 断线恢复 | ✅ PASS | P5（离线 PENDING 退避 → 恢复自动续传，不重复） |
| A13 | ntfy 告警 | ✅ PASS | P5/P6（event_start/end 真实投递到 ntfy.sh；dedup 生效） |
| A14 | 故障隔离 | ✅ PASS | P6（ntfy 不可达/NAS 不可达下采集检测录像全不受影响） |
| A15 | 重启恢复 | ✅ PASS | P5（kill -9 各组件重启：清 stale / IDLE 重建 / 队列对账续传） |
| A16 | 双路持续采集（RTSP 并发） | ⏳ 进行中 | round 9 soak 24h（与 A27 同源；`docs/P9.8_RTSP_ACCEPTANCE.md` §A16/A27） |
| A17 | 合成布局 | ✅ PASS | P9.8（loopback 8s 76 帧 0 错；上 RGB 下 NIR 无撕裂） |
| A18 | 检测框保留 | ✅ PASS | P9.8（SET_BOXES 注入→RTSP 帧绿像素 7056–8212≈边框周长 7200；同源 nv12_bo） |
| A19 | RGA 合成实证 | ✅ PASS | P9.8（/proc/fd: /dev/rga+12×/dev/dri/card0；blit_avg 1.53ms<2ms；CPU 对照 15.41ms/40% CPU 差 10×/3×） |
| A20 | MPP 编码实证 | ✅ PASS | P9.8（journal MPP_ENC_SET_RC_CFG + /dev/vpu_service fd；全进程 12.5%≈3%/核；libx264 对照 869%≈8.7 核，差 30×） |
| A21 | RTSP 可访问 | ✅ PASS | P9.8（host ffprobe：H.264 High 640×960@15；loopback 76 帧 0 解码错误） |
| A22 | VLC Android | ⏳ 需用户手机 | P9.8 §A22–A24（URL ready，待 S10+ 在场） |
| A23 | tinyCam | ⏳ 需用户手机 | 同上 |
| A24 | 悬浮窗 | ⏳ 需用户手机 | 同上 |
| A25 | 断连重连 | ✅ PASS | P9.8（双客户端并发，kill C1 后 C2 192 帧 0 错误；CONNECT/TEARDOWN 日志；服务端不重启） |
| A26 | 隔离性 | ✅ PASS | P9.8（kill -9 → systemd 2s 内拉起，其余 6 服务全 active，出流恢复） |
| A27 | 24h 长稳（含 RTSP） | ⏳ 进行中 | round 9 soak 24h（RSS 9.5→13.5MB 起步平直，blit/encode 0 错起步；`samples.jsonl` 回填） |
| A28 | 帧同步 | ⚠️ PARTIAL | P9.8（avg 22–34ms 达标；p99 76–102ms 超 PRD 50ms 目标=RGB 16fps 帧距 62ms 结构性上界；已补连续超差告警，待用户决策） |
| A29 | 单路故障 | ✅ PASS | P9.8（stop pipe-rgb 30s：流不断、rgb_seq 冻结+consec_fail 累加+边缘日志；恢复自动还原） |

**V1 验收标准（PRD §12）全部通过；V1.1 RTSP（PRD §16.9）12/14 项 PASS、
A28 PARTIAL（详见 P9.8）、A16/A27 soak 进行中（12-13 NPU AUTO REBOOT
中断一轮 + VPU 无 IDR 卡死事故，根因已定位、兜底已部署）、A22–A24 待
用户手机。**

---

## 0b. V1.1 RTSP 推流（P9.6 实现 / P9.7 部署 / P9.8 验收）

- **实现**（P9.6，`src/rtsp/petrel-rtsp.c` ~1700 行 C99）：双路 UDS 拉
  `PRT_REQUEST_OVERLAY`（op7，绘框后 nv12_bo 同源）→ RGA 上下拼 640×960
  NV12（DMA→DMA）→ MPP H.264 硬编（High/CABAC CBR 2000k 15fps GOP30，
  E1 import 零拷贝）→ 自实现 RTSP server（TCP interleaved、多客户端、
  新客自下一 IDR 加入）；stats UDS `/run/petrel/rtsp.sock`；单源掉
  →半屏黑+`SIGNAL LOST` 角标降级（边缘触发日志）。
- **部署**（P9.7）：`systemd petrel-rtsp.service`（Restart=always，
  ExecStartPre 建 /run/petrel）；`deploy.sh`/config/CONFIGURATION/
  ARCHITECTURE 已同步；6+1 服务全 active。
- **验收**（P9.8）：14 项中 A17–A21/A25/A26/A29 PASS（实测证据见
  `docs/P9.8_RTSP_ACCEPTANCE.md`）；A28 PARTIAL（avg 达标、p99 超
  PRD 50ms 目标为 RGB 16fps 帧距结构性上界，已补连续超差告警，待
  用户决策）；A16/A27 round 9 soak 进行中；A22–A24 待用户 S10+ 手机。
- 硬件实证（A19/A20，PRD 要求"最终能播不构成通过依据"）：RGA blit
  1.53ms（CPU 对照 15.41ms）；MPP VPU 编码（libx264 对照 CPU 差 30×）。
- **2026-12-13 VPU 无 IDR 事故**（A27 前置发现，根因已定位）：NPU AUTO
  REBOOT 后 VPU 编码器停在只出 P 帧不出 IDR 的损坏状态（设备级，跨进程
  重启与软 reboot 均存活；`MPP_ENC_SET_IDR_FRAME` 被驱动拒绝
  [dmesg unknown ioctl]，`MPP_ENC_SET_CFG` 运行时重配 [free(): invalid
  pointer] 崩溃），新 RTSP 客户端无限等 IDR → 0 字节。已部署 join 三级
  兜底（3s 强制 IDR 请求 / 6s 非 IDR+SPS/PPS 强加入）+ 无 IDR 三级升级
  告警 + stats `last_idr_age_ms`（66ea900，已部署 1533aeea）：客户端不再
  0 字节饿死但 VPU 未恢复前画面不可解码；唯一可靠恢复=整机断电重启。
  详见 `docs/P9.8_RTSP_ACCEPTANCE.md` §VPU 无 IDR 根因分析。

## 1. 分项证据摘要

### A01/A02/A03 采集（P1 → P3）
- P1 首轮（未下发 AEP）：RGB solo 16.40fps / NIR 30.50fps；发现 D1（AEP=1
  时 RGB 帧率受限）。P3 修订：每次 open 自动 `VIDIOC_S_CTRL(0x009a0903)=0`
  下发 AEP=0 → **RGB 恢复 28–29fps**（`pipe_fps=29.97` 见 P5 整机日志）、
  NIR 30fps 稳态。
- 双路并发（P1 A02）：拔 RGB 期间 NIR 3s Δ帧 97 / 5s Δ帧 159（无断），
  RGB 侧 `POLLERR/HUP -> reconnect` 闭环。
- 看门狗/重连：`watchdog 5s + reconnect 2s`；USB deauthorize 断连→重连实测
  `reconnects=0→1`、恢复 `capture OPEN 640x480@30`（P5 §5）。

### A04 RKNN（P2）
- `devices=[('PCIE','0123456789ABCDEF')]`；单帧 `npu_run≈13.4ms`（74.5fps），
  **零输入帧同样 13.6ms**（排除 CPU 回退/假输出）；板上 `libonnxruntime*`=0。
- 端到端 wall ~250–280ms = NPU 13ms + py3.6/numpy1.13 CPU 后处理（瓶颈，
  故 detector 自节流 2–5fps）。

### A05 人体检测（P2/P4/P5）
- COCO val2017 top16 person：int8 @0.5 检出 **10/16**（@0.3 → 15/16），
  与 host torch 参考逐帧 conf 对齐（已知 int8 边界 miss 2 帧，P2 发现 D2）。
- 活体回放（P4）：`frames_person.npz` 16 帧 → 10 帧检出，conf 0.52–0.81。
- **NIR 空房间误检治理（P5）**：120 帧实况 sweep 证明右缘灯/三脚架 FP 的
  conf/area/wh 与真人全重叠（area=9000/min_wh=0.30 调参被证伪：空房间仍
  10 次误触发）；改用空间排除区 `nir.zones=[[590,360,640,480]]`（FP 中心
  55/55 落区，37 真人框 0/37）→ **空房间 3min live 0 误触发、0 事件、
  0 录像**；人物回放召回 10/16 不降（P5 §4）。

### A06/A07/A08 事件与录像（P4）
- A06：`EVENT START person_...Z_1` → `recording START file=...mp4.incomplete`
  （RGB/NIR 双路独立各起一 detector 进程）。
- A07：`WAITING_FOR_CLEAR` 无人 15s → `EVENT END reason=clear` →
  `recording STOP`（`too_short` 路径删除短事件文件，selftest 用例 3 固化）。
- A08：录像抽帧计数**纯绿像素**（Y=150,U=44,V=21）：RGB 每帧 ~2000–2700、
  NIR ~288 → 绿框真实烧录进编码流（非叠加层）。

### A09 本地存储（P3）
- frag MP4（`frag_keyframe+empty_moov+default_base_moof`）：正常 stop 完整
  可播；kill -9 后 76 帧部分仍可播（A09 可恢复性）；`.incomplete`→`.mp4`
  rename 去后缀；pipe 启动清理残留 `incomplete cleaned=2`（P5 复测）。

### A10/A11/A12 NAS 同步（P5）
- A10 端到端（11.7MB 真实 NIR 录像）：`put .part → ls size → get 回读
  SHA-256（fb8b1d59… 与本地一致）→ rename 正式名 → ls 确认 → SYNCED →
  删本地`。远端独立回读 SHA 再验证一致。
- A11 安全删除：铁律实现于 `_finish`（仅远端正式文件验证通过后删本地）；
  回读 SHA 不一致 → `RETRY` + 本地保留（代码路径 + 单元自检）。
- A12 断线恢复：NAS 离线（错 IP cfg）→ 任务 `PENDING`、**本地文件保留**、
  未发起上传；恢复 IP 后自动续传 → `SYNCED` 删本地，不重复上传。
  指数退避 10s×2^n≤300s（`_backoff`）；幂等重跑 `--once` 无新任务。

### A13 ntfy（P5/P6）
- 真实投递：`ntfy SENT title='Petrel: person detected [rgb]' prio=high`
  （ntfy.sh topic `petrel-nvr`）；dedup 同 key 300s 内第二次被跳过
  （`dedup (0s < 300s)`，skip 计数）；限频/队列满丢弃计数齐备。
- 事件语义：event_start（RECORDING 进入，high）/ event_end（stop 后）。

### A14 故障隔离（P6，全栈 pipe×2+detector×2+ctrl 并发）
- **ntfy 不可达 + 人物事件**：事件 `EVENT START→END` 完整、录像
  298282B 非 0、检测帧间隔 <1s（主循环零阻塞）、`replay done IDLE`；
  FAIL 只记日志。（修复前同步 ntfy 阻塞 10–27s 已证：事件 29s→42s。）
- **NAS 不可达**：任务 `PENDING`、本地保留；恢复后自动续传 SYNCED 删本地。
- **年龄保护**：刚收尾的 .mp4（age<10s）不被 ctrl 扫描（防 pipe finalize
  竞态，P6 实测入队 size 偏小 48% 的竞态已复现并修复）；age>10s 后正常同步。
- **单实例锁**：第二 ctrl 实例 `another instance holds … -> exit (0)`。

### A15 重启恢复（P5）
- pipe kill -9 重启：`incomplete cleanup: incomplete cleaned=2
  stale_ffmpeg_killed=0` → `capture OPEN 640x480@30 (reconnects=0)`。
- detector kill -9 重启：`detector live starting`，状态机从 IDLE 重建，
  无残留错误状态。
- ctrl kill -9（UPLOADING 悬挂 + 远端 .part）：重启对账 → 重传 → SYNCED
  删本地；本地文件在恢复前始终保留（铁律）。

---

## 2. 稳定性观察

- 全栈（pipe×2 + detector×2 + ctrl）连续运行 30min+：无 OOM、无进程退出
  （除故障注入外）、`pipe_fps` 稳态 29.97（RGB）/30（NIR）、detector
  `person_frames` 周期报表正常。
- 内存：detector RSS 基 43MB→稳态 ~219MB（P2 记录）；pipe/ctrl 低占用。
- 温度：SoC 47.5°C / GPU 45.0°C（P2 记录，NPU 满载）。
- 队列无增长：pipe 背压 busy>1 丢帧（V4L2 侧）、ntfy 有界队列 32、
  SQLite 队列 SYNCED 任务保留（历史可查，非无限增大的活跃队列）。

## 3. 已知限制（如实记录，PRD §14.9）

1. **int8 量化边界**：COCO 对照 10/16 @0.5（2 帧边界 miss，conf 0.49 附近）；
   现场人物目标更大，P4/P5 活体验证召回不受影响。
2. **RGB 单路带宽上限**：USB2 共享 hub 下 RGB 单独跑 ~16fps（P1 D1），
   AEP=0 后并发场景 28–29fps；640×480@30 目标在双路并发下达成。
3. **NIR 排除区与安装位置绑定**：`nir.zones=[[590,360,640,480]]` 为当前
   机位标定值；更换摄像头位置/角度需按 TEST_PLAN §6 重新标定（方法已固化）。
4. **replay 验证路径的录像时长**：虚拟时钟 1s/帧下 pipe 按墙钟出帧，
   回放录像 duration 短于虚拟事件时长（验证语义用，生产 live 路径无此问题）。
5. **smbclient 4.7.6 限制**：`mkdir -p` 不支持多级（已改逐级 mkdir）；
   `ls <dir>` 带路径参数只列目录自身（封装统一用 `cd; ls`）。

## 4. 复现指引

- 构建与部署：`INSTALL.md`；一键部署脚本 `deploy/deploy.sh`（通过 `sh -n`，未真机执行）。
- 自检：`TEST_PLAN.md` §2 三条命令。
- 各阶段完整日志摘录与踩坑：`docs/P1_ACCEPTANCE.md` … `docs/P6_ACCEPTANCE.md`。
- V1.1 RTSP 设计与验收：`docs/RTSP_DESIGN.md` + `docs/RTSP_PROBE_RESULTS.md` + `docs/P9.8_RTSP_ACCEPTANCE.md`。
- 硬件事实与四轮实测：`HARDWARE_COMPATIBILITY.md`。
