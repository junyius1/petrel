# SHINOBI_ANALYSIS.md — Shinobi 源码分析报告（第一阶段交付物）

> 项目：Petrel NVR V1
> 阶段：第一阶段（研究 → 分析），不含任何业务实现代码
> 分析日期：2026-07
> 依据：`Petrel NVR V1 项目需求书（PRD）.md` 第 3 节（第一阶段：Shinobi 源码分析）

**分析原则**：每条结论均引用真实源码文件路径 + 行号 + 函数名；无法从源码确认的，明确标注
**【尚未确认】**；不根据 README/文档推测源码行为。

---

## 0. 核心结论速览（TL;DR）

1. **Shinobi 的录像文件不包含检测矩形框。** 服务端没有任何绘图代码（全仓库无 `canvas`/`jimp`/
   `fillRect`），检测框是**纯浏览器 DOM 叠加**（绝对定位 div，800ms 自动消失）。
   录像文件要么是独立编码的原始流（segment 录像），要么是 HLS 缓冲的 **`-c:v copy` 纯 remux**
   （事件录像）。**Petrel 的 A08 验收项（框写入录像）在 Shinobi 中不存在对应实现，必须自建。**
2. **Shinobi 事件录像的精髓**：常驻 ffmpeg 额外输出一路**滚动 HLS 缓冲**（最近 N 秒切片，
   `+delete_segments`），事件触发时另起一个 ffmpeg 进程从 `.m3u8` 以 `-c:v copy` remux 成 MP4，
   文件名时间戳**回拨** `seconds_before+1` 秒以覆盖事件前几秒。这是"事件前预缓冲"的成熟实现。
3. **检测框与帧无显式时间戳同步**。插件收到 JPEG 帧后异步推理，结果以"事件"形式在处理完成时刻
   发出；事件时间 = `new Date()`（墙钟），不携带帧 PTS。前端回放叠加是按"播放时间 ↔ 事件时间"
   匹配的，不是逐帧 PTS 对齐。
4. **Shinobi 许可证是私有 EULA（非 OSI 开源许可证）**，商业用途（含"用于买卖商品/服务的场所"、
   ≥25 路摄像头等情形）需付费订阅；代码修改版权归 Shinobi Systems。直接复制代码进 Petrel 有合规
   风险，**建议只参考设计与接口约定，代码重写**（见第 6 节）。
5. **上传/同步子系统不可直接复用**：Shinobi 的所有 uploader 均无应用层完整性校验（无 checksum）、
   无重试、无"校验后删本地"逻辑；本地删除与云端上传完全解耦。Petrel 的"事务式 NAS 同步"必须
   全新实现（可参考其 orphan 扫描与保留策略的**设计**）。
6. **Shinobi 对本地 UVC 摄像头的支持是"直通 ffmpeg V4L2 输入"**（`type: local` → `-i <path>`），
   无 by-id 设备发现、无 USB 拓扑管理、无 MJPG 参数协商、无双路带宽检查。Petrel 的 P1 采集层
   只能参考其"ffmpeg 子进程 + 管道"模式，设备管理必须自建。

---

## 1. 仓库状态（固定参考版本）

| 项目 | 值 |
|---|---|
| 本地路径 | `/mnt/D/repositories/tools/Shinobi` |
| 远端 | `origin git@gitlab.com:Shinobi-Systems/Shinobi.git` |
| 当前分支 | `master` |
| 当前 commit | `f1fd80714fa529301a2ac5d1e87352db593e7b7e`（`f1fd8071`，"Phoenix : Critical Extinguisher"，2026-08-20 +0600） |
| 工作区 | 干净（`git status --porcelain` 无输出） |
| 许可证 | `LICENSE.md` / `COPYING.md`：SHINOBI OPEN SOURCE SOFTWARE LICENSE AGREEMENT v1 (2018-06-04)，**私有 EULA，非 OSI 许可证** |
| 版本号 | `package.json` version `2.0.0`，`main: camera.js`，Node 22（`pkg targets: node22`） |

**后续所有对 Shinobi 的引用均以 commit `f1fd8071` 为准。**

### 1.1 关键目录结构

```
Shinobi/
├── camera.js                     # 进程入口（114 行）
├── conf.sample.json              # 服务器级配置样例（81 行）
├── libs/
│   ├── ffmpeg.js                 # s.ffmpeg()：拼命令 + spawn singleCamera.js（164 行）
│   ├── ffmpeg/
│   │   ├── builders.js           # ★ 全部 ffmpeg 输出构建（903 行）
│   │   ├── utils.js              # splitForFFMPEG / 版本检查
│   │   └── subStream.js
│   ├── cameraThread/
│   │   ├── singleCamera.js       # ★ 每 monitor 的"相机线程"子进程（254 行）
│   │   ├── detector.js           # 内置 PAM 动检附着（65 行）
│   │   ├── snapshot.js
│   │   └── libs/detectorUtils.js # pam-diff 流水线
│   ├── events/
│   │   ├── utils.js              # ★★ triggerEvent / createEventBasedRecording（1171 行）
│   │   ├── tracking.js           # moving-things 目标跟踪
│   │   ├── onvif.js              # ONVIF PullPoint 事件
│   │   ├── noEventsDetector.js   # "长时间无事件"告警
│   │   └── lineCrossCounter.js   # 越线计数
│   ├── monitor/utils.js          # ★ monitor 状态机 + ffmpeg 装配 + 看门狗（~2000 行）
│   ├── plugins.js                # ★ 插件连接/分发（socket.io）
│   ├── plugins/superUser.js      # 插件管理器（worker_threads 加载本地插件）
│   ├── plugins/docker.js         # Docker 插件部署
│   ├── dataPort.js               # camera 线程 ↔ 主进程 的 websocket 通道
│   ├── videos.js                 # ★ Videos 表 + insertCompletedVideo
│   ├── video/utils.js            # 后处理/孤儿扫描/时间轴工具
│   ├── uploaders/                # 云上传器（s3/b2/gdrive/mount/sftp/webdav）
│   ├── notifications/            # 通知（webhook/email/discord/telegram/mqtt/pushover/fcm）
│   ├── dropInEvents.js           # FTP/SMTP/MQTT 文件投放触发
│   ├── cron.js + cron/worker.js  # 清理 worker（worker_threads）
│   ├── config.js                 # conf.json 加载（仅默认值填充，无 schema 校验）
│   ├── database/                 # knex 封装 + 迁移
│   ├── folders.js                # 目录结构（videosDir / streams / fileBin）
│   ├── webServerPaths.js         # ~2327 行 REST API（~39 个路由）
│   └── socketio.js               # s.tx 房间广播 + 直播流
├── plugins/
│   ├── pluginBase.js             # ★ 独立进程插件基座（412 行，socket.io 双模式）
│   ├── pluginWorkerBase.js       # 旧式 worker_threads 插件基座（318 行）
│   └── pluginCheck.js            # 插件崩溃循环熔断器（24 行，供仓库外插件模板用）
├── definitions/                  # 前端字段定义（monitorSettings.js 4210 行 = 配置项全集）
├── sql/postgresql/framework.sql  # 表结构
├── web/                          # 前端（检测框 DOM 叠加在这里）
├── test/                         # 少量脚本（无 CI 测试框架）
└── tools/                        # 运维/批处理脚本
```

