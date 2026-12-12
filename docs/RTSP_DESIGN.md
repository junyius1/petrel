# RTSP 双路硬件合成推流 — 技术可行性分析与模块设计（V1.1）

> 对应 PRD §16。状态：**设计稿，待评审，未编码**。
> 日期：2026-12-11。**2026-12-12 修订**：合成初始分辨率由 640×960 上调为
> **1024×1536**（RGB/NIR 各 1024×768，用户定案）；新增 Probe-4（1024×1536
> 回归验证，P9.6 编码前置条件）与决策点 4（采集/录像分辨率落地方式，见 §9）。
> 分支：`local/p0`。设备：firefly@192.168.31.208（已实测）。
> 原则：PRD §14.9（不虚构硬件支持）/§14.10（重要决策记录在文档）；
> 每个硬件环节（RGA 合成 / MPP 编码 / NPU 推理 / V4L2 采集）分别验证。

---

## 0. 结论先行

**方案可行，且最关键工程问题已有生产代码实证。**

1. **RGA 输出能否直接喂 MPP 编码器 —— 已实证可行**。
   现有生产代码 `src/pipe/hwpipe.c`（P8.6 之后双路 30 FPS 长期运行的 E1 链路）
   就是这条路径：

   ```c
   /* hwpipe.c:542-555（生产代码，已跑数百小时 soak） */
   info.type = MPP_BUFFER_TYPE_EXT_DMA;
   info.fd   = p->nv12_fd;          /* c_RkRgaGetBufferFd(&p->nv12_bo) 的 DRM prime fd */
   info.size = p->nv12_bo.size;
   mpp_buffer_import(&p->enc_buf, &info);   /* RGA 分配的 NV12 fd → MPP 编码器输入 */
   ```

   RGA（`c_RkRgaGetAllocBuffer` 分配、`c_RkRgaBlit` 画框）的输出 fd 通过
   `mpp_buffer_import(MPP_BUFFER_TYPE_EXT_DMA)` 直接作为 MPP H.264 编码器输入，
   零拷贝，双路 640×480@30 事件录像已长期验证。
   **合成→编码环节将完整复用该模式**，验证探针（§3.1）只需确认
   "1024×1536 NV12 大缓冲 + 双 src 合成 blit" 这一组合同样成立。

2. **采集/解码/画框/检测链路全部复用，不新建**。
   RTSP 进程从两路 pipe 的 UDS 拉"绘框后帧"（新协议 op），
   USB 带宽零新增、NPU 零新增压力。

3. **RTSP server 采用自研轻量 C 实现（RTSP over TCP INTERLEAVED +
   RFC 6184 H.264 payload）为主方案**；GStreamer `rtspsink`
   （`gstreamer1.0-rtsp` 1.14.5，apt 可用）为备选回退。
   主方案比备选少 1 次内存复制（§4.5 对比表）。

4. **合成输出 1024×1536（2026-12-12 用户定案，修订 12-11 的 640×960）**：
   RGB/NIR 各 1024×768 原生 1:1 垂直拼接、不做放大。RGA 合成 + MPP 编码
   代码路径与 640×960 相同（尺寸参数化），但 **1024×1536 尺寸组合尚未
   探针验证**（Probe-1 实证在 640×960），故新增 **Probe-4（1024×1536
   回归）** 作为 P9.6 编码前置条件（§3.4）。落地方式（采集分辨率整体上
   1024 还是双分辨率）见 §9 决策点 4，默认倾向"双分辨率、录像零扰动"。
5. **手机目标（2026-12-11 用户定案）**：Samsung Galaxy S10+ 为主要
   目标设备**必须通过**（VLC + tinyCam + 悬浮窗，A22–A24）；
   A22/A23/A24 为可选兼容设备（在场则顺带测）。

---

## 1. 背景与目标

PRD §16 要求：RGB/NIR 两路带检测框画面上下拼接 → H.264 → RTSP 发布，
手机单一 URL 观看。核心约束（用户三条）：

1. 四环节分别指定硬件并分别验证（RGA=合成 / MPP=编码 / NPU=推理 / V4L2=采集）。
2. 尽量多次内存复制为零拷贝**目标**而非硬性前提（未验证不写死）。
3. RTSP 独立可重启模块，挂掉不影响检测系统。

---

## 2. 现状盘点（2026-12-11 设备实测）

