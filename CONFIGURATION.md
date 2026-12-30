# CONFIGURATION — Petrel NVR V1 配置说明

**两个文件，职责分离（PRD §14.13 秘密不入 git）：**

- `config/config.local.yaml`（部署自 `config/config.example.yaml`）——**运行参数**，可入库。
- `credentials.local.yaml`（`chmod 600`，不入库）——**秘密**：NAS 用户名/密码。

petrel-ctrl 启动时自动合并：凭据**只填充** config 缺省的 NAS 连接字段，config
里显式写的值优先（便于测试指向别处/部署覆盖）。detector 读 ntfy 段（指向设备
自建 ntfy，无认证）。两层 YAML 子集解析（无 PyYAML 依赖路径：`cred.py`；
detector/ctrl 亦可用系统 PyYAML），坏格式/缺文件返回 `{}` 不抛异常。

---

## 1. config.local.yaml 全字段

### system / cameras / capture（petrel-pipe 读）

```yaml
system:
  data_dir: /opt/petrel/data        # 根数据目录
  log_dir: /opt/petrel/data/logs    # 各单元日志
  state_dir: /opt/petrel/data/state # SQLite 等持久状态
  log_level: info                   # debug|info|warn|error
  pid_dir: /run/petrel              # UDS socket + SMB 认证文件目录（tmpfs）

cameras:
  rgb:
    v4l2_by_id: /dev/v4l/by-id/usb-C-ASPIRE_EP17WD_RGB_ASPIRE2105280141-video-index0
    # 稳定 by-id 路径，禁止 /dev/videoN（编号会漂移）
    controls:
      0x009a0903: 0                 # AEP 曝光自动优先级=0。每次 open（含重连/重枚举）
                                    # 自动 VIDIOC_S_CTRL 下发——V4L2 控制不持久，重启回
                                    # 芯片默认 AEP=1 会损失约 2fps（P3 实测）。4.4 内核
                                    # 按名查 bool 类控制不可靠，故用控制 ID。
  nir:
    v4l2_by_id: /dev/v4l/by-id/usb-C-ASPIRE_EP17LM_NIR_ASPIREIR2105280141-video-index0
    controls:
      0x009a0903: 0                 # NIR 芯片默认已 0，下发为防御性
```

```yaml
capture:
  width: 640                        # 640×480 目标（P3 修订，与检测/录像分辨率对齐）
  height: 480
  fps: 30
  fourcc: MJPG
  reconnect_interval_sec: 2         # 断连重连间隔（摄像头拔插自动恢复）
  watchdog_sec: 5                   # 无帧看门狗：超时无帧判定断连 → 重连
  no_frame_reset_sec: 600           # UVC 故障升级阈值：持续 ≥ 该秒数没有"内容不同的帧"
                                    # （CLOCK_MONOTONIC；相邻帧 MJPG 字节相同=定格也不刷新
                                    # 计时，2026-12-28 实证健康相机的 MJPG 帧字节逐帧
                                    # 不同）。覆盖两类 EP17 UVC 故障：节点在但停帧（黑屏，
                                    # 2026-12-28 RGB 事故）与定格重发同一帧（2026-12-28
                                    # NIR 录 2h 垃圾视频事故）——两者仅重连不可恢复，需
                                    # USB 重枚举。≤0 = 禁用升级，只走重连循环。
                                    # 可观测：stats UDS 的 still_sec（距上次内容不同帧
                                    # 的秒数，健康 ≈0）。
  usb_reset_enabled: 1              # USB 复位总开关（0 = 强制禁用，即使上一项 >0）
  frame_queue: 8                    # DMA 缓冲队列深度
```

```yaml
pipeline:
  box_color_word: 0xff2c9615        # RGA 2-port RGBA→NV12 逐字节直通公式的真绿色
                                    # (Y=150,U=44,V=21)。十六进制须带 0x 前缀。
  box_ttl_ms: 1000                  # set_boxes 未带 ttl 时的默认框保持时长
  color_selfcheck: true             # 启动 RGA 绿色自检（画绿条读回断言；MISMATCH 告警）
  encode:
    codec: h264
    bitrate_kbps: 2000              # CBR 目标码率
    fps: 30                         # 时间戳基准（录像 -framerate）
    profile: high                   # High 100 + CABAC + trans8x8（MPP 1.4.0 实测）
```