### 1.2 主要运行时依赖（`package.json` dependencies）

- 核心：`express`、`socket.io`、`knex`、`mysql`/`mysql2`、`fs-extra`、`moment`、`tree-kill`
- 检测/媒体：`pam-diff`、`pipe2pam`、`pixel-change`、`shinobi-mp4frag`（直播 MP4 分片）、
  `shinobi-sound-detection`、`shinobi-node-moving-things-tracker`（目标跟踪）
- 云上传：`@aws-sdk/client-s3`、`shinobi-backblaze-b2`、`googleapis`
- 接入协议：`onvif`、`shinobi-onvif`、`mqtt`、`node-ssh`、`node-fstab`（挂载盘）、`digest-fetch`
- 通知：`discord.js`、`node-telegram-bot-api`、`pushover-notifications`、`nodemailer`、`smtp-server`、`fcm`(googleapis)
- 认证：`ldapts`、`sat`(LDAP 绑定)、`pam-diff`/`pipe2pam`(PAM 认证)

> 依赖面非常宽（云盘、LDAP、Z-Wave、RTMP、ONVIF……）。Petrel 若整体复用将引入大量 RK3399Pro
> 上不需要的组件与攻击面。**不整体复用。**

---

## 2. Shinobi 实际架构

### 2.1 进程模型（三层）

```
┌─────────────────────────────────────────────────────────────────┐
│ 主进程 (node camera.js)                                          │
│  express REST + socket.io + knex(MySQL/PG) + cron worker         │
│  每 monitor：activeMonitor 对象（独立状态/定时器/进程句柄）       │
│                                                                 │
│   s.ffmpeg(e) ──spawn──▶ 子进程 singleCamera.js（每 monitor 一个）│
│                              │ spawn(detached)                   │
│                              ▼                                   │
│                           ffmpeg 子进程（每 monitor 一个）        │
│   管道：pipe:1 预览流  pipe:3 PAM灰度(动检)  pipe:4 检测帧MJPG     │
│         pipe:5 progress  pipe:7 timelapse  pipe:8 segment_list   │
│   输出：录像文件(segment) + 滚动HLS(directorStream.m3u8)          │
│                                                                 │
│ 插件：独立 OS 进程（npm/Docker）或主进程内 worker_threads         │
│  通过 socket.io(websocket) 与主进程双向通信                       │
└─────────────────────────────────────────────────────────────────┘
```

- 入口装配：`camera.js` → `libs/startup.js`（建库、加载 monitors）→ `libs/monitor.js`
  （`s.camera()` 分派 `start/stop/restart/idle/record`，`libs/monitor.js:770-813`）。
- **每个 monitor 完全隔离**：独立 `activeMonitor`（`libs/monitor.js:41-75` `initiateMonitorObject`）、
  独立 ffmpeg 进程、独立看门狗定时器、独立 dataPort token。一个 monitor 崩溃只走自己的
  `fatalError`（`libs/monitor/utils.js:1928-1960`）重试，不波及他人。
- 启动限流：`config.monitorStartQueueSize/Delay`（`libs/monitor/utils.js:1735-1749`）；
  支持 master/child 节点把 monitor 绑到远端子节点执行（`libs/monitor/utils.js:1905-1922`）。

### 2.2 一条流的多路复用（关键设计）

**每 monitor 只有一个 ffmpeg 拉流进程**，通过多个输出参数同时产出多路：
`libs/ffmpeg.js:27-86`（`s.ffmpeg`）把以下 builder 的 flags 拼进同一条命令：

| builder | 函数 | 位置 | 产出 |
|---|---|---|---|
| 输入 | `buildMainInput` | `libs/ffmpeg/builders.js:150+`（输入 flags 由 `buildConnectionFlagsFromConfiguration` `:44-71` 决定） | `-i <source>` |
| 预览流 | `buildMainStream` | `builders.js:477-503` | pipe:1（hls/mp4/flv/mjpeg） |
| JPEG API | `buildJpegApiOutput` | `builders.js` | pipe:2 快照 |
| 持续录像 | `buildMainRecording` | `builders.js:547-636` | 文件：`-f segment -segment_atclocktime 1 -reset_timestamps 1 -strftime 1 -segment_list pipe:8 -segment_time <cutoff>`，文件名 `%Y-%m-%dT%H-%M-%S.mp4` |
| 音频检测 | `buildAudioDetector` | `builders.js:~640` | pipe:6 PCM |
| 检测帧 | `buildMainDetector` | `builders.js:653-725` | pipe:3 PAM 灰度（内建动检）；pipe:4 MJPG（对象检测帧，默认 1280×720@2fps） |
| 事件预缓冲 | `buildEventRecordingOutput` | `builders.js:726-801` | **滚动 HLS**：`-f hls -live_start_index -3 -hls_time 2 -hls_list_size (secondsBefore/2+3) -start_number 0 -hls_flags +delete_segments+omit_endlist+discont_start <sdir>detectorStream.m3u8` |
| 延时摄影 | `buildTimelapseOutput` | `builders.js:803-824` | pipe:7 MJPG |

> 注：`singleCamera.js`（`libs/cameraThread/singleCamera.js:121`）才是真正 spawn ffmpeg 的地方
> （`detached: true`），主进程经 `stdioPipes` 继承管道直接读各输出。`singleCamera.js` 本身没有
> JS 帧循环，它只是"ffmpeg 看门人" + jpeg 类型 monitor 的抓帧器 + PAM 检测管道附着点。

### 2.3 输入源类型（与 Petrel UVC 相关）

`definitions/monitorSettings.js:171-223` 定义输入类型：`jpeg / mjpeg / h264(RTSP等) / hls / mp4 /
socket / dashcam / local / rtmp / mxpeg`。

**本地摄像头 = `type: 'local'`**，处理在 `libs/ffmpeg/builders.js:67-69`：

```js
case'local':
    return `-i "${monitor.path}"`
```

即**把用户填的路径（如 `/dev/video0`）原样交给 ffmpeg 的 V4L2 demuxer**，没有任何
`/dev/v4l/by-id` 解析、`-input_format mjpeg`、分辨率/像素格式协商、USB 总线检查、双设备带宽
管理。断线重连依赖 ffmpeg `-reconnect`（仅 mjpeg/mxpeg 类型，`builders.js:33-38`）或 monitor 级
看门狗整体重启。**对 Petrel：只能借"ffmpeg 子进程 + 管道"的进程模式，设备发现/协商/带宽检查
全部自建。**

### 2.4 数据库与状态

- 引擎：knex，默认 MySQL（`libs/config.js:45`），支持 PG/sqlite 等（`INSTALL.md:50`）。
- 关键表（`sql/postgresql/framework.sql`）：`Monitors`(48-65)、`Videos`(90-102)、`Events`(30-35)、
  `Cloud Videos`(17-26)、`Files`(fileBin)、`Logs`、`Users`。
