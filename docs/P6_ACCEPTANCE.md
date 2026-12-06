# P6 验收 — A14 故障隔离 + 长期稳定性加固（§10）

阶段目标：覆盖 PRD §12 最后一项 **A14 故障隔离**（NAS 或 ntfy 故障不
影响采集和录像）与 §10 长期稳定性要求。A14 的"NAS 侧"（A12 断线恢复）
与"ntfy 单元行为"（P5 §3.2）已分别验证过；本阶段做**组合场景端到端**
（全栈：pipe + detector + ctrl 并发）——结果发现并修复了 2 个真实问题。

**设备**：Firefly RK3399Pro AIO。
**验收时间**：2026-12-07。

---

## 0. 结论

| 验收项 | 要求 | 结果 |
|---|---|---|
| A14 ntfy 侧 | ntfy 不可用时人物事件/录像/检测主循环不受影响 | ✅ 通过（修复异步化后：事件完整、录像完整、主循环零阻塞） |
| A14 NAS 侧 | NAS 不可用时采集/录像/检测不受影响，本地保留 | ✅ 通过（任务 PENDING，本地文件在，恢复后自动续传） |
| §10 同步失败不删本地 | 后台同步失败不得删除本地文件 | ✅ 通过（A12/P5 已证 + 本阶段复验） |
| §10 存储监控/低空间告警 | 必须设置 | ✅ P5 `check_storage()`（`low_storage` ntfy） |
| 问题 1：ntfy 同步阻塞 | —— | 🔧 **发现并修复**（见 §1） |
| 问题 2：ctrl/pipe finalize 竞态 | —— | 🔧 **发现并修复**（见 §2） |

V1 验收表 A01–A15 至此**全部覆盖**（A01-A09 P3/P4，A10-A13/A15 P5，A14 P6）。

---

## 1. 问题 1：ntfy 同步发送阻塞检测主循环（A14 实测暴露）

**现象**：A14 场景 1（ntfy 指向不可达端点）中，人物事件全程 29s
虚拟时间被拉长到 **42s 真实时间**：`EVENT START` 在 `vframe 3` 的
`realt=153ms` 之后 7s 才落日志；事件 start 的 ntfy 失败重试
（3 次 × 5s timeout + 退避 ≈ 16s）+ event_end 失败（≈12s）**串行阻塞
检测主循环**——期间 `set_boxes` 停发（绿框冻结）、轮询停摆。

**根因**：`NtfyNotifier.send()` 在调用线程内同步 POST + 有限重试。
P5 §3.2 的"4.5s 有界"单元测试只证明了**单次** send 有界，未证明
**主路径吞吐不受影响**——这正是 A14 组合场景的价值。

**修复**（`src/common/ntfy_client.py`，异步化）：
- `send()` 只做 dedup/限频预检（微秒级）+ 入队立即返回，返回
  `(True, 'queued')`；
- HTTP POST + 有限重试移到**守护 worker 线程**（`ntfy-worker`）；
- 队列有界 `MAX_QUEUE=32`，满则丢弃并计数（`dropped_count`）——
  告警可丢，主路径不可卡；
- **dedup/限频窗口在入队时标记**（不是投递成功后）：ntfy 宕机时窗口
  内重复告警不再入队，避免 worker 队列被同一告警灌满。修复过程中
  自测发现初版按 key 去重失效（`_last_by_key` 从未写入），已修。

**修复后实测**：
- 主机单测：不可达端点 `send()` 返回 0.003s（原同步版 4.5–16s）；
- 设备 A14 场景 1（不可达 ntfy + 真实 NPU 回放）：事件 start/end、
  录像 START/STOP 全部正常，录像 298KB 非 0，`replay done
  final_state=IDLE`；检测周期（vframe realt 128–210ms）不受影响；
  ntfy FAIL 只记日志。
- ntfy 可达时正常投递（真实 ntfy.sh 发送成功，P5 事件告警链路不变）。

## 2. 问题 2：ctrl 与 pipe 的 finalize 竞态（A14 实测暴露）