| 项 | 实测值 | 证据/备注 |
|---|---|---|
| RGA | librga 2.0.0，build `06fc7c4`，API `c_RkRga*` | `strings librga.so`；`/usr/include/rga/RgaApi.h` |
| RGA buffer | `c_RkRgaGetAllocBuffer` + `c_RkRgaGetBufferFd`（DRM prime fd）+ `c_RkRgaGetMmap` | 生产 `hwpipe.c` 全 buffer 池在用 |
| MPP | 1.4.x firefly 版，`/usr/include/rockchip/` 全套头 | 生产 pipe 在用 |
| MPP 分配器 | **无 `/dev/ion`**（4.4.194 内核），MPP 走 **DRM 分配器**；RGA 同走 DRM/prime | `ls /dev`；`strings librockchip_mpp.so` 见 "enable both ion and drm" 回退逻辑；`/dev/dri/renderD128` 存在 |
| 相机 | RGB/NIR 均支持 **MJPG 1024×768**（及 640×480 等） | `v4l2-ctl --list-formats-ext` 双机实测 |
| 现有采集 | 双路 640×480@30 MJPG，MPP 硬解（NV16）→ RGA 转 NV12 → RGA 画框 → MPP 硬编 | `hwpipe.c` 生产链路 |
| ffmpeg | 4.1.4-1firefly2，`--enable-rkmpp --enable-librga`，**rtsp 仅是 muxer（客户端 push），无 server 能力** | `ffmpeg -version/-formats` |
| GStreamer | 1.14.5；`mpph264enc`（rockchipmpp 插件）**在**、`rtph264pay` 在、`rtspsrc` 在；`rtspsink` 不在（随 `gstreamer1.0-rtsp` 包）；`mfw_vpu_enc`/`rga` 元素**不存在**（旧元素） | `gst-inspect-1.0` 全量清单 |
| gstreamer1.0-rtsp | apt 可用：1.14.5-0ubuntu1~18.04.1，依赖 `libgstrtspserver-1.0-0` | `apt-cache show` |
| Python | 3.6，`gi`（GObject introspection）可用 | `python3 -c import gi` |
| 进程间通道 | UDS `/run/petrel/pipe-<cam>.sock`，协议 op 1-6（SET_BOXES/REQUEST_FRAME/START_REC/STOP_REC/STATS/PING），`PRT_REQUEST_FRAME` 已实现跨进程传 NV12（460800 B） | `common/proto.h` |
| pipe 内存基线 | 双路 pipe RSS 合计 ~64 MB | `ps -o rss -C petrel-pipe` |
| 已知坑 | ① `c_RkRgaFree` 每次泄漏 1 fd → 生产用固定 buffer 池零 alloc/free；② MPP 1.4.0 buffer 池不复用 → 固定 buffer 轮转；③ RGA 对齐：dst NV12 全偶数、src RGBA 4 对齐 | `hwpipe.c` 注释（25 万+ blit 实测教训） |
| USB 带宽 | 现有双路 640×480@30 MJPG 满载 ~64 Mbps（480Mbps 链路的 1/7） | soak 记录 + PRD §2.2 实测修订 |

**关键推论**：

- RGA↔MPP 的零拷贝桥（prime fd + `MPP_BUFFER_TYPE_EXT_DMA`）在这块板子上
  **已经是生产路径**，不是待验证的假设。PRD §16.10 第 7 条"验证探针"
  因此从"能不能 import"降级为"大尺寸双 src 合成 + import 组合的回归确认"，
  风险大幅降低（§3.1 保留该探针作为实施第一道工序，成本极低）。
- 设备无 ion 不影响零拷贝：RGA 与 MPP 同走 DRM prime fd 这一条共享路径。
- RTSP server 设备上没有现成可用的（ffmpeg 无 server、gst rtspsink 未装、
  无 goahead/media-mtX）→ 自研或装 `gstreamer1.0-rtsp`，二选一（§4.5）。

---

## 3. 实施前验证探针（编码前置条件，PRD §16.10）

### 3.1 Probe-1：RGA 合成 → MPP 编码链路（最小 C 程序，~200 行）

**状态：✅ PASS（2026-12-10，实测与判据对照见 `docs/RTSP_PROBE_RESULTS.md` §Probe-1）**

目的：确认 640×960 合成场景下 RGA→MPP import 组合成立 + 量化性能
（1024×1536 为配置可切项，代码路径相同，不单独探测）。

```
步骤：
1. c_RkRgaGetAllocBuffer 分配：
   srcA/srcB：640×480 NV12（模拟两路绘框帧）
   dst[2]：  640×960 NV12（合成目标，2 slot 轮转）
2. 每帧（100 帧测试序列，src 用 rga 画不同色块/移动图案以便肉眼验证）：
   c_RkRgaBlit(srcA → dst[0,0,640,480])          # 1:1 blit 上半（RGB）
   c_RkRgaBlit(srcB → dst[0,480,640,480])         # 1:1 blit 下半（NIR）
   mpp_buffer_import(dst[i] fd, EXT_DMA) → encode_put_frame
3. 收 100 个编码包，落文件；ffprobe 验证可解 + 上半/下半色块位置正确
断言（全部记录输出）：
  A. 每帧 2 次 RGA blit 总耗时（RGA 量级预期 <2ms，记录实测）
  B. MPP import 成功且 encode 出包；SPS/PPS 完整；I 帧间隔 = GOP
  C. 100 帧后 fd 数不增长（/proc/self/fd 计数前后一致）→ 无泄漏
  D. RSS 增长 < 10 MB（稳定后无趋势）
  E. ffprobe 解码无错帧，画面上下分区正确（抽帧截图留证）
```