### detector / event（petrel-detector 读）

```yaml
detector:
  # 后端标记（见 main.resolve_model）：backend: onnx -> CPU（.onnx，**默认**）；
  # backend: rknn -> NPU（.rknn，可选）。模型优先取 models.<backend>，
  # 无 models 段回退 model 键（扩展名须与 backend 一致，否则 FATAL）。
  # 切后端 = 改 backend 一行 + 重启 detector。
  backend: onnx
  models:
    onnx: /opt/petrel/models/yolov5n_640x480_sim.onnx
    rknn: /opt/petrel/models/yolov5n_640x480.rknn
  # 单键模型（backend=auto 或无 models 段时生效）
  model: /opt/petrel/models/yolov5n_640x480_sim.onnx
  input_width: 640
  input_height: 480                 # 检测帧 = pipe 缓存的 clean NV12，与视频同分辨率
                                    # → 坐标恒等映射（无 letterbox/缩放）
  target_classes: [person]          # V1 仅 person
  conf_threshold: 0.5               # RGB person 置信度阈值
  conf_threshold_nir: 0.45          # NIR 单独阈值。P5 标定结论：误检框 conf 与真人
                                    # 重叠，阈值无法分离——维持 0.45 保召回，误检由
                                    # box_filter 消除（见下；勿再试图用阈值治 FP）
  box_filter:
    # 误检过滤。zones=排除区 [[x1,y1,x2,y2]]（视频分辨率坐标）：框**中心**落入
    # 任一区即丢弃。NIR 右缘灯/三脚架静态误检的标定排除区见 nir.zones
    # （P5：FP 中心 55/55 落入 [590,360,640,480]，37 真人框 0/37）。
    zones: []                       # 全相机默认无排除区（RGB 无此 FP）
    min_area: 0                     # 可选次级：最小框面积（0=关）
    min_wh: 0                       # 可选：最小 w/h 宽高比（0=关）
    max_wh: 0                       # 可选：最大 w/h 宽高比（0=关）
    nir:
      zones:
        - [590, 360, 640, 480]      # NIR 标定排除区（右下角）。换安装位置需重新标定
  poll_interval_ms: 250             # 检测拉帧间隔（2–5 fps 自节流）。onnx(CPU)：
                                    # ~360ms/帧 -> ~2.7fps；rknn(NPU)：~13ms，瓶颈在
                                    # py3.6/numpy1.13 CPU 后处理 ~250ms 端到端
  # NPU hang 自动重启（P8.8，仅 rknn/NPU 路径生效）：窗口内累计 >= 此值的 NPU hang
  # （init/infer 看门狗，两相机共享）-> sudo reboot。onnx(CPU) 后端不记 NPU hang
  # （live.py is_npu 门控），默认 999 兜底关闭；切回 backend: rknn 时改回 3。
  npu_reboot_threshold: 999
  npu_reboot_window_sec: 300
  npu:
    transfer_proxy_socket: /dev/socket/ntb
    rpath: /usr/lib
```

```yaml
# 录像触发 = 像素变动检测（与 YOLO 解耦；Y 平面灰度域）。
# 注：示例值与 config.example.yaml 一致；设备生产值以
# /opt/petrel/config/config.local.yaml 为准（现场标定，可能更严）。
motion:
  trigger_ratio: 0.13               # 变动像素 >= 13% 整幅画面 -> 启动录像
  end_ratio: 0.12                   # 降到 < 12% 才开始计 no_motion_timeout
                                    # （须 < trigger；中间区只暂停收尾计时）
  diff_threshold: 48                # 单像素 |Y-背景| >= 48 才算"变动像素"
                                    # （滤弱光/IR 补光噪声；调高更抗噪但小动作漏检）
  bg_alpha: 0.05                    # 背景 EMA 系数（只吸收"未变动"像素）
  downsample: 1                     # 灰度下采样倍数（1=640x480 原分辨率）
  confirm_frames: 2                 # IDLE 下连续 N 帧 >= trigger 才起录（防抖）
  bg_stability_sec: 15              # 背景锁死自愈（2026-12-30）："变动"像素内容
                                    # 连续静止（帧间差 <= bg_noise_thresh）满此秒数
                                    # -> 判为静止场景而非运动，恢复 EMA 吸收，背景
                                    # 收敛、ratio 回落。治"场景大变化后恒定 ratio
                                    # 持续误录"（NIR 实证 45 分钟垃圾录像）。
                                    # 代价：人站立超此窗口并入背景（一动立刻重新
                                    # 触发；YOLO 人员告警不受影响）。0 = 关闭。
  bg_noise_thresh: 8                # 内容静止的帧间差上限（0-255）；<=8 视为
                                    # 传感器噪声（EP17 实测噪声 <8）
```

