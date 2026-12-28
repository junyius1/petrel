# Petrel NVR V1 — 系统架构

**设备**：Firefly RK3399Pro AIO（aarch64 / Ubuntu 18.04.5 / 内核 4.4.194）
+ 两路 USB 摄像头（RGB EP17WD / NIR EP17LM）。推理后端（2026-12-18 起默认
ONNX Runtime CPU；RK1808 NPU/RKNN 1.7.5 为可选加速路径，`detector.backend`
切换，见 CONFIGURATION.md）。

**成功标准（PRD §15）**：双路稳定采集，实时 person 检测（ONNX CPU 默认 /
NPU 可选），自动产出带检测框的事件录像，可靠上传 NAS，ntfy 推送告警。

---

## 1. 进程拓扑（6 个自治进程）

```
                 ┌────────────────────────────────────────────┐
                 │  petrel-pipe --cam rgb   (C, systemd)      │
  USB RGB  ─────▶│  V4L2 MJPG → MPP 硬解 → RGA → MPP 硬编 →  │──▶ /run/petrel/pipe-rgb.sock (UDS)
  EP17WD       │  recorder(frag MP4)                          │
                 └────────────────────────────────────────────┘
                 ┌────────────────────────────────────────────┐
  USB NIR  ─────▶│  petrel-pipe --cam nir   (C, systemd)      │──▶ /run/petrel/pipe-nir.sock (UDS)
  EP17LM       └────────────────────────────────────────────┘

  ┌───────────────────────────┐     UDS      ┌───────────────────────────┐
  │ petrel-detector --cam rgb │ ────────────▶│ petrel-pipe (rgb)         │
  │  (Python, live.py)        │  req_frame / │   拉帧/画框/启停录像      │
  │  推理(ONNX CPU/NPU)+事件状态机│  set_boxes / │                          │
  │  start/stop_rec + ntfy    │  start/stop  │                          │
  └───────────────────────────┘              └───────────────────────────┘
  ┌───────────────────────────┐     UDS      ┌───────────────────────────┐
  │ petrel-detector --cam nir │ ────────────▶│ petrel-pipe (nir)         │
  └───────────────────────────┘              └───────────────────────────┘

  ┌────────────────────────────────────────────────────────────┐
  │ petrel-ctrl (Python, main.py) —— 单实例(flock)             │
  │  扫描 recs/**.mp4 → SQLite 队列 → smbclient 事务上传 NAS   │
  │  存储监控 + 系统 ntfy（nas_offline/recovered/low_storage/  │
  │  sync_backlog）；崩溃恢复对账；离线指数退避                 │
  └────────────────────────────────────────────────────────────┘

  ┌────────────────────────────────────────────────────────────┐
  │ petrel-rtsp (C99, P9.6) —— 只读消费者, 不碰录像/检测通路   │
  │  拉 pipe-rgb/nir UDS (req_frame 640×480 NV12, 各 15fps)    │
  │  → RGA 上下垂直拼 640×960 NV12 (DMA→DMA 零 CPU 拷贝)       │
  │  → MPP H.264 硬编 (High/CABAC CBR 2000kbps 15fps GOP30)    │
  │  → 自实现 RTSP server (TCP interleaved, 多客户端, 新客自    │
  │    下一 IDR 加入; 8554/combined)                           │
  │  stats UDS: /run/petrel/rtsp.sock; 单源掉→半屏黑+角标降级   │
  └────────────────────────────────────────────────────────────┘
```

**隔离原则（PRD §10）**：每相机 pipe/detector 各一个进程，一路崩溃不影响
另一路；ctrl 崩溃只影响同步与系统告警，不影响采集/检测/录像；ntfy/NAS 故障
只记日志/退避，永不卡主路径（P6 已把 ntfy 改异步，详见 P6_ACCEPTANCE §1）。

| 单元 | 语言 | 源码 | 职责 |
|---|---|---|---|
| petrel-pipe ×2 | C99 | `src/pipe/` | 采集/画框/编码/录像 + UDS 服务端 |
| petrel-detector ×2 | Py3.6 | `src/detector/live.py` | 推理（ONNX CPU 默认 / RKNN NPU 可选）+ 人物事件状态机 + start/stop_rec + 事件 ntfy |
| petrel-ctrl ×1 | Py3.6 | `src/ctrl/main.py` | NAS 同步队列 + 存储监控 + 系统 ntfy |
| petrel-rtsp ×1 | C99 | `src/rtsp/` | 双路 UDS 拉帧 → RGA 拼 640×960 → MPP 硬编 → 自实现 RTSP 推流 + stats UDS |

