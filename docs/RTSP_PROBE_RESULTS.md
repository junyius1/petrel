# V1.1 RTSP 探针结果

阶段计划见 `RTSP_DESIGN.md` §3。本文档记录每个 Probe 的设备端实测证据。
通过全部三个 Probe 才允许进入 `petrel-rtsp` 主体开发（PRD §16.10.7 强约束）。

---

## Probe-1：RGA 640×960 双 blit 合成 → MPP H.264 硬编（E1 EXT_DMA import）

**状态：PASS（2026-12-10，设备 uptime 3.5h，round 8 soak 全程未受影响）**

- 源码：`probes/rtsp/probe1.c`（381 行，自包含，无项目依赖）
- 部署/运行：`python3 probes/rtsp/run_probe1.py`（paramiko 密码认证，凭据走
  `scripts/hwprobe/ssh_helper.py`，绝不入库）
- 设备端产物：`/tmp/petrel-probe1/probe1`（aarch64，gcc -Wall -O2，
  `-lrockchip_mpp -lrga -lpthread -lm`）

### 1. 验证内容

```
RGA 3.02 (Rga built version:06fc7c4)
  c_RkRgaGetAllocBuffer ×3：srcA/srcB 640×480 NV12（各 460800 B），
                           dst 640×960 NV12（921600 B）
  c_RkRgaGetMmap / c_RkRgaGetBufferFd → DRM prime fd（/dev/dri/renderD128，
    本机无 /dev/ion、无 /dev/dma_heap，RGA 走 DRM allocator——
    MPP 日志 "NOT found ion allocator / found drm allocator" 与之自洽）
  c_RkRgaBlit ×2/帧：srcA→dst[0,0,640,480]（RGB 上半）、
                     srcB→dst[0,480,640,480]（NIR 下半）
MPP H.264 编码器（rockchip_mpp firefly build 3fedc6cd 2020-10-23，即生产
  同库）：640×960 / MPP_FMT_YUV420SP / stride 640×960 / CBR 2000kbps
  [1500:2000:2500] / 15fps in&out / GOP 30 / High(100) / level 40 /
  CABAC / trans8x8
  E1：mpp_buffer_import(MPP_BUFFER_TYPE_EXT_DMA, dst_fd, 921600)
  —— 整程一次，与生产 hwpipe.c 同模式
  成熟帧循环：每帧一次 encode_put_frame + 恰好一次 encode_get_packet
  （MPP_SET_OUTPUT_TIMEOUT=MPP_POLL_BLOCK），SPS/PPS 经 MPP_ENC_GET_HDR_SYNC
```

300 帧，src 为 CPU 填充的渐变测试图案（yA 周期 25 帧、yB 周期 24 帧，
避免 H.264 静态跳帧）。

### 2. 实测结果（两次独立运行，数值一致）

| 断言 | 设计判据 | 实测 | 结论 |
|------|----------|------|------|
| A. 双 blit 耗时 | < 2 ms/帧（预算 66ms 内） | **中位 1.24–1.26 ms，均值 1.36–1.39 ms** | ✅ |
| B. MPP import + 出包 | 成功、SPS/PPS 完整 | `mpp_buffer_import EXT_DMA fd=10 size=921600 OK`；300 帧 0 错，码流 245,645 B | ✅ |
| C. fd 无泄漏 | 前后不增长 | f0=21 → f16=27 → **f16..f288 恒 27**，warm_delta=-1 | ✅（见 §3） |
| D. RSS | 稳定后无趋势 | 长驻进程语义下不单独断言（fd 饱和 + 300 帧无 err 已覆盖分配路径；生产 soak 持续验证） | — |
| E. 解码无错帧 + 上下分区 | ffprobe 全解 | H.264 **High** 640×960 yuv420p 15/1，`nb_read_frames=302`（300 内容帧+EOS flush 2 包，符合 EOS 双 flush 设计）；ffprobe 零告警 | ✅ |
| 合成真实发生 | CPU 回读 | 自检 top_Y=200（期望 200）；首帧回读 top_Y=40 / bot_Y=40（期望各 40） | ✅ |