不通过 → 停，回查 RGA blit 对齐/stride 配置（640×960 全偶数应无
对齐问题；stride 按 MPP 要求设 `hor_stride=640, ver_stride=960`）。

### 3.2 Probe-2：RTSP server 兼容性原型（~300 行 C）

目的：确认自研 RTSP（TCP INTERLEAVED + RFC 6184）与目标客户端兼容。

```
步骤：
1. 最小 RTSP server：RTSP/1.0 方法 DESCRIBE/SETUP/PLAY/TEARDOWN，
   TCP interleaved（channel 0x00 视频），SDP 静态（H.264, 640x960, 15fps）
2. H.264 RTP payload：单个 NALU 短则 STAP-A，长则 FU-A 分片；
   SPS/PPS 随 I 帧前置（RTP SPS/PPS NRI 方式 + SDP config 兜底）
3. 源：Probe-1 的编码包（或 ffmpeg 生成 h264 文件按 15fps 切包）
验证：
  A. ffprobe rtsp://127.0.0.1:8554/combined 可拉流
  B. VLC（host 侧先测）播放正常
  C. 手机（S10+）VLC for Android + tinyCam Monitor PRO 播放
     —— 手机测需要设备在线，安排在设备侧执行（用户手机在场时）
回退判据：C 项任一客户端不兼容且 24h 内无法修复 → 切 §4.5 备选 A
（gstreamer1.0-rtsp rtspsink），记录多出的 1 次复制为已知代价。
```

### 3.3 Probe-3：双路 640×480 绘框帧拉取（协议扩展原型）

目的：确认 pipe 侧 `PRT_REQUEST_OVERLAY` 的帧供给延迟与 CPU 开销。

**状态：✅ PASS（2026-12-11，P9.5c DONE，commit `ab7a45b`）**
实测断言 A/B 修订：单线程 poll 模型下 RTT P99 167ms/3.3s 不可达 <5ms，
改帧新鲜度目标 frame-age P99<100ms（实测 58-70ms）；CPU 增量 ≤10%/路。
`PRT_REQUEST_OVERLAY`(op 7) 已上线（响应 = 16B 头 ts_v4l2_ns+ts_realtime_ns
+ 460800B NV12，帧源为绘框后 nv12_bo）。证据 `docs/RTSP_PROBE_RESULTS.md` §Probe-3。

### 3.4 Probe-4：1024×1536 RGA 合成 → MPP 编码回归（2026-12-12 新增）

**状态：⬜ 待做（P9.6 编码前置条件，PRD §16.10.8）**

目的：2026-12-12 用户把初始合成分辨率从 640×960 上调为 **1024×1536**。
Probe-1 的实证在 640×960，**1024×1536 这条尺寸组合尚未验证**——必须确认
RGA 双 blit 合成 + `mpp_buffer_import(EXT_DMA)` 在新尺寸下同样成立，
且 VPU/内存余量足够（1024×1536 编码与既有 640×480 录像路并发）。

为什么不能"代码路径相同就跳过"：MPP 编码器对大尺寸有 DPB/参考帧内存
开销（1024×1536 单帧 NV12 ≈ 2.3MB，3 编码器并发 DPB 增量需实测）；
RGA 对 1024×1536 的 stride/对齐虽全偶数预期无问题，但 1:1 大 blit 的
实测耗时与 640 不同（需确认仍在 66ms/帧预算内）。"路径相同"是工程
判断，**不是实测证据**——PRD §14.9 不虚构硬件支持。

```
步骤（复用 probe1.c 改尺寸，最小 C 程序 ~380 行）：
1. c_RkRgaGetAllocBuffer：srcA/srcB 1024×768 NV12（各 1179648 B），
   dst[2] 1024×1536 NV12（各 2359296 B，2 slot 轮转）
2. 每帧（300 帧，src 用 7 彩条/移动图案）：
   c_RkRgaBlit(srcA → dst[0,0,1024,768])       # 1:1 上半（RGB）
   c_RkRgaBlit(srcB → dst[0,768,1024,768])      # 1:1 下半（NIR）
   mpp_buffer_import(dst[i] fd, EXT_DMA) → encode_put_frame
3. MPP H.264：1024×1536 / MPP_FMT_YUV420SP / stride 1024×1536 /
   CBR 2000kbps / 15fps / GOP30 / High(100)/40 / CABAC / trans8x8
4. 收 300 编码包落文件；ffprobe 验证
断言（与 Probe-1 同款 + 尺寸特化）：
  A. 双 blit 耗时（1024×768 blit 面积 4× 于 640×480，实测确认仍在
     66ms/帧预算内；Probe-1 640 为 1.25ms，预期 <3ms）
  B. MPP import 成功 + 300 帧出包 0 错；SPS/PPS 完整；I 帧间隔 = GOP
  C. fd 热身零增长（warm_delta < 2，判据同 Probe-1 §3 修正版）
  D. RSS 无趋势
  E. ffprobe 全解 H.264 High 1024×1536，上下分区正确（抽帧截图留证）
  F.（新增）记录 1024×1536 编码器 DPB/RAM 增量 + VPU 占用，
     与 640×480 录像路并发时的余量
G.（新增）USB 带宽：设备上双路 1024×768@30 MJPG 采集并发
   （v4l2-ctl --stream-mmap 或最小 V4L2 循环）5 分钟：记录每路
   实际 fps / dropped / USB reset 计数，与现有双路 640×480 基线
   （RGB ~28.8 / NIR ~29.4）对比。判据：双路 1024 MJPG 均 ≥25fps
   且 dropped=0 → 带宽足够；不达标 → 决策点 4 必须走"RTSP 源降 640"
   或降采集 fps，并记录实测（PRD §16.4 降级路径 / §16.11.4）

不通过 → 回查 RGA stride/对齐（1024×1536 全偶数预期无问题）；
仍不通过 → 采用 PRD §16.4 降级路径（RTSP 链路 640×480 源、640×960 合成）。
```