- `Videos.status`：`0`=schema 默认（未完成），`1`=完成未读（插入时即 1，`libs/videos.js:83`），
  `2`=已读。**"文件 done" 没有标记文件/标志位，语义 = "该行已插入"。**
- 监控运行态状态码：`definitions/monitorStatusCodes.js:2-13`
  （0 Disabled / 1 Starting / 2 Watching / 3 Recording / 4 Restarting / 5 Stopped / 6 Idle /
  7 Died / 8 Stopping / 9 Started），由 `s.sendMonitorStatus`（`libs/monitor.js:76-88`）写入
  `activeMonitor` 并广播。

---

## 3. 十二项重点研究（逐条）

### 3.1 摄像头接入机制

见 2.3。补充：

- monitor URL 构造：`libs/cameraThread/singleCamera.js:53-65`（jpeg 类型带 muser/mpass 的 HTTP 抓取）。
- 无 ONVIF 之外的"本地设备枚举"代码；`libs/onvifDeviceManager/` 只针对网络 ONVIF 设备。
- 断流看门狗：`resetStreamCheck` 1 分钟无流数据强制重启 monitor（`libs/monitor/utils.js:1189-1208`）；
  `resetRecordingCheck` 无录像写入超时重启（`:1167-1188`）；ffmpeg stderr 关键字
  （`No space left`、`Connection refused` 等）触发 `doFatalErrorCatch`（`:1599-1663`）。

### 3.2 FFmpeg 进程管理

- 两级 spawn：`s.ffmpeg`（`libs/ffmpeg.js:81-86`，spawn `node singleCamera.js`）→
  `singleCamera.js:121`（spawn ffmpeg，`detached: true`，独立进程组，可用
  `process.kill(-pid)` 整组杀，`singleCamera.js:72-85`）。
- 命令持久化：完整命令写 `cmd_<token>.txt`（`libs/ffmpeg.js:70-85`）供日志/调试。
- 管道数组：`createPipeArray`（`libs/ffmpeg/utils.js`），`-progress pipe:5`（`libs/ffmpeg.js:36`）
  持续回传 ffmpeg 进度（帧数/时间/带宽）供看门狗判断卡死。
- 停止：`cameraDestroy`（`libs/monitor/utils.js:125-240`）清定时器/管道 + `processKill`；
  事件录像进程用 `stdin.write('q')` + SIGINT/SIGTERM 优雅停（`libs/events/utils.js:691-695,806`）。
- **进程异常退出 = `fatalError`**（`libs/monitor/utils.js:1928-1960`）：状态置 Died(7)，
  `errorFatalCount++`，未超 `fatal_max` 则延迟重启（首次 5s，≥3 次后 10min），超过则 stop。

### 3.3 录像开始和结束机制

**持续录像（mode=record）**：
- 开始：monitor 启动时主 ffmpeg 命令自带 segment 输出（`buildMainRecording`，
  `builders.js:547-636`），进程活着就在录。
- 段结束判定：`-segment_list pipe:8` 回传段列表，**"新段名出现 = 上一段写完"**
  —— `catchNewSegmentNames`（`libs/monitor/utils.js:1534-1585`）正则匹配新文件名，随即
  `s.insertCompletedVideo(e, {file, events: detector_motion_count})`（`:1546`）。
- 结束（monitor stop）：`closeEventBasedRecording` → `cameraDestroy`（`monitorStop`，
  `libs/monitor/utils.js:924-983`）。

**完成入库**：`s.insertCompletedVideo`（`libs/videos.js:105-201`）→ stat 取 size →
`insertDatabaseRow`（`libs/videos.js:70-103`，`status:1`）→ 磁盘用量更新 →
`postProcessCompletedMp4Video`（`libs/video/utils.js:984-1022`，实际只截 timelapse 帧）→
uploader 扩展（fire-and-forget，`libs/videos.js:193-195`）。

### 3.4 Event-Based Recording（事件录像）★

完整代码路径（全部在 `libs/events/utils.js`，核心函数 `triggerEvent` `:891`、
`createEventBasedRecording` `:662`、`closeEventBasedRecording` `:799`）：

1. **常驻滚动 HLS 缓冲**（前提）：`buildEventRecordingOutput`（`builders.js:726-801`）在主 ffmpeg
   上输出一路 `-f hls ... +delete_segments` 到 `<streams>/<ke>/<mid>/detectorStream.m3u8`，
   只保留最近 `hlsListSize = secondsBefore/2 + 3` 个 2s 切片（默认保留约 5-6 秒）。
   注意：该缓冲流走独立的 `detector_buffer_vcodec`（`builders.js:731`），非 copy 时用
   libx264 `-tune zerolatency -g 1`（`:788-794`）。
2. **事件判定**：`triggerEvent`（`:891`）→ 过滤器/区域/锁/防抖（`detector_lock_timeout` 默认
   2000ms，`:383-398`）→ `runEventExecutions`（`:443`）。满足
   `filter.record && detector_trigger==='1' && mode==='start' &&
   detector_record_method==='sip'`（`:512-519`）才录像。
3. **开始录像**：文件名时间戳**回拨** `secondsBefore+1` 秒（`:517`）；
   `createEventBasedRecording` 内（`:662-798`）：
   - 去重：同一 `eventBasedRecordingLastFileTime` 窗口不重复起进程（非 overlap，`:670,674`）；
   - **硬超时**：`detector_timeout` 默认 **10**，单位**分钟**（`* 1000 * 60`，`:675-698`）；
     `watchdog_reset==='1'` 时新事件重置计时（`:683`）；
   - 起新 ffmpeg 进程（`:733-738`）：
     `ffmpeg -threads 1 -live_start_index -N -re -i <streams>/.../detectorStream.m3u8 -map 0:0
     -movflags faststart -fflags +genpts+igndts -c:v copy [-an] -strict -strftime 1 -y
     <videoDir>/<fileTime>.mp4`
     **`-c:v copy` = 纯 remux，不重编码**。
   - 扩展点 `onEventBasedRecordingStartExtensions`（`:717-720`）。
4. **结束**：两个出口，均先置 `allowEnd=true` 再杀进程：
   - 超时到期：`process.stdin.write('q')` + `kill('SIGINT')`（`:691-695`）；
   - monitor stop/restart：`closeEventBasedRecording`（`:799-816`）SIGTERM。
5. **收尾（finalize）**：`process.on('close')`（`:751-794`）：
   - `!allowEnd`（意外退出）→ **自动重启** `runRecord()`（`:752-758`）；
   - 正常结束 → `s.insertCompletedVideo({file, objects: matrices, endTime: now - secondBefore})`
     （`:761-765`）→ 可选自动压缩 webm（`:766-778`）→ 清 timeout/listeners/状态（`:788-793`）。
6. **完成后取片**：`getEventBasedRecordingUponCompletion`（`:592-631`）按
   `detector_send_video_length`（默认 10s）裁剪短片段存 fileBin，供通知带视频。