编码耗时：**中位 9.05–9.16 ms**，均值 ~10 ms（预算 66 ms/帧，裕度 ~6×）。
blit+enc 合计中位 ~10.3 ms/帧 → 15 fps 链路（含未来 RTSP 分发）无压力。

码流 98.3 kbps（目标 2 Mbps CBR）：低于目标是**测试图案所致**（两纯色块
渐变，信息量趋近零，VPU 按 RC 下限压码率；bps_min 1.5Mbps 是上限约束不
是下限强制）。**非缺陷**——生产画面（真实摄像头 + 检测框）信息量充足时
CBR 会收敛到 2Mbps。留待 Probe-2/生产接入真实帧后复测。

### 3. fd 计数判据修正（重要）

设计稿 §3.1 断言 C 原写"前后一致"。实测全程 delta=+5/+6，**但这不是泄漏**：

```
f=0   fd=21        (RGA 3 个 prime fd + rga fd 已开)
f=16  fd=27        (前 16 帧内 MPP 编码器惰性打开 vpu/drm fd，一次性 +6)
f=16..f=288 fd=27  (之后 272 帧零增长)
```

增长全部发生在编码器前 16 帧（VPU 惰性初始化），热身后完全平坦。
**真正的泄漏信号是热身后的增长**（本探针 = 0）。probe1 的 PASS 判据据此
修正为 `warm_delta < 2`。

对生产的含义：`petrel-rtsp` 每进程一次性 +6 fd，量级可忽略；**不需要**
针对 RGA/MPP 做 fd 回收。注意：已知 `c_RkRgaFree` 本板每次泄漏 1 fd
（hwpipe.c §RGA 条），生产 petrel-rtsp 应复用固定 buffer 池（2 dst slot
整程不 Free），与 hwpipe strip 池同款。

### 4. 退出路径 abort —— 已知 R6，非 Probe-1 缺陷

probe 正常退出时触发：

```
mpp_meta: Assertion list_empty(&mlist_meta) failed at ~MppMetaService:112
mpp_buffer: ~MppBufferService cleaning leaked group / leaked buffer
munmap_chunk(): invalid pointer        → SIGABRT
```

这是 `hwpipe.c` 头注与 `HARDWARE_COMPATIBILITY.md` 已记录的 **R6**：
本机 MPP 1.4.0 析构路径损坏。生产 petrel-pipe 长驻（boot→reboot，内核回收
资源），**从不**调 MPP destroy，故不受影响。probe1 在统计全量输出后
`_exit()` 跳过该路径（与生产长驻语义一致）。同理，设备端 `ffmpeg` 解
Annex-B 文件退出时的 `corrupted size vs. prev_size` abort 也是 ffmpeg 侧
MPP 硬解的同一 R6——**解码过程本身 0 错**（ffprobe 全量验证）。

### 5. 开发过程发现（留档，供 petrel-rtsp 实现参考）

1. **NV12 UV 平面尺寸**：Y=w*h 字节、UV=N12 交错 w*h/2 字节。CPU 直接填充
   NV12 时 UV 循环边界是 `w*h/4` 对（不是 `w*h/2` 对），写错即越界 153600 B
   segfault。probe1 首版即踩中（gdb 定位 `fill_nv12`），已修。
2. **RGA blit 前置自检顺序**：先 RGA 自检（真实 blit+回读）再 MPP init。
   本板顺序颠倒（MPP allocator/frame 先于 RGA 自检）曾出现读回全 0
   （hwpipe.c §diag3 记录）。probe1 按此顺序。
3. **dst rect 语义**：1:1 上半 blit 用 `rga_set_rect(&dst.rect, 0, 0, 640,
   480, 640, 960, NV12)`——w/h 是裁剪窗口，wstride/hstride 是整帧 stride。
   下半同理 `(0, 480, 640, 480, 640, 960)`。
4. **`rga_set_rect` 签名**（本机 `/usr/include/rga/drmrga.h`，8 参）：
   `(rect, x, y, w, h, wstride, hstride, format)`。