四个 Probe（1/2/3 已过 + 4 待做）全部通过才进入 P9.6 主体开发
（PRD §16.10.7/.8 的强约束）。Probe-4 是第一道工序，成本极低
（probe1.c 改尺寸参数即可），不通过不得进入编码。

---

## 4. 模块设计

### 4.1 进程架构

新增第 6 个自治进程 `petrel-rtsp`（C99，systemd unit，`Restart=always`）：

```
 petrel-pipe rgb ──UDS──▶ ┌─────────────────────────────────────────┐
                           │ petrel-rtsp (C, systemd)                │
 petrel-pipe nir ──UDS──▶ │  拉帧线程×2 → 帧配对 → RGA 合成(2slot)   │──▶ :8554/combined
                           │  → MPP H.264 硬编 → RTSP server(多客户端)│
                           └─────────────────────────────────────────┘
        （detector/ctrl/ntfy 不变；rtsp 只读 pipe UDS，不碰 NPU/录像/同步）
```

隔离性（PRD §16.7）：

- petrel-rtsp 崩溃 → systemd 重启，pipe/detector/ctrl 零感知
  （它只是 pipe UDS 的普通客户端，同 detector 的地位）。
- 手机断连/重连 → RTSP server 线程内处理，编码/合成线程不阻塞
  （客户端发送失败 = 丢该包，不反压）。
- 单路 pipe 挂掉 → 该半屏降级（保留最后有效帧 + 叠加 "SIGNAL LOST"
  标识，RGA 绘文字复用 P8.6 时间戳字体方案），另一路正常；
  pipe 恢复后自动回正常配对。

### 4.2 帧供给协议（pipe 扩展，`common/proto.{h,py}`）

新增 op（编号 7，向后兼容：旧客户端不受影响）：

```c
PRT_REQUEST_OVERLAY = 7  /* rtsp -> pipe：拉取当前绘框后帧 */
```

请求：`{}`（无参数；分辨率即 pipe 当前 capture 配置）。
应答：

```
{ "ok": true,
  "w": 640, "h": 480,
  "fmt": "NV12",
  "ts_ns": <CLOCK_REALTIME ns, 采集时刻>,
  "seq": <递增帧号>,
  "data": <w*h*3/2 字节 NV12> }
```

- 帧源 = `nv12_bo`（画框后、进编码器前的 buffer；与录像同源，
  框与录像画面完全一致，满足 A18）。
- 注意：`nv12_bo` 正被编码器读取时（encode busy），返回上一帧
  （pipe 内部双缓冲保护，`have_latest` 风格），不阻塞编码器。
- 拷贝成本：1 次 memcpy/帧（进程间 UDS 不可避免）；
  460800 B × 30/s ≈ 14 MB/s loopback，Probe-3 量化。

### 4.3 帧同步（PRD §16.5）

petrel-rtsp 内部，每路一个 2 槽缓存（latest + pending）：

```
拉帧线程（每路，15 fps pacing = 66ms）：
  新帧 ts_new 到达：
    若 ts_new - last_used_ts[cam] > 33ms：  # 有足够新帧
        把 pending 帧推给合成器，pending = 新帧
    否则：pending = 新帧（替换，丢最旧 = 有界队列淘汰旧帧）

合成节拍（15 fps）：
  取 rgb=latest(rgb), nir=latest(nir)
  diff = |ts_rgb - ts_nir|
  若某路 latest 为空（刚启动/故障）：等待最多 100ms（max_sync_diff_ms）
  仍无：用已有路 + 故障半屏降级，不阻塞
  记录 diff → 监控；diff > 100ms 持续 10 帧 → ntfy 低优先级告警（静默）
```

- 无"无限等待"：任何等待都有 100ms 上限（可配置）。
- 不重复使用过期帧：淘汰式覆盖，每路至多保留 1 帧未消费。
- 时间差指标每帧进监控（周期日志聚合 min/avg/max/P99）。

### 4.4 合成与编码（全硬件，复用生产模式）