**与 Petrel 的映射**：Petrel 的 `IDLE/RECORDING/WAITING_FOR_CLEAR/FINALIZING` 状态机 ≈
Shinobi 的 `无事件 / eventBasedRecording[fileTime] 存在 / 等 detector_timeout 或新事件重置 /
process close 后 insertCompletedVideo`。Shinobi 没有显式状态机，是"隐式状态"（进程存在即
RECORDING）+ 单一硬超时（无"连续无人 N 秒即结束"语义——它是"连续 **有人事件** 才重置，且只有
硬上限没有快速结束"）。**Petrel 需要的 WAITING_FOR_CLEAR（无人超时快速结束）在 Shinobi 中没有
等价物，需自建。**

### 3.5 Detector Plugin 架构

三种插件形态（加载/连接代码）：

| 形态 | 进程模型 | 通信 | 代码位置 |
|---|---|---|---|
| 独立进程插件（推荐形态） | 独立 OS 进程（npm/Docker 安装） | **socket.io over websocket**：插件反向连主进程 8080 | 主侧 `libs/plugins.js:382-409`（`onWebSocketConnection`，监听 `ocv` 事件）；插件侧 `plugins/pluginBase.js:218-264`（`startClient`，连上后 `emit('ocv', {f:'init', plug, pluginKey})`） |
| host 模式插件 | 插件自己开 socket.io server | 主进程作 socket.io client 连插件 | `libs/plugins.js:243-297`（`init_plugin_as_host` + 2s 重连）；插件侧 `pluginBase.js:190-215` |
| 本地 worker 插件 | 主进程内 `worker_threads` | `parentPort.postMessage` | `libs/plugins/superUser.js:297-363`（`loadModule`）；`plugins/pluginWorkerBase.js:10-12,262-279` |

- 插件基座 `plugins/pluginBase.js`（412 行）：自带 `s.detectObject` 占位（`:172-175`）、
  JPEG 分片重组 `appendImageChunk`（`:105-122`，拼到 `0xFF 0xD9`，5s 过期丢弃 `:103`）、
  `processImage`（`:159-169`）、HTTP server（`:282`）、重连（3s×5 次，`:220-236`）。
- 认证：`pluginKey` 与 conf.json `pluginKeys[plug]` 比对，连接时从磁盘重读
  （`libs/plugins.js:345-381`）。
- `pluginCheck.js`（24 行）：插件**自身**的崩溃循环熔断（3 秒内反复启动则自我挂起）；
  仓库内无调用方（供仓库外插件模板用）【其具体消费方式尚未确认】。

### 3.6 检测结果的数据格式

权威格式（仓库内由内置 PAM 动检生产，`libs/cameraThread/libs/detectorUtils.js:167-183`
`buildDetectorObject`）：

```js
{
  f: 'trigger',
  id: <monitorId>,
  ke: <groupKey>,
  name: <name>,
  details: {
    plug: 'built-in',            // 或插件名
    reason: 'motion' | 'object',
    confidence: <0-100>,
    matrices: [                  // 检测框数组
      { x, y, width, height, confidence, tag /* 如 'person' */, color, id?, notice? }
    ],
    imgWidth: <检测帧宽>,        // 注意：是检测帧尺寸，不是原视频尺寸
    imgHeight: <检测帧高>
  }
}
```

- matrix 几何：`{x: minX, y: minY, width: maxX-minX, height: maxY-minY}`
  （`detectorUtils.js:422-444`）。
- 消费端：`triggerEvent` 读 `d.details.matrices/reason`（`libs/events/utils.js:944-1010`）；
  前端 `drawMatrices` 读 `x/y/width/height/tag/confidence/color` 并用
  `matrix / details.imgWidth` 换算到显示像素（`web/assets/js/bs5.monitorsUtils.js:746-785`）——
  **坐标按"检测帧尺寸 → 显示尺寸"线性缩放，隐含检测帧与视频同宽高比**。
- 外部插件样例：`test/opencvMotionTest.js:13-31`（`reason:'object'`、`mat.tag='person'`）。

### 3.7 `s.detectObject` 完整调用链

`s.detectObject` **只在插件进程内存在**（全仓库 6 处引用，均在 `pluginBase.js` /
`pluginWorkerBase.js`），主程序从不调用它。完整链路：

```
ffmpeg pipe:4 (MJPG 检测帧, 默认 1280x720 @ 2fps)
  │  builders.js:707/712/715/720  ("-an -f mjpeg pipe:4")
  ▼
主进程 stdio[4] data 事件
  │  libs/monitor/utils.js:1439-1456 (onDetectorJpegOutputAlone / Secondary)
  │  JPEG 分片重组（拼到 0xFFD9, :1280-1286）
  ▼
s.ocvTx({f:'frame', mon, ke, id, time: s.formattedTime(), frame: <chunk>})
  │  libs/plugins.js:18-21  (ocvTx = sendToAllDetectors)
  ▼
各插件 tx(data)
  │  socket.io cn.emit('f', x)（plugins.js:199）/ worker.postMessage
  ▼
插件 mainEventController case "frame"
  │  plugins/pluginBase.js:324-329 → appendImageChunk → processImage
  ▼
s.detectObject(buffer, d, tx, frameLocation, done)     ← 插件自己的推理代码
  │  pluginBase.js:159-175
  ▼
插件 tx({f:'trigger', ...}) 回传
  │  sock.emit('ocv', {..., pluginKey, plug})（pluginBase.js:258）
  ▼
主进程 onWebSocketConnection → pluginEventController case 'trigger'
  │  libs/plugins.js:23-27
  ▼
triggerEvent(d)  （libs/events/utils.js:891）
```

**帧发送窗口限制**：对象检测帧只在"动检事件后的短窗口"内发送——
`sendFramesFromSecondaryOutput`（`libs/events/utils.js:837-878`）由
`doObjectDetection`（`:986-994`，条件：内建 PAM 动检先触发 + 插件已连接 + 双开关开）
装配，emitter 5 秒后自动摘除（`:873-877`）。即**没有动检就不会给 AI 插件送帧**
（`detector_send_frames_object` 可配置，`builders.js:662` 有例外路径，细节【尚未确认】）。

### 3.8 检测矩形框叠加到视频的实现 ★

**结论：不存在"叠加到视频"的实现。检测框只存在于浏览器 DOM。**

证据链：

1. **服务端无绘图能力**：`require('canvas')`、`require('jimp')`、`fillRect`、`strokeRect`、
   `drawRect` 在 `libs/`、`plugins/`、`camera.js` 中 **0 命中**（`fillRect` 仅出现在
   `web/assets/vendor/` 的浏览器端第三方库）。`canvas`/`jimp` 不在 `package.json` 依赖中。
2. **框 = 绝对定位 div**：`web/assets/js/bs5.monitorsUtils.js:746-785` `drawMatrices`
   创建 `<div class="stream-detected-object">` 覆盖在视频元素上；
   `web/assets/css/bs5.liveGrid.css:203` `.stream-detected-object{position:absolute;...;
   border:3px dotted red;...}`。直播网格收到 socket.io `detector_trigger` 后绘制，
   **800ms 后自动移除**（`web/assets/js/bs5.liveGrid.js:1719-1752`）。