```yaml
event:
  no_person_timeout_sec: 15         # 最后一次检出后持续无人的收尾超时
                                    # （RECORDING→WAITING_FOR_CLEAR→超时无人→stop_rec）
  jitter_tolerance_sec: 1.5         # 短抖动容忍（由 last_seen 重置机制天然吸收）
  min_event_sec: 3                  # 最短事件时长；< 此值的录像判 too_short 删除
```

### nas / ctrl（petrel-ctrl 读）

```yaml
nas:
  enabled: true
  target_dir: petrel                # 远端基目录(=credentials.nas.smb_path)下的录像子目录
  # ip / smb_share / smb_path / smb_username / smb_password 在 credentials.local.yaml
  # 的 nas 段（不入库）；config 显式写的优先。

ctrl:
  db: /opt/petrel/data/state/sync_queue.db  # SQLite 同步队列（重启恢复依据；.lock 单实例锁）
  poll_sec: 5                           # 扫描/调度周期
  retry_base_sec: 10                    # 指数退避基数（10s×2^n）
  retry_max_sec: 300                    # 退避上限
  backlog_alert: 5                      # 待同步积压 ≥ 此数发 sync_backlog 告警（P8.7: 3→5，大文件传输期间瞬时排队不再误报）
  storage_warn_gb: 1.0                  # 录像盘剩余低于此值告警
  storage_used_pct: 90                  # 或使用率高于此值告警（满足其一即告警）
  verify_readback: true                 # SHA-256 远端回读校验（铁律：通过前不删本地）
  local_retention: delete               # delete=SYNCED 后删本地 | keep=保留
  file_age_guard_sec: 10                # 只同步 mtime 超过此秒数的文件（避开 pipe 收尾
                                        # 竞态；P6 加。正常文件多等 1-2 个 poll 周期）
```

### rtsp（petrel-rtsp 读，P9.6）

```yaml
rtsp:
  enabled: true            # 预留（当前由 systemd petrel-rtsp.service 管理启停）
  port: 8554               # RTSP 监听端口
  path: /combined          # 流路径（rtsp://<设备IP>:8554/combined）
  fps: 15                  # 推流帧率（拉帧/合成/编码同节拍）
  out_width: 640           # 合成输出宽（须偶数 >=16；V1.1 定案 640）
  out_height: 960          # 合成输出高（=2*src_h，1:1 原生拼接，无缩放）
  bitrate_kbps: 2000       # H.264 CBR（High/100 4.0，CABAC+trans8x8）
  gop: 1                   # IDR 间隔。**生产必须 1**（A27 事故）：VPU 并发
                           # 竞争下 gop>1 的 type-5 IDR 被饿死，客户端 join
                           # 不进去；gop=1 每帧 I-slice，客户端等关键帧
                           # ≤66ms 起播。详见 P9.8 §VPU 根因分析
  max_sync_diff_ms: 100    # 两路帧最大配对差（监控 sync_diff 统计阈值）
  stall_ms: 3000           # 单路 stale 判定 → 半屏黑 + SIGNAL LOST 叠加
  max_clients: 4           # 并发客户端上限（tinyCam 可能开 2 连接）
  log_interval_sec: 60     # cycle60s 周期日志（含 sync_diff 分布/blit 均值）
  mem_limit_mb: 300        # RSS 上限，超过自杀由 systemd 重启
  compositor: rga          # rga=硬件合成（生产）| cpu=A19 验收对照（禁用，~50x 慢）
```

**行为说明**：
- 源分辨率跟随 `capture:` 段（当前 640×480），`out_h/2 != src_h` 时 WARN
  （RGA 缩放，非 1:1）。