5. **RGA API 全走 RgaApi.h 的 c_RkRga\***（非 drmrga 低级接口），与生产
   hwpipe 一致；`mmuFlag=1`。
6. MPP 编码器配置项名（实测有效）：`rc:fps_in_denorm` / `rc:fps_out_denorm`
   （注意不是 `fps_in_den`）、`h264:profile=100`（High）、`h264:cabac_en`、
   `h264:trans8x8`。

### 6. 结论

**640×960 RGA 双 blit → MPP EXT_DMA 硬编链路稳定成立**：无 blit 失败、无
encode 错误、fd 热身后零增长、性能裕度充足（blit 1.25ms + enc 9.1ms，
15fps 预算 66ms）。**Probe-2 授权开始**（最小 RTSP server + S10+ 手机
兼容性）。生产 `petrel-rtsp` 的 2-slot dst 轮转、固定 buffer 池、退出
不 destroy 等实现约束见上 §3/§4/§5。


---

## Probe-2：RTSP server 兼容性原型（`probes/rtsp/probe2.c`，TCP INTERLEAVED + RFC 6184）

状态：**PASS（2026-12-11，手机 S10+ 彩条验收通过）**

### 1. 验证内容

- 最小 RTSP server：OPTIONS/DESCRIBE/SETUP/PLAY/PAUSE/TEARDOWN，仅 TCP
  interleaved（channel 0x00 视频），SDP 静态（H.264/96，640×960，15fps，
  `profile-level-id=64c028`，sprop-parameter-sets 兜底）。
- H.264 RTP payload：单 NALU ≤1386B 直接封装（12B 头），否则 FU-A 分片
  （14B 头，chunk ≤1384B）；SPS/PPS 随 I 帧前置 + SDP config 双保险。
- 源：Probe-1 编码包，按 15fps 循环；PLAY 从下一 IDR 起送。

### 2. 宿主机验证（双独立实现，全绿）

| 项 | FFmpeg (lavf 6.0) | GStreamer 1.24 rtspsrc |
|---|---|---|
| ffprobe 识别 | h264/High/640×960/yuv420p/15fps ✓ | — |
| 25s 解码跨 loop wrap | 0 错（bytestream/corrupt/concealing 全 0） | — |
| 20s 帧数 | 301（=15fps） | — |
| 3×5s 重连 | 各 76 帧 | — |
| 10s 拉流+depayload | — | 0 错（rtph264depay 严格解析通过） |
| Annex-B 重组 | 340 RTP → 316 帧解码 0 错 | — |

Wire 日志（单客户端 5 会话）：`OPTIONS→DESCRIBE→SETUP→PLAY(200)→TEARDOWN`
全干净，0 个 4xx/5xx。

### 3. 手机验收（S10+，192.168.31.129）

**彩条源**（SMPTE 7 竖条，顶 shift=0 / 底 shift=3，时间 Y 脉冲）在 tinyCam
正常显示：上下两组彩色竖条、色彩稳定无闪烁。整条链路
（RGA 合成**含色度** → MPP 硬编**含 FU-A** → RTSP TCP 传输 → 手机解码）
用真实彩色内容闭环。

**验收判据修正（重要）**：Probe-1 原灰填充（Y 渐变、UV 恒 128）只能验证
**亮度通路**——色度通路（MPP 读 UV 平面的 stride/偏移）灰测试流完全测不
出，上真实彩色画面即花。2026-12-11 起 Probe-1 主循环改为 SMPTE 7 彩条
（每列 Y/U/V 全不同），f=0 回读验证从"只验 Y"升级为 **Y+UV 双验**
（实测：`top_Y=161 bot_Y=70 top_U=54 top_V=145 bot_U=240 bot_V=90`，全中）。

### 4. 开发过程发现（两个生产级 bug，均被彩条流逼出，留档供 petrel-rtsp）