## 2. 数据通路（每相机）

### 2.1 视频通路（pipe 内，全硬件 E1 零拷贝）

```
V4L2 MJPG 640×480@30 (by-id, AEP=0 每次 open 下发)
  → MPP MJPEG 硬解 (NV16)
  → RGA NV16→NV12 (NV12 = 检测/编码公共平面)
  → RGA 绿框叠加 (box_color_word=0xff2c9615, RGBA→NV12 逐字节直通, 真绿)
  → MPP H.264 硬编 (import RGA DMA fd 零拷贝; High/100/CABAC/trans8x8; ~30fps)
  → recorder: 编码包 -c:v copy 进 frag MP4
      (-movflags frag_keyframe+empty_moov+default_base_moof)
```

背压：hwpipe busy>1 时跳过该帧（V4L2 侧自然丢帧，无无限增长队列）。
**clean 帧**：RGA 转换后的 NV12 同时缓存一帧干净副本供 detector 拉取
（`PRT_REQUEST_FRAME` 返回 460800 B NV12），detector 画框与录像通路互不干扰。

### 2.2 检测通路（detector，2–5 fps 自节流）

```
pipe.request_frame(640×480 NV12)          ← UDS
  → nv12_to_rgb (numpy 向量化, BT.601 limited, **int32**)
  → 推理 (ONNX CPU 默认 ~360ms/帧 → ~2.7fps；RKNN NPU 可选 ~13ms) + decode_yolo (numpy NMS, person=cls0)
  → to_video(640,480,640,480 恒等) + clamp_boxes
      (+ box_filter：zones 排除区 / min_area / min_wh / max_wh, 按相机配置)
  → pipe.set_boxes(boxes, ttl=2000ms)     ← 绿框烧入录像
  → PersonEventState.on_detection(有人?)
      IDLE→RECORDING(start_rec) / RECORDING→WAITING_FOR_CLEAR
      →无人≥no_person_timeout_sec→ stop_rec →IDLE
      (事件 < min_event_sec → too_short, 删文件)
  → ntfy 事件告警 (event_start/event_end, 异步 worker)
```

640×480 视频目标下检测坐标与视频坐标**恒等**（P2 时代 ×1.6 映射已作废）。
NIR 右缘灯/三脚架静态误检用 `box_filter.zones` 空间排除区消除（P5 标定：
area/wh/conf 单特征均无法分离，空间位置才是完美判别，详见 P5_ACCEPTANCE §4）。