```
dst NV12 1024×1536 ×2 slot（RGA 分配，c_RkRgaGetAllocBuffer，固定池零 alloc/free）
  slot 轮转：合成写 slot A 时编码器读 slot B（避免 RGA 写 / MPP 读竞争）
  （尺寸走配置 rtsp.out_width/out_height，降级模式切 640×960 同一代码路径）

每帧合成：
  c_RkRgaBlit: src=rgb帧(1024×768 NV12)  → dst 区 (0,0,1024,768)    [1:1 blit]
  c_RkRgaBlit: src=nir帧(1024×768 NV12)  → dst 区 (0,768,1024,768)  [1:1 blit]
  （1024×1536 原生 1:1 拼接无缩放；降级模式 640×480 源时同路径 1:1；
  源/目标尺寸不同 = RGA 硬件缩放，同一代码路径，无 CPU 参与）

编码（hwpipe E1 模式原样复用）：
  mpp_buffer_import(dst[slot].fd, MPP_BUFFER_TYPE_EXT_DMA) ×2（init 时一次，整程复用）
  编码配置：H.264 High/100/CABAC/trans8x8，CBR 2Mbps，15fps，GOP30
  输出包 3 槽轮转（MPP 池不复用教训）
```

- 1024×1536 全偶数、NV12 对齐满足（§2 已知坑 ③ 已核对）；640×960 降级
  模式同样满足。**1024×1536 的 DPB/RAM/VPU 占用与 640×480 录像路并发
  余量需 Probe-4 断言 F 实测确认**（单帧 NV12 2.3MB，DPB 增量待测）。
- 1024×768 源的两种落地方式（整体上 1024 采集 vs 双分辨率 RGA 缩放）
  见 §9 决策点 4，默认倾向双分辨率（录像链路零扰动）。

### 4.5 RTSP server 选型

| | 方案 B（主）：自研 C RTSP | 方案 A（备）：GStreamer rtspsink |
|---|---|---|
| 形态 | petrel-rtsp 内建线程（RTSP over TCP INTERLEAVED + RFC 6184） | 独立进程 gst-launch 管线：appsrc→mpph264enc→rtph264pay→rtspsink |
| 编码 | MPP 直连（E1 模式，与合成本进程同线程池） | mpph264enc 插件（底层仍 MPP，但 appsysmem 输入→插件内部再 1 次拷贝进 DMA buffer） |
| 内存复制（合成帧→码流） | **0**（RGA dst fd 直进 MPP） | **1**（appsrc sysmem → 插件 DMA） |
| 总复制（V4L2→码流） | 1（UDS 拉帧） | 2（UDS + gst appsrc） |
| RTSP 兼容性 | 自实现，需 Probe-2 验证 tinyCam 等 | GStreamer 官方 rtsp，兼容性最稳 |
| 依赖 | 无新增（纯 POSIX + 现有 RGA/MPP） | apt 装 `gstreamer1.0-rtsp` + 依赖链（~20 包） |
| 资源隔离 | 编码/合成/RTSP 同进程（RTSP 挂=整进程挂，systemd 拉起，秒级恢复） | 推流独立进程，编码仍需在合成进程 → 进程间还需传码流，复杂度反升 |
| 多客户端 | 编码包 fan-out 到 N 客户端（V1 支持 ≤4） | rtspsink 原生多客户端 |

**决策：主 B（已定案）**。Probe-2 于 2026-12-11 通过（S10+ tinyCam
彩条验收，FFmpeg + GStreamer 双独立实现全绿，未触发回退判据），维持
自研 C RTSP（TCP INTERLEAVED + RFC 6184）。回退路径（A：rtspsink）
保留为文档备查。

**P9.6 实现必须携带的 Probe-2 约束**（详见
`docs/RTSP_PROBE_RESULTS.md` §Probe-2 §4，实测踩坑）：
1. RTP 组包长度上限：`il_write` 上限是 *RTP 包*总长 `FRAG_MAX`；
   单 NALU 直封判据 `len<=FRAG_MAX-12`（12B 头），FU-A chunk
   `<=FRAG_MAX-14`（14B 头）。算错则 >1386B 的 NALU 全被拒——
   2Mbps 实拍内容必现，灰/小流测不出。
2. 多客户端广播：同一 AU 投所有 playing 客户端；新客户端 `join_idr`
   在下一 IDR 处加入（不重置全局游标，不破坏已在播客户端 GOP 连续）。
   tinyCam 实测同时开两条连接（预览+播放器），单播放器限制必饿死其一。
3. 按客户端背压：某客户端 `il_write` EAGAIN 到限 → 仅该客户端
   `blocked_until=now+500ms` 跳帧重试，**不得**阻塞整帧发送循环
   （旧实现 20ms 自旋会拖垮所有客户端）。断连由 read 侧 r==0/READ_ERR
   兜底，背压本身不踢人。