1. **FU-A 分片长度上限算错（严重）**：`il_write` 上限 `FRAG_MAX`(1398) 是
   *RTP 包*总长，但单包路径判据 `len<=FRAG_MAX`（12+len 越界）、FU-A chunk
   上限 `FRAG_MAX-2`（14+chunk 越界）——任何 >1386B 的 NALU 全被 EINVAL
   拒绝。灰度流 817B/AU 永不触发 FU-A，bug 潜伏；彩条流 2041B slice 全流
   `WRITE_FAIL` 显形。**生产 RTP 组包：单包判据 `len<=FRAG_MAX-12`，
   FU-A chunk `<=FRAG_MAX-14`。**
2. **多客户端广播 + 按客户端背压**：tinyCam 同时开两条 RTSP 连接（预览+
   播放器），旧"单播放器限制"对第二条回 454 → 播放器饿死。改：同一 AU
   广播所有 playing 客户端，新客户端 `join_idr` 在下一 IDR 处加入（不重置
   全局游标，已在播客户端 GOP 连续不破坏）。背压：慢客户端停读时旧逻辑
   `il_write` 20ms 自旋卡死**整帧发送循环**拖垮所有客户端；改 `blocked_until`
   该客户端单独跳帧 500ms，断连由 read 侧 r==0/READ_ERR 兜底。

另（协议细节，前序轮次固化）：SETUP 无 interleaved → 461 是标准回退
信号；`client_port` 缺失时 server 必须分配合法端口（RFC 2326 §10.8，
ffmpeg 对 0 端口 EPERM）；PLAY 成功 = 200 OK（非 201）；interleaved 头
严格 4 字节（6 字节版曾致 FFmpeg 整条流帧错位）；PLAY 后必须从 IDR 起送。

### 5. 客户端兼容性记录

| 客户端 | 结果 | 定性 |
|---|---|---|
| FFmpeg lavf 6.0 | ✅ 全过 | 服务端 TCP-interleaved 正确 |
| GStreamer 1.24 rtspsrc | ✅ 全过 | 第二独立实现确认 |
| tinyCam Monitor PRO（TCP） | ✅ 彩条正常 | **验收通过** |
| VLC for Android 3.0.25 | ❌ | 客户端缺陷：URL `:rtsp-transport=tcp`
  被 Live555 忽略、SETUP 恒发 UDP、461 后不回退 TCP（5 轮字节级 wire
  证据，含 read hexdump）。与画面无关，非服务端问题 |
| IP Camera Viewer | 灰源时"黑白闪烁" | 实为**正确渲染灰度测试源**
  （见 §3 验收判据修正），非解码故障 |

### 6. 结论

**自研 RTSP（TCP INTERLEAVED + RFC 6184）与目标客户端兼容，P9.5b 通过**，
无需触发 §4.5 回退判据（不切 rtspsink）。生产 `petrel-rtsp` 实现时必须
携带 §4 的两个修复（FU-A 长度上限、多客户端广播+按客户端背压）与 §4 尾
的协议细节约束。


---

## Probe-3：`PRT_REQUEST_OVERLAY` 协议 + 拉帧开销（2026-12-11）

状态：**结论 = 设计断言修订**（原 A/B 断言在单线程 poll 模型下不可达成；
改用"帧新鲜度"语义，见 §结论。C 项通过，录像链路零影响。）

### 1. 实现

- `common/proto.h` / `proto.py` / `tests/test_proto_sync.py`：新增
  `PRT_REQUEST_OVERLAY = 7`（op 7，向后兼容，旧客户端不受影响）。
- 应答 = 16B 头 + 460800B NV12：`u64be ts_v4l2_ns`（DQBUF 的
  `v4l2_buffer.timestamp`，驱动硬件钟，帧身份）+ `u64be ts_realtime_ns`
  （DQBUF 返回时刻 `CLOCK_REALTIME`，与 RTSP/宿主同钟域）+ **绘框后**
  640×480 NV12（`nv12_bo` 编码前状态：检测框 + 时间戳水印已烧入，
  与录像同源；区别于 `PRT_REQUEST_FRAME` 的 clean 帧 `down_bo`）。