- 帧龄目标 **frame-age P99 < 100ms**（非 RTT）；拉帧每路 ~15fps，
  CPU 开销预算 ≤10%/路（Probe-3 实测 3-5%）。
- 单路 pipe 丢失/重启 → 该半屏降级（黑 + SIGNAL LOST 文字），流不断；
  双路丢失 → 全黑 + 双标记。日志边沿触发（LOST/RECOVERED 各一条）。
- 编码停摆 30s（曾出包）→ 进程 exit(1) → systemd 重启（自愈）。
- 统计 UDS：`/run/petrel/rtsp.sock`（`PRT_STATS` 协议，sampler 可采样
  fps_actual / blit / sync_diff / RSS）。

### ntfy（detector + ctrl 读）

```yaml
ntfy:
  enabled: true
  url: http://127.0.0.1:8080       # 设备自建 ntfy（petrel-ntfy.service）
  topic: petrel
  dedup_window_sec: 60              # （文档字段；实际窗口在 ntfy_client 各便捷方法内固定）
  min_interval_sec: 30              # 同 topic 最短告警间隔（限频）
  max_retries: 3                    # 单次发送有限重试（0.5s/1.0s 退避，worker 线程内）
```

**发送为异步**：`send()` 只做 dedup/限频预检 + 入队即返回（微秒级），HTTP+重试
在守护 worker 线程；队列有界 32，满则丢弃（告警可丢，主路径不可卡）。ntfy 宕机
只记日志，绝不影响采集/检测/录像（P6 验证）。

告警类型与去重窗口（`ntfy_client.py` 内固定）：

| 类型 | 发送者 | 触发 | 去重窗口 | priority |
|---|---|---|---|---|
| `event_start` | detector | 进入 RECORDING | 300s/cam | high |
| `event_end` | detector | stop_rec 完成 | 60s/cam | default |
| `nas_offline` / `nas_recovered` | ctrl | NAS 断/恢复 | 600s | 4 / 3 |
| `low_storage` | ctrl | 低空间 | 600s | 4 |
| `sync_backlog` | ctrl | 积压≥阈值 / 连续失败(3,10,30) | 600s | 4 |

---

## 2. credentials.local.yaml（600，不入库）

```yaml
nas:
  ip: 192.168.0.110
  smb_share: sata11-135xxxx2321
  smb_path: /camera                 # 共享内基目录（远端录像落 <smb_path>/<target_dir>/<cam>/<date>/）
  target_dir: petrel                # 可选覆盖 config 的 nas.target_dir
  smb_username: <user>
  smb_password: <secret>
```

ctrl 启动时写 `/run/petrel/nas_auth`（`username=/password=`，chmod 600）供
`smbclient -A`。**密码绝不进命令行**（ps 可见）或日志；`/run` 重启清空。

---

## 3. 调参指引（常见场景）

| 场景 | 调整 |
|---|---|
| 漏检（人没检出） | 降 `conf_threshold(_nir)`（注意别跌破 FP 带，优先靠 box_filter 防 FP）；确认 `box_filter` 排除区没误框住真人 |
| 某固定位置持续误检 | **加 `box_filter.<cam>.zones` 排除区**（本场景正解，P5 标定法：低阈值 sweep 收集 FP 框中心聚类，取其包围盒 + 安全边距）；勿用 conf/面积一刀切 |
| 事件太碎/太短 | 调 `event.no_person_timeout_sec`（收尾快慢）与 `event.min_event_sec`（过短事件删除阈值） |
| 录像码率/清晰度 | `pipeline.encode.bitrate_kbps`（640×480 默认 2000kbps 足够） |
| NAS 频繁重试 | 查网络；`ctrl.retry_base_sec/max_sec` 控制退避节奏（不要关 `verify_readback`） |
| 不想删本地 | `ctrl.local_retention: keep`（仍会校验，只是保留本地副本） |
| 检测太频繁占 CPU | 增大 `detector.poll_interval_ms`（250ms→500ms，事件语义仍足够） |
| ntfy 刷屏 | 调低各便捷方法去重窗口 / 增大 `min_interval_sec` |

**铁律（不可关）**：`verify_readback=true`（删本地前必须远端 SHA 校验通过）、
`local_retention` 仅可改保留策略、`file_age_guard_sec` ≥ 0（>0 时避开收尾竞态）。