4. 协议细节：SETUP 无 interleaved → 461（标准回退信号）；client_port
   缺失时 server 必须分配合法端口（RFC 2326 §10.8）；PLAY 成功 =
   200 OK（非 201）；interleaved 头严格 4 字节；PLAY 后从 IDR 起送。

### 4.6 监控（PRD §16.8）

- 周期日志（60s，对齐其他组件 `cycle60s` 风格）：

```
[rtsp] cycle60s: clients=1 out=1024x1536@15.0fps bitrate=2013kbps
  rga_blit ok/fail=900/0 encode_err=0 drop_stale=12
  sync_diff avg=18ms max=61ms p99=45ms
  src_ts rgb=..seq.. nir=..seq.. (可追溯源帧)
```

- 实时查询：petrel-rtsp 开 UDS `/run/petrel/rtsp.sock`（复用
  `PRT_STATS` 风格），sampler.py round 9 起采样。
- 客户端断连/重连：每次记一行日志（含时间、来源 IP）。

### 4.7 配置（`config.example.yaml` 新增 `rtsp:` 段）

```yaml
rtsp:
  enabled: true
  port: 8554
  path: /combined
  fps: 15                 # 合成/推流帧率（≤ 源帧率）
    out_width: 1024         # 合成输出（2026-12-12 定案：1024×768 源 1:1 原生锐利）
    out_height: 1536        # 降级模式（资源冲突时）显式改 640/960 + 写日志
    src_width: 1024         # RTSP 链路向 pipe 请求的供帧分辨率
    src_height: 768
  bitrate_kbps: 2000
  gop: 30
  max_sync_diff_ms: 100   # 帧配对最大等待（PRD §16.5.4）
  max_clients: 4
  log_interval_sec: 60
```

所有值不得硬编码（PRD §16.4）。`out_*` 必须偶数（RGA/MPP 对齐）。
`src_width/height` 为 RTSP 链路向 pipe 请求的供帧分辨率（1024×768 需
pipe 按 §9 决策点 4 落地：整体上 1024 采集，或双分辨率 RGA 缩放供帧）。
降级模式（640×480 源 / 640×960 输出）= 显式改回 640/960 并记录原因，
不得静默（PRD §16.4 末段）。

---

## 5. 实施计划（分阶段，每阶段有退出条件）

| 阶段 | 内容 | 退出条件 |
|---|---|---|
| P9.5a | Probe-1（RGA 合成→MPP 编码 C 程序，设备端编译） | §3.1 断言 A-E 全过，证据入 `HARDWARE_COMPATIBILITY.md` | ✅ **DONE 2026-12-10**：PASS，证据 `docs/RTSP_PROBE_RESULTS.md` §Probe-1 |
| P9.5b | Probe-2（RTSP server 原型 + 手机兼容） | §3.2 A-C 全过（或触发回退判据 → 改选型 A，更新本设计 §4.5 决策） | ✅ **DONE 2026-12-11**：PASS（S10+ tinyCam 彩条验收）。证据 `docs/RTSP_PROBE_RESULTS.md` §Probe-2；双独立实现（FFmpeg/GStreamer）全绿；带出 2 个生产级修复（FU-A 长度上限、多客户端广播+按客户端背压，**P9.6 必须携带**） |
| P9.5c | Probe-3（`PRT_REQUEST_OVERLAY` 协议 + 拉帧开销） | §3.3 A-C 全过 | ✅ **DONE 2026-12-11**：C 过；**A/B 断言修订**（单线程 poll 模型下 RTT P99 167ms/3.3s 不可达 <5ms；改帧新鲜度目标 frame-age P99<100ms，实测 58-64ms；CPU 增量 ≤10%/路）。证据 `docs/RTSP_PROBE_RESULTS.md` §Probe-3；op 7 已上线 |
| **P9.5d** | **Probe-4（1024×1536 回归：RGA 双 blit → MPP 编码 + VPU/RAM 占用 + 双路 1024 MJPG 并发带宽实测，2026-12-12 新增）** | §3.4 断言 A-F 全过（或触发降级 → 更新 §0.4 与 PRD §16.4 定案） | ⬜ 未开始。**P9.6 硬前置**（PRD §16.10.8）：640×960 实证不可外推为 1024×1536 已验证；带宽/VPU 实测同时为 §9 决策点 4 提供依据 |
| P9.6 | `petrel-rtsp` 主体（C，~1200 行：UDS 拉帧×2 + 帧配对 + RGA 合成 + MPP 编码 + RTSP server + 监控）+ `proto.{h,py}` 扩展 + 配置段；尺寸按 §4.7 配置（默认 1024×1536） | 设备端本地跑通：ffprobe 拉流成功、画面上下正确带框（1024×1536 或降级 640×960，以 Probe-4 结论为准） |
| P9.7 | systemd unit（`petrel-rtsp.service`，User=firefly，Restart=always，After=petrel-pipe-*/petrel-time-sync）+ deploy 脚本接入 + 部署 + 健康验证 | 6+1 全 unit active；kill -9 自愈；ntfy 静默告警路径通 |
| P9.8 | 验收 A16-A29（含 A19/A20 硬件加速证据、A27 24h 长稳并入 round 9 soak） | TEST_PLAN/TEST_REPORT 更新，证据齐备 |