## 2.3 RTSP 推流通路（petrel-rtsp，P9.6）

  ```
  pipe-rgb UDS req_frame (640×480 NV12, 15fps) ─┐ 拉取线程
  pipe-nir UDS req_frame (640×480 NV12, 15fps) ─┤  各带 3s 健康窗口
                                                ▼
                              源 DMA 双槽缓存（RGA DMA 池, 避免 per-frame alloc）
                                                ▼
                        RGA 上下垂直拼 640×960 NV12（DMA→DMA 零 CPU 拷贝）
                                                ▼
                        MPP H.264 硬编（High/CABAC, CBR 2000kbps, 15fps, GOP30）
                                                ▼
                        自实现 RTSP server（TCP interleaved, 多客户端,
                        SPS/PPS 前置使新客户端自下一 IDR 起解码）
                                                ▼
                        rtsp://<device>:8554/combined
  ```

  - **只读消费者**：RTSP 进程不参与录像/检测/同步，崩溃或退出只影响推流
    （PRD §10 隔离原则的延伸；A26 验收）。
  - **单源降级**：某路 pipe 帧龄 >`stall_ms`(3s) → 该半屏黑 + `SIGNAL LOST`
    角标，另一路照常，流不中断（A28/A29 验收；边缘触发日志防风暴）。
  - **stats UDS**：`/run/petrel/rtsp.sock`（5B 头 0x05 + JSON：双源 seq/帧龄/
    sync_diff 分布/编码错误/客户端数/RSS；soak 采样器每 10s 采集，A27）。
  - 设计/实测依据见 `docs/RTSP_DESIGN.md` + `docs/RTSP_PROBE_RESULTS.md`；
    验收 A16–A29 见 `TEST_PLAN.md` P9.8 / `TEST_REPORT.md`。

  ### 2.4 UVC 僵尸看门狗（pipe 内，2026-12-28）

  EP17 相机有两类 UVC 故障，软件侧 V4L2 重连（5s 看门狗 → close/reopen）
  对两者都无效，需 USB 层重枚举（`authorized 0→1` / unbind-bind）恢复：

  1. **黑屏停帧**（2026-12-28 RGB 事故）：USB 仍枚举、by-id 节点在，驱动
     不再产帧。
  2. **帧定格**（2026-12-28 NIR 事故）：30fps 帧照出，但内容恒定——驱动
     重发同一帧缓存。危害：检测器背景模型"只吸收非变动像素"，定格帧里
     与背景差 >diff_threshold 的像素永不收敛 → 恒定"检测到运动" → 连续
     2h 录 1.9GB 无内容视频（每 10min max_event 切段）。

  统一判据：距上次**内容不同**的帧 ≥ 阈值。健康相机的 MJPG 帧字节逐帧
  不同（传感器读出噪声 + 熵编码，2026-12-28 设备实证：NIR 615KB 帧
  30/30 differs），驱动定格 = 字节相同，故"相邻帧 MJPG 字节相同"是
  零误报的定格信号；停帧则根本没有新帧。

  ```
  pipe 主循环每轮:
    无"内容不同帧"起点 = t_last_distinct（本段已打开；仅帧内容变化时刷新，
      v4l2_cap_dqbuf 内相邻帧 memcmp）| t_start（从未打开）
    距该起点 ≥ capture.no_frame_reset_sec（默认 600s）
      && 冷却门放行（复位后 300s 内不再触发）
      → v4l2_cap_close（释放 fd + mmap，防 unbind 后 use-after-free SEGV）
      → fork+exec: sudo -n /opt/petrel/bin/petrel-cam-usb-reset <usb_sysdir>
        （sysdir 每次触发实时重解析；helper 只碰本相机端口的
         unbind/bind/authorized）
      → 继续原重连循环（不重启进程、不动其他路）
  ```

  - **每路独立**：rgb/nir 是两个 pipe 进程，各盯自己的 by-id 路径，互不影响。
  - **降级**：helper 缺失（部署未装）或 sysdir 解析不出（节点消失）→ 日志
    显形，只走重连循环；sudo 不可用时 helper 退出码非 0，同样不阻断。
  - **可观测**：`stats` UDS 增 `usb_resets` 计数 + `still_sec`（距上次内容
    不同帧的秒数，健康 ≈0、定格时增长）；journal 关键字 `USB-WD:`。
  - 配置：`capture.no_frame_reset_sec`（≤0 禁用升级）/
    `capture.usb_reset_enabled`（总开关），见 CONFIGURATION.md。

  ## 3. UDS 协议（`common/proto.{h,py}`，pipe/detector 共享）

- socket：`/run/petrel/pipe-<cam>.sock`（`/run` tmpfs，重启清空）
- 帧：`[1B type][4B big-endian length][payload]`，payload 为 UTF-8 JSON
- 类型：`SET_BOXES=1`（boxes+ttl_ms）/ `REQUEST_FRAME=2`（回 raw NV12）/
  `START_REC=3`（{event}）/ `STOP_REC=4`（回 file/bytes/duration_ms）/
  `STATS=5` / `PING=6`

## 4. NAS 同步事务（ctrl，PRD §6.3/§6.4）

SQLite 队列（`PENDING/UPLOADING/VERIFYING/SYNCED/RETRY`，每状态变更即
commit，重启不丢）。单任务流水线（铁律：**远端正式文件验证通过前绝不删
本地**）：

```
扫描 recs/<cam>/<date>/*.mp4（跳过 .incomplete/.pid/0B/age<10s）
  → 本地 size + SHA-256
  → smbclient put .part（逐级 mkdir，认证经 -A 600 文件，密码不进命令行）
  → ls 验远端 size
  → get 回读 .part 验 SHA-256
  → rename .part → 正式名（同目录原子）
  → ls 确认正式文件
  → 记 SYNCED → 删本地（delete 模式）
失败 → RETRY 指数退避（10s×2^n ≤300s）+ 连续失败 ntfy；
NAS 恢复自动续传；.part 重传幂等覆盖（不重复上传）。
崩溃恢复：启动对账 UPLOADING/VERIFYING 悬挂任务（远端正式 OK→补 SYNCED
删本地；仅 .part→删 .part 重传；NAS 不可达→不动本地只退避）。
```

smbclient 封装见 `src/ctrl/smb_sync.py`（每次操作独立子进程，会话/超时不
跨调用残留；设备 smbclient 4.7.6 不支持 `mkdir -p` 多级，已踩坑改逐级）。

## 5. ntfy（`src/common/ntfy_client.py`）