3. **`detector_trigger` 广播**：`libs/events/utils.js:1003-1010`
   `s.tx({f:'detector_trigger', ..., details: eventDetails}, `DETECTOR_<ke><mid>`)`；
   浏览器加入房间：`libs/socketio.js:806,817,1095`。
4. **录像回放时的"框"**：`web/assets/js/bs5.videoPlayer.js:203-221` 在 `ontimeupdate`
   里按 `video.currentTime` 反查 `loadedEvents[eventTime]` 重新 `drawMatrices`
   ——是**播放时**按事件时间重画 DOM 框，**不修改文件像素**。
5. **检测矩阵只以 JSON 存库**：`Events.details`（`libs/events/utils.js:494-504,1080-1086`）
   与 `Videos.objects`（≤509 字符的 tag 字符串，`libs/videos.js:85`）。

### 3.9 矩形框是否真正写入录像文件 ★★

**否。两条录像路径都与检测框无关：**

| 路径 | 编码方式 | 代码 | 含框？ |
|---|---|---|---|
| 持续录像（record） | 主 ffmpeg 进程内**独立编码一路输出**（`-f segment ...`），`-vf` 只有时间戳/水印/旋转/用户自定义 vf（`builders.js:609-621`），**无任何检测框 filter**；检测帧 pipe:4 是同一解码的旁路输出，结果从不回流编码器输入 | `builders.js:547-636` | 否 |
| 事件录像（sip） | 新起 ffmpeg 从滚动 HLS **`-c:v copy` 纯 remux**（连解码都不做） | `libs/events/utils.js:733` | 否 |

**对 Petrel 的含义（关键差距）**：A08 验收要求"最终录像文件本身包含检测框"，这在 Shinobi 中
**无现成实现、无现成依赖**，必须自建"解码 → 画框 → 重编码"流水线（或等效方案）。
可选方案与取舍见第 6 节建议。

### 3.10 插件与主程序通信协议

- **协议**：socket.io 事件，JSON 负载，帧数据为二进制 Buffer 挂 `frame` 字段。
  - 插件 → 主：事件名 `ocv`，`f` ∈ {`init`, `trigger`, `s.tx`, `log`, `s.sqlQuery`, `s.knexQuery`,
    `cpuUsage`, `gpuUsage`, `processCount`}（`libs/plugins.js:23-41` `pluginEventController`）。
  - 主 → 插件：事件名 `f`，`f` ∈ {`monitorUpdate`, `frame`, `frameFromRam`(仓库内无发送方，
    疑似预留), `init_plugin_as_host`}。
- **分帧**：`frame` 消息可能只含半张 JPEG；两端按 JPEG EOI `0xFF 0xD9` 重组
  （主侧 `libs/monitor/utils.js:1280-1286`；插件侧 `pluginBase.js:105-122`，5s 过期丢弃）。
- **心跳**：无应用层心跳；靠 socket.io ping/pong（`config.socketIoPingInterval` 60s /
  `pingTimeout` 130s，`libs/webServer.js:8-13`）。camera 线程 dataPort 有 10s 未认证即
  `terminate()`（`libs/dataPort.js:23-27`）。
- **崩溃/断线**：client 插件断线 → `removeDetectorPlugin` + 前端 `detector_unplugged`
  （`libs/plugins.js:299-317`）；host 插件 2s interval 重连（`:286-293`）；
  **主进程不重启插件进程**（生命周期归插件管理器/Docker）。
- **camera 线程通道**（独立于插件）：`libs/dataPort.js` —— 裸 websocket
  （`ws://localhost:<port>/dataPort`），首帧 token 认证（`libs/dataPortConnection.js:5-9`），
  支持 `trigger`（`:60-61` → `triggerEvent`）与主→线程 `updateDetectionSettings` 热更新
  （`singleCamera.js:144-160` → `detector.js:41-63`）。

### 3.11 录像文件生命周期管理

- **目录**：`libs/folders.js`（`s.dir.videos` 默认 `__DIR__/videos`，`s.dir.streams` 默认
  `/dev/shm/streams`）；per-monitor 目录 `<videosDir>/<ke>/<mid>/`
  （`createRecordingDirectory`，`libs/monitor/utils.js:1041-1068`）。
- **命名**：由 ffmpeg `-strftime` 生成 `%Y-%m-%dT%H-%M-%S.mp4`（`builders.js:632`）；
  **没有应用层 generateFileName**。事件录像 `<fileTime>.mp4`（回拨时间戳，`events/utils.js:706`）。
- **完成判定**：见 3.3（segment_list 新段名出现）；事件录像 = ffmpeg 进程 close。
- **保留/删除**（五条独立路径，**均无内容校验**）：
  1. 手动/API：`libs/webServerPaths.js:1982-1995` → `s.deleteVideo`（`libs/videos.js:202-271`，
     先查 DB 行再 `fs.rm`）；
  2. 天数保留：cron worker `deleteOldVideos`（`libs/cron/worker.js:235-281`，组级 `days` 默认 5 /
     监视器 `max_keep_days`）；
  3. 磁盘容量 purge：`purgeDiskForGroup`（`libs/user.js:90-94`）→ `deleteMainVideos`
     （`libs/user/utils.js:371-406`，超 `sizeLimit×videoPercent×0.9` 或
     `isFilesystemUnderPressure`（`statfs`，`maxDiskPercentUsed` 默认 95%）时删最旧 3 条，
     `libs/user/utils.js:37-62`）；
  4. 无运动删除：`detector_record_method==='del'` 时删无事件段
     （`libs/monitor/utils.js:1551-1567`）；
  5. orphan 处理（**补录**而非删除）：启动时扫"磁盘有文件但 DB 无行"补录入库
     （`libs/startup.js:123-155` → `libs/video/utils.js:22-220`）。
- **上传器**（`libs/uploaders/`：amazonS3/s3based/backblazeB2/googleDrive/webdav/sftp/mount）：
  - 触发点统一 `libs/videos.js:193-195`（入库后 fire-and-forget，未 await）；
  - **成功判定 = SDK 回调无异常**（或返回 fileId/id）；
  - **无应用层 checksum/内容校验**（目录内 `md5/sha256/sha1/hash` 0 命中；
    `s3based.js:77-87` 的 `WHEN_REQUIRED` 是 AWS SDK 传输层策略，Shinobi 未使用返回值）；
  - **无重试**（目录内 `retry` 0 命中）；
  - **无"上传成功后删本地"**（`deleteLocal/useLocalAfterUpload` 全库 0 命中）；
  - `mount.js` 唯一"类校验"：目标 size == 源 size 的幂等跳过比较（`mount.js:146-164`）；
  - webdav 甚至可能在传输完成前就插入 `Cloud Videos` 行（`webdav.js:88-119`，乐观落库）。

  > **对 Petrel 的含义**：PRD 6.3/6.4 要求的事务式同步（临时名 → size+SHA-256 校验 →
  > 原子 rename → 确认 → 删本地 → 持久化任务状态 → 指数退避重试 → 重启恢复）**Shinobi 完全没有**，
  > 必须全新实现。可参考的只有：orphan 扫描思路、磁盘压力 purge 思路、"新段名出现 = 完成"判定。