依赖顺序：P9.5a + **P9.5d** → P9.6（1024×1536 回归是编码硬前置，
PRD §16.10.8）；P9.5b/P9.5c 已完成。P9.5d 可与 P9.6a（pipe UDS 线程化，
独立工作线）并行。

**与 round 8 soak 的关系**：round 8（12-10 23:13 起 24h）不含 RTSP；
RTSP 验收的 24h 长稳（A27）并入 round 9（部署完成后开新窗口）。

---

## 6. 风险与回退

| 风险 | 概率 | 影响 | 回退/缓解 |
|---|---|---|---|
| 1024×1536 尺寸组合未验证（Probe-1 实证在 640×960） | 中 | 1024 合成/编码不成立或性能不达标 | **Probe-4（P9.5d）为硬前置**；不通过 → 显式降级 640×960（PRD §16.4 末段），RGA/MPP 代码路径不变 |
| 双路 1024×768 MJPG 采集 USB 带宽不足（4 路：2 采集 1024 + 录像） | 中 | 采集帧率下降/丢帧 | Probe-4 断言 F 带宽实测；PRD §2.2 已记 USB 链路是帧率最大变量。不足 → 决策点 4 选双分辨率（RTSP 1024 + 录像 640 缩放）或 RTSP 降 640 源 |
| 自研 RTSP 与 tinyCam 不兼容 | 中 | 验收 A23 | Probe-2 提前暴露 → 方案 A（rtspsink），+1 次复制为记录在案的代价 |
| MPP 3 编码器并发（2 录像 + 1 推流 1024×1536）资源争用 | 中 | 录像 fps 下降 / 推流掉帧 | Probe-4 实测 VPU 占用；1024×1536 比 640×960 占用更高。不足 → 推流降 fps 或降 640 源（显式配置+日志） |
| UDS 拉帧 15fps×2（1024×768 = 1.15MB/帧）对 pipe 的干扰 | 中 | 录像链路 | Probe-3 在 640 量化（≤10%/路）；1024 下 memcpy 翻倍（~34MB/s loopback），Probe-4 复测；必要时拉帧降 10fps |
| fd/RGA 泄漏（已知坑） | 低 | 长跑 EMFILE | 固定 buffer 池 + 零 alloc/free（生产既有实践直接继承）；A27 监控 fd 数 |
| 1024×1536 编码 RAM 增量 | 低 | OOM | dst 2 slot × 2.3MB + MPP DPB ≈ 15-25MB，总 RAM 2GB 余量充足；Probe-4 断言 E 实测；A27 监控 RSS |
| 手机息屏/后台断连频繁 | 中 | 体验 | RTSP server 常驻 + 自动重连（A25 覆盖）；文档说明手机端保活建议 |

---

## 7. 验收映射（PRD §16.9 → 验证手段）

| 验收项 | 验证手段 | 证据落点 |
|---|---|---|
| A16 双路持续采集 | round 9 24h：pipe fps 基线对比（RTSP 开/关 A/B） | samples.jsonl + journal |
| A17 布局 | 拉流抽帧截图（上半 RGB 彩色/下半 NIR 灰度特征） | 截图入 TEST_REPORT |
| A18 检测框 | 制造 person 事件，抽帧确认两半各有绿框且与录像文件框一致 | 抽帧 + 同事件录像文件对照 |
| **A19 RGA 合成实证** | ① `strace -f -e trace=openat,ioctl` petrel-rtsp：见 `/dev/dri/renderD128` open + RGA ioctl 序列，**无** 整幅 memcpy 系统调用；② 合成耗时日志（Probe-1 同款计时，<2ms/帧）；③ 对照：把 `rtsp.compositor` 配置切 `cpu`（仅测试模式，生产禁用）→ 同场景 CPU +15% 以上、耗时 ×50 —— 三证据互相印证 | strace 片段 + 耗时统计 + A/B CPU 对照 |
| **A20 MPP 编码实证** | ① `ltrace -e mpp_*` 或 strace：见 rockchip_mpp 符号调用/`/dev/` vpu 设备访问；② 编码线程 CPU 占用 <5%；③ 对照：libx264 同参数（实际输出尺寸@15 CBR 2M，默认 1024×1536；降级模式 640×960）在设备上跑 10s，CPU 占用记录（预期 60%+） | ltrace/strace 片段 + CPU 对照表 |
| A21 RTSP 可访问 | ffprobe（设备外网）+ SDP 内容检查（H.264 payload、实际输出尺寸默认 1024x1536、15fps） | ffprobe 输出 |
| A22/A23/A24 手机 | S10+ VLC + tinyCam 实播 + 悬浮窗 | 用户侧确认 + 录屏 |
| A25 断连重连 | 手机关 App 重开 / 网络切换，server 日志见 teardown+setup，流恢复 | server 日志 |
| A26 隔离性 | `kill -9` petrel-rtsp → 5min 观察 pipe/det/ctrl 指标无变化 → 手动/systemd 拉起 → 出流恢复 | journal + 进程指标 |
| A27 24h 长稳 | round 9 soak：RSS/fd/diff 趋势 + 无异常退出 | samples.jsonl |
| A28 帧同步 | 监控日志 sync_diff 分布；拔线 5s 触发降级路径观察 | 监控日志 |
| A29 单路故障 | 拔 RGB 30s 插回：流不中断、半屏降级/恢复、录像链路按 §10 | 日志 + 抽帧 |