- 纯标准库 urllib（设备无 requests），**异步**：send() 只做 dedup/限频预检
  + 入队即返回，HTTP+有限重试在守护 worker 线程；队列有界(32)满则丢弃。
- 告警类型：`event_start`/`event_end`（detector 发）+ `nas_offline`/
  `nas_recovered`/`low_storage`/`sync_backlog`（ctrl 发）。
- 指向设备自建 ntfy（`petrel-ntfy.service`，无认证）；ntfy 宕机只记日志
  （P6 修复：同步版会阻塞检测主循环 10–27s）。
- **头/体编码契约**（2026-12-12 修复：NPU 挂死时 AUTO REBOOT 告警静默丢失）：
  Title/Priority/Tags 是 HTTP 头，一律过 `_hdr()` 收敛为 latin-1 安全
  （非 latin-1 字符降级 `?`；中文标题历史触发 `UnicodeEncodeError`
  杀死 worker 线程、告警丢失）；正文 body 保持 UTF-8。worker 循环与
  `_do_post` 均有兜底 except（单条失败只计数，线程不死）；`flush()` 等
  in-flight 归零（不只查队列空），AUTO REBOOT 路径在 `sudo reboot` 前
  flush，确保关机告警真正送达。回归：`tests/test_ntfy_nonascii.py`。

## 6. 配置与凭据分层（PRD §14.13）

| 文件 | 内容 | 入库 |
|---|---|---|
| `config/config.example.yaml` → 部署为 `config.local.yaml` | 运行参数（采集/检测/事件/录像/NAS 运行/ctrl/ntfy 运行） | ✅ |
| `credentials.local.yaml`（chmod 600） | `nas.smb_username/password` | ❌（.gitignore） |

ctrl 启动时合并：凭据**只填充** config 缺省字段，config 显式值优先
（部署可覆盖/测试可指向别处）。

## 7. 目录约定（部署态 /opt/petrel）

```
/opt/petrel/
  bin/petrel-pipe                 # C 构建产物（cmake）
  src/{detector,ctrl,pipe}/       # Python 源码（C 源码留仓库）
  common/{proto.py,cred.py,ntfy_client.py,pipe_client.py}
  models/yolov5n_640x480_sim.onnx # 默认 ONNX CPU 后端（SHA256 见 docs/MODEL_PROVENANCE.md）
  models/yolov5n_640x480.rknn     # 可选 RKNN NPU 后端（backend: rknn 时用）
  config/config.local.yaml
  credentials.local.yaml          # 600
  data/{recordings,state,logs}
  state/sync_queue.db             # SQLite 同步队列（.lock 单实例锁）
```

运行期：`/run/petrel/pipe-<cam>.sock`（UDS）+ `/run/petrel/nas_auth`
（SMB 认证 600，重启清空=凭据不落地持久）。录像
`data/recordings/<cam>/<YYYY-MM-DD>/<cam>_<event>_<startUTC>.mp4`。

## 8. 生命周期与 systemd

`deploy/systemd/`：`petrel-pipe-{rgb,nir}` → `petrel-detector-{rgb,nir}`
（Wants/After 对应 pipe）+ `petrel-rtsp`（After 两路 pipe；启动前
`ExecStartPre` 建 `/run/petrel`）+ `petrel-ctrl`（Wants network-online）。
全部 `Restart=always`。pipe SIGTERM 收尾 = 停录像（ffmpeg 正常落 moof）后
`_exit(0)`（MPP 1.4.0 静态析构会 abort，长驻期不 create/destroy MPP）；
detector SIGTERM = 停进行中录像 + flush ntfy 后退出，重启状态机从 IDLE
重建；pipe 启动清理 stale `.incomplete`/`.pid`；ctrl 启动 flock 单实例 +
队列对账。

## 9. 设计决策索引（详见各 P* 文档）

- 640×480 目标 + AEP 自动下发、USB 链路误判更正 → `docs/P3_ACCEPTANCE.md`
- 全硬件管线（MPP/RGA/零拷贝）/frag MP4 可恢复 → P3 + `HARDWARE_COMPATIBILITY.md`
- 每相机自治进程 / 状态机 4 态 / int32 颜色转换坑 → `docs/P4_ACCEPTANCE.md`
- 几何 vs 空间排除区（NIR 误检标定证伪过程）→ `docs/P5_ACCEPTANCE.md`
- ntfy 异步化 / finalize 竞态年龄保护 → `docs/P6_ACCEPTANCE.md`
- NPU 驱动装机/故障恢复 → `docs/NPU_RECOVERY.md`
- 模型来源与 SHA256 → `docs/MODEL_PROVENANCE.md`