### 3.12 API 和事件通知机制

- **REST API**：express，`libs/webServerPaths.js`（~2327 行，~39 个 `app.get`），
  统一模式 `app.get(config.webPaths.apiPrefix + ':auth/<route>', req => s.auth(req.params, ...))`；
  API key 鉴权 `libs/auth.js:172-230`（session/apikey/userpass 三级）。
  手动触发事件的 API：`GET :auth/motion/:ke/:id?data=<json>`（`:1691`，
  受 `detector_http_api` 门控，`:1672-1683`）。
- **实时推送**：socket.io 房间模型（`libs/socketio.js:21-64` `s.tx`/`s.txWithSubPermissions`），
  房间如 `GRP_<ke>`、`DETECTOR_<ke><mid>`、`LIVE_<...>`。
- **事件通知链**：`triggerEvent` → `runEventExecutions`（`libs/events/utils.js:443-558`）：
  存快照 → 插 Events 行（`detector_save==='1'`）→ 起事件录像 → **监视器级 webhook**
  （`:525-535`，10s fetch 超时）→ 命令执行（`:537-554`）→ `onEventTrigger` 扩展。
- **通知器**：`libs/notifications/`（email/webhook/discord/telegram/pushover/mqtt/matrix/fcm），
  由 account 配置驱动（`libs/notification.js:13-28` 装配）。webhook 有 URL allowlist
  （`webhook.js:100-112`）。
- **Drop-in 事件**：FTP/SMTP/入站 MQTT 投文件触发（`libs/dropInEvents.js`），
  `.mp4` 直接 `insertCompletedVideo`，`.jpg` 触发 `triggerEvent`。
- **ntfy**：Shinobi **没有 ntfy 集成**（`ntfy` 0 命中）。Petrel 的 ntfy 模块可参考其
  webhook 通知器骨架（fetch + 超时 + 失败日志），但协议与去重策略需自写。

---

## 4. 可复用模块评估

> 前提：Shinobi 是**私有 EULA**（见第 6 节）。"复用"分两级：
> **R1 = 直接复制代码**（有合规风险，需逐文件登记来源/修改）；
> **R2 = 参考设计/接口约定，代码重写**（推荐默认方式）。
> 本节结论均基于第 3 节的源码证据，不做无证据断言。

### 4.1 适合参考设计（R2，建议）

| Shinobi 机制 | 证据位置 | Petrel 对应 | 借鉴要点 |
|---|---|---|---|
| 单 ffmpeg 进程多输出（预览/录像/检测帧/HLS 缓冲） | `libs/ffmpeg.js:27-86` + `builders.js` | 每摄像头一个 ffmpeg 采集进程 | 进程模型、管道布局（pipe:N 分工）、`-progress pipe:5` 看门狗 |
| 滚动 HLS 事件前缓冲 | `builders.js:726-801`、`events/utils.js:512-519,733` | 事件录像（A06/A07） | "事件前回看 N 秒"的实现范式；Petrel 需自行决定：HLS 缓冲方案 vs 环形目录方案（见 6.2） |
| segment_list 判定段完成 | `monitor/utils.js:1534-1585` | 录像文件 finalize（P3/P4） | "新段名出现 = 上一段完成"的无标记文件方案 |
| 隐式事件录像状态 + 硬超时 + 意外退出自动重启 | `events/utils.js:662-798` | 人员事件状态机（P4） | 进程存在即 RECORDING；`allowEnd` 语义；`runRecord()` 自重启 |
| per-monitor 完全隔离 + 看门狗族 | `monitor/utils.js:1167-1229,1717-1960`、`monitor.js:41-75` | 双路摄像头互不影响（P1/P8） | stream/recording/timelapse 三类看门狗 + stderr 关键字解析 + fatalError 退避重启 |
| 检测消息格式 `{f:'trigger', details:{matrices:[{x,y,width,height,confidence,tag}], imgWidth, imgHeight}}` | `detectorUtils.js:167-183`、`events/utils.js:944-1010` | RKNN 检测结果协议（P2/P3） | 字段命名直接沿用（含 imgWidth/imgHeight 约定），降低坐标换算歧义 |
| JPEG 流分片重组（EOI 0xFFD9） | `monitor/utils.js:1280-1286`、`pluginBase.js:105-122` | 检测帧传输（P2） | MJPG 管道分帧的标准做法 + 过期丢弃 |
| orphan 补录扫描 | `startup.js:123-155`、`video/utils.js:22-220` | 重启恢复（A15） | 启动时扫"文件在、DB 无行"补录；Petrel 扩展为"文件在、队列无任务"补任务 |
| 磁盘压力检测 + 分级 purge | `user/utils.js:37-62,371-406`、`user.js:43-88` | 本地存储监控与低空间告警（PRD §10） | `statfs` + 百分比阈值 + 删最旧策略（Petrel 需加"待同步文件最后删"优先级） |
| 事件 webhook 通知骨架 | `notifications/webhook.js:15-112`、`events/utils.js:525-535` | ntfy 通知器（P7） | fetch + 超时 + 失败日志 + URL 白名单思路（ntfy 协议自写） |
| 文件命名 `YYYY-MM-DDTHH-mm-ss` + per-camera 目录 | `builders.js:632`、`basic/utils.js:91-94` | 录像文件命名（PRD §4.3） | 同名约定 + `s.nameToTime` 反解析思路；Petrel 文件名加摄像头标识（PRD 要求） |
| 手动触发 API（`/motion/:ke/:id?data=json`） | `webServerPaths.js:1672-1691` | 调试接口 | 用模拟检测结果驱动状态机的测试入口（PRD §11.3） |

### 4.2 不适合复用（整体或大段复制）

| 模块 | 原因（源码证据） |
|---|---|
| 事件录像的 `-c:v copy` remux 本体 | 其前提是"HLS 缓冲流的编码器没有框"。Petrel 要求**文件里必须有框**，必须重编码路径；直接搬反而误导 |
| 上传器全家（`libs/uploaders/*`） | 无校验/无重试/无安全删除（3.11），与 PRD §6 硬性要求冲突；且 provider 全是云盘/SMB 场景错配（`mount.js` 只写已挂载点，无 SMB 客户端能力） |
| 插件体系（`plugins/*` + `libs/plugins.js`） | 面向"多插件 + Web 管理 + cluster 选最闲插件"设计（`plugins.js:156-158`），依赖 socket.io 全套；Petrel 只有 1 个 RKNN detector，用本地 socket/管道 + 自定义 JSON 协议更轻。借鉴消息格式即可 |
| Web/UI/多用户/权限/LDAP/RTMP/ONVIF/子节点 | V1 明确不做（PRD §13）；且这是 Shinobi 体积大头 |
| MySQL/knex 全表模型 | RK3399Pro 上跑 MySQL 过重；Petrel 用 SQLite（WAL）即可（设计阶段确认） |
| `test/` 目录 | 非测试框架，多为对接脚本；`testEventBasedRecordingModule.js` 实为 customAutoLoad 演示模块（29 行，无断言，无人 require） |
| 配置系统（`libs/config.js`） | 仅默认值填充、无 schema 校验（`config.js:1-15`）；PRD §9 要求合法性检查，需自建（PyYAML + 校验） |