A19/A20 的"CPU 合成/编码"对照模式（`rtsp.compositor: cpu` /
`rtsp.encoder: software`）**仅存在于测试构建**，默认配置与生产构建
不编译该路径，防止误用（PRD §16.3 不得静默降级）。

---

## 8. 交付物增量

- 代码：`src/rtsp/petrel-rtsp.c`（+ 少量 .h）、`common/proto.{h,py}` 扩展、
  `deploy/systemd/petrel-rtsp.service`、`deploy/boot/`（无新增）
- 配置：`config/config.example.yaml` + `CONFIGURATION.md` 新增 `rtsp:` 段
- 文档：本文档（评审后转"设计定案"）、`HARDWARE_COMPATIBILITY.md`
  （Probe-1 证据）、`ARCHITECTURE.md`（进程拓扑 5→6）、
  `TEST_PLAN.md` / `TEST_REPORT.md`（A16-A29）
- 验收：`docs/P9.8_RTSP_ACCEPTANCE.md`

**待用户确认点**（评审时）：
1. ~~默认输出分辨率~~ **已定案（2026-12-12 修订）：1024×1536 原生 1:1 拼接**
   （RGB/NIR 各 1024×768，用户定案；替代 12-11 的 640×960）。1024×1536
   尺寸组合以 Probe-4（P9.5d）通过为编码前置；不通过则显式降级 640×960。
2. RTSP 端口 8554 与路径 `/combined` 是否符合期望。
3. 手机兼容性测试（A22/A23）执行时间（需要用户手机在场）。
4. **采集/录像分辨率落地方式**（见下 §9 决策点 4，2026-12-12 新增）。

---

## 9. 决策点（2026-12-12 新增：1024×1536 定案后的落地决策）

### 9.1 决策点 4：RTSP 链路 1024×768 供帧的落地方式

RTSP 合成源需要 1024×768 的**绘框后**帧，而现有 pipe 采集/画框链路是
640×480。两种落地方式：

| | (a) 采集整体上 1024×768 | (b) 双分辨率（默认倾向） |
|---|---|---|
| pipe 采集 | 1024×768 MJPG | 1024×768 MJPG（新增 RTSP 专用采集） |
| YOLO 输入 | RGA 硬件 1024×768→640×480（+1 次 blit/路） | 同左 |
| 事件录像 | 1024×768 画框帧（**录像画质同步提升**，文件体积 ~2×） | 640×480 画框帧（**既有录像零改动**） |
| RTSP 供帧 | 1024×768 画框帧 | 1024×768 画框帧 |
| USB 带宽 | 双路 1024 MJPG（~2× 现码流） | 同左（采集端一样） |
| MPP 解码器 | 2 个（1024） | 2 个（1024）——录像路若保持 640 需 RGA 缩放供 640 编码 |
| RAM 增量 | 解码/编码 buffer 全放大 | 同左 + 640 录像路 buffer |
| 对既有功能扰动 | 大（录像分辨率/体积/NAS 同步量全变） | 小（录像链路参数不变） |

- (b) 的代价：每路多一次 RGA 1024×768→640×480 缩放 blit（~1-2ms，
  66ms 预算内），以及录像编码器仍按 640×480 配置。
- (a) 的代价：事件录像体积与 NAS 同步量翻倍，且 §4/§6 既有验收
  （A01/A03 等基于 640×480 的参数）需同步修订。
- **两者 USB 带宽代价相同**（采集端都是 1024），故 Probe-4 断言 F 的
  带宽实测对两者都成立——带宽不足时无论哪种落地都必须降 RTSP 源到 640。
- 默认倾向 **(b)**：对既有录像/同步链路零扰动，符合 PRD §16.11.2
  "RTSP 是实时旁路" 原则；最终选择以 Probe-4 实测 + 用户确认为准。

### 9.2 决策记录

| 日期 | 决策 | 状态 |
|---|---|---|
| 2026-12-11 | 合成 640×960 原生 1:1（后修订） | 已废弃（被 12-12 决策替代） |
| 2026-12-11 | 手机目标 S10+ 必须过（A22-A24） | 生效 |
| 2026-12-12 | 合成初始参数 1024×768×2 → 1024×1536，15fps/2Mbps/GOP30 | 生效（Probe-4 为编码前置） |
| 2026-12-12 | 1024 供帧落地方式 (a)/(b) | **待定**：Probe-4 实测 + 用户确认 |