**现象**：场景 1 的录像被 ctrl 在 pipe `recording STOP`（rename 去
`.incomplete`）后 **~1s** 内扫描入队并上传，DB 记录的 size 比 STOP
响应报告的最终 size 小（177718 vs 339677 字节）——若本地文件在
入队后又增长，远端就是**截断文件**且被标 SYNCED、本地被删。

**澄清**：pipe 的 `recorder_stop()` 是同步的（等 ffmpeg EOF 收尾 +
rename 后才回 STOP_REC 响应，`src/pipe/recorder.c`），所以**正常路径**
不存在"上传半截文件"——A14 实测的远端文件 SHA 与 DB 一致、ffprobe
有效。风险窗口在于：ctrl 扫描到 `.mp4` 的时机与 pipe 收尾完成之间
**没有任何协调**（ctrl 是独立进程），一旦任何环节使 finalize 滞后
（磁盘满、ffmpeg 慢退），铁律"校验完整才删本地"的"完整"就失去保证。

**修复**（`src/ctrl/main.py` 扫描 + 配置 `ctrl.file_age_guard_sec=10`）：
只同步 `mtime` 距今超过 10s 的 `.mp4`。poll 周期 5s，正常文件最多多等
1–2 个 poll 周期；对"正在被收尾"的文件天然免疫。

**修复后实测**：录像刚生成（age<10s）立即跑 `ctrl --once` → 不
入队不同步（年龄保护生效）；age>10s 后再跑 → 正常入队 → 上传 →
SYNCED → 删本地，全链路无回归。

## 3. 附带修复：`--replay` 路径未接 P5 新特性

P5 把 box_filter 排除区与 ntfy 只接进了 `run_live`（生产路径）；
`run_replay`（验证路径）仍是 P4 老逻辑（无过滤、无 ntfy）——A14
场景 1 因此"没发 ntfy"暴露了该缺口。已把 `box_filter_spec` +
`build_notifier` + `notify_event` 同样接入 `run_replay`（验证路径与
生产路径行为一致）。

## 4. A14 组合场景矩阵（全栈并发：2 pipe + 2 detector + ctrl）

| # | 场景 | 证据 |
|---|---|---|
| 1 | ntfy 不可达 + 人物事件（真实 NPU 回放） | 事件 START/STOP 完整、录像 298282B 非 0、检测周期 128–210ms 不受影响、`replay done IDLE`、ntfy 失败仅日志 |
| 2 | NAS 不可达（错 IP 覆盖）+ 待同步录像 | 任务 `PENDING`(attempts=0)、**本地文件保留**、采集/录像/检测不受影响（同期 pipe fps 正常） |
| 3 | NAS 恢复后 | `NAS 已连接` → 自动续传 → `SYNCED 已删本地`，无重复上传 |
| 4 | 年龄保护 | 新文件(age<10s) `--once` 不同步；age>10s 正常同步 |
| 5 | 单实例锁（P5 新增） | 第二个 ctrl `another instance holds ...lock -> exit (0)` |

双路独立性在 P5 已全程验证（NIR USB 断连 RGB 不受影响），本阶段
全栈并发运行期间两路互不干扰复验通过。

## 5. 已知边界（不阻塞 V1）

- **录像时长 ≠ 事件时长**：事件 `dur` 是状态机 wall clock（29s
  虚拟/真实），录像 mp4 时长取决于 start_rec 时流内帧的时间基
  （非关键帧起录时长偏短，如 0.7–4.3s 量级差异）。这是
  `-f h264` 裸流 + `-framerate` 定时间基的固有属性，文件本身
  ffprobe 有效、可播放（A08/P4 已验证绿框烧录）。若要"录像时长
  对齐事件时长"需 pipe 侧时间基改造，超出 V1 范围，记录备查。
- ntfy worker 为守护线程：进程退出时未发完的告警丢弃（设计如此：
  告警可丢，退出不可卡）；live 优雅退出前 `flush(2.0)` 给在途告警
  最多 2s 排空。
- `file_age_guard_sec` 使"刚结束的录像进 NAS"最多多等 ~10s，对
  事件录像（分钟级）无感知影响。

## 6. 自检

```
live.py --selftest        5/5（设备 + 主机）
ctrl --selfcheck          PASS（设备）
ntfy 异步单测（主机）     不阻塞/dedup/限频/真实投递 全过
```