### 4.3 直接复制代码（R1）的风险提示

唯一可考虑的 R1 候选是**极小的纯函数**（如 JPEG EOI 分帧、时间戳命名/反解析、
segment_list 行解析），均为 ~10-30 行、无依赖逻辑。即便复制这些，按 PRD §14.12 必须登记
源文件/commit/许可证/修改内容。**默认策略：全部 R2，不复制。**

---

## 5. 检测框写入录像：Petrel 必须自建（差距分析）

Shinobi 证明的两件事：
1. 它的录像链路（segment / HLS-remux）**天然不产生检测框**；
2. 它的检测帧旁路（pipe:4，默认 1280×720@2fps）+ 异步 trigger 模式**没有帧级同步**。

Petrel A08 需要"文件像素里有框且位置准确"，可行实现路径（设计阶段定案，此处仅列证据支撑的
选项）：

- **方案 A（录像时烧入）**：采集 ffmpeg 输出 raw 帧（或 Python 直接读 V4L2）→ Python/OpenCV
  `cv2.rectangle` 画框 → pipe 进编码 ffmpeg（RK3399Pro 上用 `h264_rkmpp`/`h265_rkmpp` 硬编，
  可用性【需在 RK3399Pro 验证】；无硬编则 libx264 ultrafast，CPU 占用【需实测】）。
  框-帧同步天然正确（同一帧流）。代价：全程逐帧处理，双路 1024×768@30 的可行性需实测。
- **方案 B（事件段烧入）**：全程录 MJPG（UVC 原生，零转码）→ 事件结束（或事件期间）对事件段
  做"解码 + 画框 + 重编码"后处理 → 产出最终带框 MP4（原 MJPG 保留为可恢复源）。
  代价：事件期间 CPU 峰值高；"最终文件"是后处理产物，需定义崩溃时的降级语义（至少 MJPG 原片在）。
- **方案 C（HLS 缓冲 + 烧入缓冲流）**：学 Shinobi 的滚动缓冲，但缓冲流编码器前插入画框滤镜。
  ffmpeg `drawbox` 参数是表达式，动态多框需要每帧更新（如 overlay 一张透明 PNG 层），
  实现复杂且依赖每帧都能生成图层【尚未确认 ffmpeg 是否有更轻的 per-frame drawbox 更新机制】。

**坐标换算要求**（PRD §5.4/5.5）：检测输入帧（可能降采样/letterbox）→ 原始视频像素的映射
必须在 detector 进程内完成并作为结果的一部分返回（Shinobi 的 `imgWidth/imgHeight` 约定只解决
"检测帧→显示"的线性缩放，**不解决 letterbox/aspect 不一致**，Petrel 协议需显式携带映射参数）。

---

## 6. 许可证与代码复用风险

来源：`COPYING.md` / `LICENSE.md`（内容一致，v1, 2018-06-04，Shinobi Systems）。

1. **不是 OSI 开源许可证**，是"EULA 式私有授权"。免费使用条件（`COPYING.md:54-70`）：
   个人用途、非商业场所、研究/教育、测试、中小学、<50 摄像头紧急服务、<100 摄像头医疗机构。
2. **商业使用需购买订阅**（`:39-52`）：售卖软件使用、随硬件售卖、**"用于买卖商品/服务的场所"**
   均属商业；2022-07-12 起 ≥25 路活跃摄像头即按商业处理（除非学校）；>150 路需企业许可。
   免费使用若属豁免组织，需展示 "shinobi.video" 字样（`:68`）。
3. **修改权受限**（`:94-98`）：许可方可以修改，但**应 Shinobi 要求提供修改**；不得改动版权声明；
   若修改代码并入官方代码库则版权归 Shinobi Systems。
4. **贡献即转让**（`:104-106`）：所有贡献代码归 Shinobi Systems 所有。
5. **再品牌**（`:100-102`）：可去除前端品牌，但版权声明必须保留。
6. **无保修**（`:108-114`）；争议管辖温哥华法院（`:121-125`）。

**对 Petrel 的结论**：
- Petrel 是**新系统**，不是 Shinobi 的修改版 → 不落入"修改需回传/版权归属"条款。
- 直接复制 Shinobi 源码文件进 Petrel（即使个人使用场景通常免费）会：
  (a) 使 Petrel 携带其版权声明与"非 OSI"授权条款；(b) 若 Petrel 未来用于任何商业场景
  （如店铺/出租屋/多用户），复制部分触发商业订阅义务；(c) 无法自由修改/再分发。
- **建议**：
  1. 代码层面采用 R2（参考设计，重写）；确需 R1 的极小片段逐文件登记（源文件、commit
     `f1fd8071`、许可证、修改说明）；
  2. 在 `ARCHITECTURE.md`/`README.md` 声明 Petrel 独立实现、受 Shinobi 设计启发；
  3. 本分析报告（SHINOBI_ANALYSIS.md）保留对 Shinobi 源码的**引用式**说明（路径+行号+短引文），
     属事实性引用，不复制受保护表达。
- **需要用户确认的问题**：Petrel 的部署场所是否属于"买卖商品/服务的场所"？若属于商业场景，
  建议与 Shinobi Systems 确认授权边界（`COPYING.md:72-74` 提供协商渠道），或彻底避免任何代码复制。

---

## 7. 对 Petrel 的架构建议（初步，供第三阶段 ARCHITECTURE.md 深化）

### 7.1 技术栈建议（基于源码证据，不是照搬 Shinobi）