- `hwpipe_latest_overlay_nv12()`：memcpy 460KB；要求采集分辨率恰为
  640×480（V1.1 定案）；首帧编码前拒绝。
- stale 拒绝语义同 `REQUEST_FRAME`（"frame stale" 错误串，相机断流不喂死帧）。

### 2. 实测（基线 15s + 背靠背拉帧 45s，每路独立线程不限速）

| 指标 | rgb | nir |
|---|---|---|
| overlay 实际服务率 | **25.5 fps** | **1.2 fps** |
| RTT min/avg/p99/max | 3.3 / 38 / **167.5** / 413 ms | 3.1 / 845 / **3282** / 4304 ms |
| **frame-age**（now − ts_realtime） | 21 / 48.5 / **64.1** / 93.1 ms | 20.7 / 35.3 / **58.1** / 58.8 ms |
| pipe CPU 基线→测试 | 55.8% → 65.4% | 82.3% → 64.6% |
| 录像 | enc 27.0/s，feed_fail=0 ✓ | enc 40.3/s，feed_fail=0 ✓ |

（pipe 基线 CPU 本身 55-82%：V4L2 30fps + MPP 解/编 + RGA 全硬件管线的
常态开销，与 overlay 无关。）

### 3. 判定（对照设计 §3.3 原断言）

- **C 录像链路不受影响：PASS** —— 两路 feed_fail=0、编码持续推进。
- **A CPU 增量 <2%：不成立** —— rgb +9.6%（460KB memcpy @25fps 的实测
  代价，原估算"loopback memcpy 30/s"漏计了 45% 的 640×480 帧体积）；
  nir 为负（噪声级，基线测量窗口波动）。
- **B RTT P99 <5ms：不成立** —— P99 167ms/3.3s。根因：**pipe 是单线程
  poll 模型**，UDS 请求与 V4L2 DQBUF burst / RGA blit / MPP 编解码同线程
  排队；帧数据本身始终新鲜（frame-age P99 58-64ms），慢的是请求响应。

### 4. 结论（设计修订，供 P9.6）

1. **RTT 目标作废，改用帧新鲜度目标**：RTSP 拉帧不追求低 RTT，而追求
   **frame-age P99 < 100ms**（实测 58-64ms，达标）。RTSP 侧每 66ms
   （15fps）发一次 overlay 请求，取"最新帧快照"；响应延迟只影响该次
   请求，不阻塞后续（每次独立连接）。
2. **CPU 预算修订**：overlay 拉帧对 pipe 的增量按 **≤10%/路** 计入
   P9.6 资源预算（原 2% 作废）。2Mbps RTSP 编码在 rtsp 进程内（MPP
   独立 ctx），不占 pipe 预算。
3. **P9.6 阻塞项（2026-12-11 补测确认）：当前单线程架构下两路都无法
   15fps 拉 overlay** —— 定速 15fps 温和拉取 33s 实测：rgb 达成 8.4fps、
   **nir 仅 0.5fps**（err=0，age P99 60-70ms 帧本身新鲜）。根因：
   `uds_server_handle` 在主线程 poll 循环内同步调用，overlay 的 460KB
   memcpy 与 DQBUF burst/RGA/MPP 编码同线程串行，每路请求平均要等一个
   主循环空窗（66-100ms+），nir 主循环常态更忙（CPU 82% vs rgb 56%）
   故更差。**P9.6 前置改动（必做）**：UDS 服务移到独立线程，
   `hwpipe_feed` 产出帧时置条件变量（frame-seq 递增），overlay 处理在
   UDS 线程完成（对 nv12_bo 加互斥：主线程 csc/画框段 持锁，UDS 线程
   memcpy 持锁——锁窗口 ≈ 一次 feed 的 RGA+编码 ≈ 11ms，15fps 双路
   足够）。detector 的 4fps request_frame 同样受益。备选（拒绝）：
   RTSP 降帧——PRD 15fps 硬指标，不接受。
4. 协议落地：op 7 已在生产 pipe 上线（`petrel-pipe.bak-probe3` 为回滚
   备份），detector/ctrl 等旧客户端零感知（向后兼容）。