| 层 | Shinobi 做法 | Petrel 建议 | 理由 |
|---|---|---|---|
| 编排/状态机 | Node.js + MySQL + socket.io | **Python 3 单进程编排**（asyncio）+ SQLite(WAL) | RK3399Pro（ARM64, 2GB RAM）跑 Node+MySQL 过重；RKNN 生态在 Python；PRD §8 允许"适合嵌入式设备的实现方式"；V1 无 Web 管理界面需求（§13），socket.io 无消费方 |
| 采集/编码 | ffmpeg 子进程 + stdio 管道（**借鉴**） | ffmpeg 子进程 + 管道（同范式，自写命令构建） | 成熟、可杀进程组、`-progress` 看门狗；Petrel 需新增：by-id 设备发现、MJPG 参数协商、双路带宽检查（Shinobi 均无） |
| 检测 | socket.io 插件协议（借鉴格式） | **独立 Python 进程**（RKNN），本地 TCP/Unix socket + JSON(NDJSON) 或共享内存帧 + socket 控制 | PRD §8 明确允许；隔离 NPU 崩溃（PRD §10）；协议沿用 Shinobi matrices 字段命名 + 扩展坐标映射 |
| 事件录像 | 滚动 HLS + copy remux（**范式借鉴**，本体替换） | 见第 5 节方案 A/B（设计阶段实测后定） | A08 强制带框 |
| 本地存储 | 目录 + Videos 表 + orphan 扫描（借鉴） | 目录（日期/摄像头分层）+ SQLite 录像表 + orphan 补录 | 同范式，更轻 |
| NAS 同步 | 无（uploader 均不合格，3.11） | **全新实现**：持久化任务表（SQLite）→ 临时名复制 → size+SHA-256 → rename → 确认 → 删本地；指数退避；重启恢复；SMB 客户端（`smbclient` CLI 或 Python `smbprotocol`，选型在设计阶段） | PRD §6 硬性要求 |
| 通知 | webhook 骨架（借鉴） | ntfy HTTP POST（自写）：事件级去重（一次事件一条开始通知 + 可选结束通知）、超时、有限重试、失败不影响录像 | PRD §7；Shinobi 无 ntfy |

### 7.2 关键设计问题的初步答案（设计阶段展开）

- **两路互不影响**：每摄像头独立 ffmpeg 进程 + 独立采集线程/协程 + 独立事件状态机 +
  独立故障域（借鉴 Shinobi per-monitor 隔离，`monitor.js:41-75`）；detector 进程按"每摄像头
  一个推理队列"或"单进程双路轮转"两种候选（P2 实测 NPU 占用后定）。
- **框真正写入文件**：第 5 节方案 A/B；验证方式 = ffmpeg 抽帧 + 像素检查（PRD §5）。
- **NAS 断线不丢录像**：录像永远先落本地；同步是独立协程/进程 + 磁盘持久任务队列
  （Shinobi 无此机制，Petrel 自建；借鉴 orphan 扫描做重启恢复）。
- **重启恢复**：启动时 (1) 扫录像目录补录未完成文件（借鉴 `startup.js:123-155`）；
  (2) 读 SQLite 同步队列恢复任务（Petrel 自建）；(3) 摄像头重连（借鉴看门狗退避重启）。
- **ntfy 故障不影响录像**：通知在独立协程 + 有界队列 + 丢弃策略（超限时丢弃并计数），
  录像路径零依赖（借鉴 Shinobi "扩展点 fire-and-forget"思想，`videos.js:193-195`，但加队列上限，
  修正其无界隐患）。
- **检测流与视频流同步**（执行总指令约束 #1）：
  - 若方案 A（同一帧流上画框）：天然同步，无需跨流关联；
  - 若方案 B：检测结果必须带**帧号/PTS**（detector 协议新增字段），画框时按帧号匹配；
    Shinobi 的"事件时间=墙钟、无 PTS"模式（3.7/3.10）**不可照搬**。

### 7.3 明确的"不要做"

- 不要引入 socket.io / MySQL / Web 前端 / 多插件体系 / 多用户权限。
- 不要做"持续录像 + 事后删无事件段"（Shinobi `del` 模式）——Petrel 是纯事件录像，
  非事件时段不编码不写盘（省 NVR 最贵的 CPU/IO）。
- 不要在 detector 进程里做录像/存储/通知（故障隔离）。

---

## 8. 需要在 RK3399Pro 上验证的事项（供第二阶段）

1. **ffmpeg 版本与硬件编码器**：`ffmpeg -encoders` 是否有 `h264_rkmpp`/`h265_rkmpp`
   （决定第 5 节方案 A 的编码路径与 CPU 占用）；`-progress` 输出格式。
2. **V4L2 双路实测**：EP17WD/EP17LM 的 `v4l2-ctl --list-formats-ext`（by-id 路径）、
   双路 1024×768 MJPG 并发帧率、USB 总线带宽（`dmesg`/`lsusb -t`）、帧间隔抖动。
3. **RKNN 工具链**：设备端 `rknn_api.so`/`librknnrt.so` 版本、`rknn_server`（如用）、
   Python `rknnlite` 版本、YOLOv5n（或其他候选）转换后的算子兼容性与 NPU 推理 FPS
   （单路/双路、不同输入分辨率 416/640）。
4. **NPU 与 CPU 争用**：双路推理 + 双路编码 + 画框（若方案 A）同时跑时的 CPU/NPU/内存/温度
   （`/sys/class/thermal`、`top`、`free`），长稳 30min+。
5. **磁盘**：本地录像盘剩余空间、fs 类型（ext4/f2fs）、写带宽；`statfs` 压力阈值设定。
6. **SMB**：到 `192.168.0.110` 的 SMB 版本协商、挂载/`smbclient` 可用性、断线恢复行为
   （断网时 `smbclient` 命令的报错与超时，决定同步服务的退避参数）。
7. **系统环境**：发行版/内核、Python 版本（RKNN runtime 对 Python 版本有要求）、
   systemd 可用性、时区/时钟源（录像命名依赖系统时钟）。
8. **网络**：ntfy 可达性（本机/内网/公网 URL）、延迟、失败时的 socket 行为。

---

## 9. 尚未确认清单（诚实记录）

1. `detector_send_frames_object === '0'` 且 PAM 关闭时对象检测帧是否仍发送（`builders.js:662`
   的 `objectDetectorSendFrames` 组合逻辑边界）——细节未逐一展开。
2. `detector_record_method === 'hot'` 与 `'sip'` 的行为差异（`hot` 在代码判定中存在
   `events/utils.js:408,515` 但 UI 不暴露、HLS 缓冲只为 `sip` 生成）。
3. 事件录像 ffmpeg 读滚动 m3u8 时，若主 ffmpeg 恰好重启导致 m3u8 停更，事件录像进程的具体
   表现（无显式守护代码；`events/utils.js:751-758` 只会自动重启 remux 进程）。
4. `frameFromRam` 消息的主进程发送方（仓库内未找到，疑为预留）。
5. `plugins/pluginCheck.js` 的仓库外消费方式（插件模板）。
6. `config.cron.deleteNoVideo` 是否有消费方（检索未见，疑似 dead config）。
7. `webdav.js:88-119` 乐观落库的运行期实际后果范围（前端播放行为）。
8. 外部 AI 插件（opencv-motion 等 npm 包）内部实现（不在本仓库）。
9. Shinobi 对 UVC `local` 输入在断线/重插场景下的实际恢复行为（源码只有"ffmpeg 失败 →
   monitor 重启"路径，无 by-id 重绑逻辑；真实设备行为需 P1 实测）。

---

## 10. 交付物与下一步

- 本文件 = 第一阶段交付物 `SHINOBI_ANALYSIS.md`（已提交至 Petrel 仓库 `local/prd` 分支）。
- **等待用户审核后**进入第二阶段：RK3399Pro 硬件调查（`HARDWARE_COMPATIBILITY.md`），
  按第 8 节清单执行 SSH 检查。
- 本阶段未创建任何业务代码，未修改 Shinobi 目录（仅只读）。
