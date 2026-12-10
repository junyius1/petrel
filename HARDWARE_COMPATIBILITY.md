# HARDWARE_COMPATIBILITY.md — RK3399Pro 硬件调查报告

**阶段：** 第二阶段（硬件调查）+ 2026-12-05 第三/四轮 RGA/MPP 硬件画框 & 零拷贝编码实测（§13 / §14）
**目标设备：** Firefly RK3399Pro AIO（`192.168.31.208`，SSH user `firefly`）
**调查方式：** 全部通过 SSH 远程执行；以只读命令为主，辅以多组短时非破坏性实测（采集/画框/编码测试仅写 `/tmp`，测后已清理；未安装/卸载任何包，未改动系统组件）
**调查日期：** 2026-08-20（设备 uptime 16h+）；2026-12-05 追加 RGA/MPP 探针实测（第三轮 §13 + 第四轮 §14）
**探测脚本：** `scripts/hwprobe/`（probe_broad / probe_deep / probe_cam_dual / probe_poc_drawbox / probe_poc2 / probe_poc3，可重复执行）；**第四轮 RGA/MPP 全链路专项见 `scripts/hwtest/`（rga_box_edges.c / mpp_enc_drm_probe.c / mpp_enc_zerocopy_probe.c / hwpipe_probe.c / rga_csc_probe.c，可重复执行）**

> **⚠️ 2026-12-05 第四轮重大更正（覆盖第三轮 §13 与 TL;DR 旧结论）：**
> 第三轮曾判定「VPU/MPP H.264 硬编不可用」「RGA 不能画真色框 / RGA fd 不能零拷贝进 MPP」。
> **这些结论全部错误，是探针自身 bug 导致，不是硬件问题。** 经对照官方 `/usr/bin/mpi_enc_test`
> 与 rockchip-linux/mpp v1.4.0 源码逐行修正探针后，本轮**在设备上实证**：
> - **VPU/MPP H.264 硬件编码可用**（1024×768 High profile，~93fps，有效码流，ffprobe 通过）；
> - **RGA 可在 1024×768 NV12 上画真红框**（RGBA→NV12 blit 逐字节直通写 NV12，非 color fill）；
> - **RGA 输出 DMA fd 可零拷贝导入 MPP 编码器**（`mpp_buffer_import(EXT_DMA)`，无整帧 CPU 拷贝），
>   E1 零拷贝与 E2 拷贝两条路输出**逐字节一致**。
> - 因此**完整生产硬件管线已跑通**：MJPEG 硬解 → RGA NV16→NV12 → RGA 红框 → MPP H.264 硬编（§14）。
> 详见 §14；下方 TL;DR 的 C2 / C5 与 §3.2 / §3.3 / §3.4 / §13 均已按本轮更正标注。

---

## 0. 结论摘要（TL;DR）

| # | 结论 | 证据 |
|---|---|---|
| C1 | **NPU 在当前系统上完全不可用**：设备树无 NPU 节点、无驱动、无 /lib/modules（无法加载任何内核模块）、无 RKNN 运行时 | §3.1 |
| C2 | **~~VPU 硬件编码器不可用~~（已更正，2026-12-05 第四轮）：VPU/MPP H.264 硬件编码可用**。旧结论根因是探针误用 `MPP_BUFFER_TYPE_NORMAL` 堆缓冲 + 漏 `encode_get_packet(ctx,&packet)` 取包 + 未设 `MPP_SET_OUTPUT_TIMEOUT`；对照官方 `mpi_enc_test`/mpp v1.4.0 源码修正后实测 1024×768 High profile 出有效码流（~93fps，ffprobe 通过）。旧 ffmpeg `h264_rkmpp` 失败仍是 ffmpeg↔vcodec 不匹配（与 MPP 无关），但**生产可直接用 MPP C API 硬编** | ~~§3.2~~ → **§14.2 / §14.5** |
| C3 | **CPU 软件编码完全够用**：双路 1024×768@30fps + drawbox 画框 + drawtext 文字 + libx264 同时运行，6 核 CPU 总占用 ~41%，温度 42.8°C，内存富余 | §5 |
| C4 | **双路摄像头 1024×768 MJPG@30 并发实测通过**：纯采集 40s 各 1200/1200 帧零丢帧；全链路 30s 各 ~900/900 帧 | §4 |
| C5 | **~~RGA 不能承担全帧画框 / RGA→MPP 零拷贝不通~~（已更正，2026-12-05 第四轮）：RGA 全帧 1024×768 真红框 + RGA fd 零拷贝进 MPP 均可用**。旧结论有三处误判：(a) 用 `c_RkRgaColorFill` 画 NV12 只能出灰/青（Y=绿、U=V=128），误以为"画不出真色"——正解是 **RGBA→NV12 blit（本板逐字节直通写 NV12，非 CSC）**；(b) 误信第三轮"全分辨率 fill 挂死内核"——本轮 `mmuFlag=1` 的 **NV16→NV12 blit 与 4 段框 blit 在 1024×768 稳定工作**（挂死只发生在旧 color-fill bounce 路径）；(c) 误判 RGA fd 无法进 MPP——**`mpp_buffer_import(MPP_BUFFER_TYPE_EXT_DMA, rga_fd)` 成功且 VPU 直接 DMA 该 fd**（`mpp_buffer_get_ptr` 返回 NULL 可接受，编码器只用 fd） | ~~§3.3/§13~~ → **§14.3 / §14.4** |
| C6 | **内核无 cifs、无 /lib/modules** → 无法 `mount -t cifs`；但 **libsmbclient 4.7.6 已装**，用户态 `smbclient`/pysmb 路线可行；NAS 445 端口可达 | §7 |
| C7 | 设备当前跑 **WiFi（wlan0）**，eth0 存在但无网线（NO-CARRIER）；NAS 在另一子网经路由器可达，ping 4.5–91ms | §6 |
| C8 | 本地存储 = eMMC `/userdata`（overlayroot），**剩余 9.6G**，写速 48MB/s——对 2Mbps 事件录像裕量极大 | §5.3 |
| C9 | Python 3.6.9 系统自带，**无 pip/numpy/cv2**；网络可达 PyPI/GitHub，P2 需先引导 pip 并验证 aarch64/cp36 轮子可用性 | §8 |
| C10 | apt 源（aliyun bionic）已失效，需改指 archive.ubuntu.com 才能安装 `smbclient` 等包 | §7.2 |

**对 PRD 的最大影响：A04（"YOLO 在 RK3399Pro NPU 上实际运行"）在当前系统镜像上不可达成。** 需要用户决策：改走 CPU 推理（推荐，见 §9 方案 C），或重刷带 NPU 驱动的系统镜像（高风险，见 §9 方案 B）。

---

## 1. 系统环境

| 项 | 实测值 | 证据命令 |
|---|---|---|
| 发行版 | Ubuntu 18.04.5 LTS (bionic)，aarch64 | `/etc/os-release` |
| 内核 | **4.4.194**，2021-08-10 编译（vendor 定制） | `uname -a` |
| 板卡 | `rockchip,rk3399pro-firefly-aioc`（Rockchip RK3399Pro Firefly AIO） | `/proc/device-tree/compatible`、`/sys/firmware/devicetree/base/name` |
| CPU | 6 核 big.LITTLE：4×A53（max 1.416GHz）+ 2×A72（max 1.8GHz） | `/proc/cpuinfo`、`/sys/devices/system/cpu/cpu*/cpufreq/cpuinfo_max_freq` |
| 内存 | 1938468 kB（~1.9GB），**无 swap**，当前可用 ~1.5GB | `/proc/meminfo` |
| /dev/shm | 947M tmpfs（足够放 Shinobi 式内存流缓冲） | `df -h /dev/shm` |
| 启动参数 | `overlayroot=device:dev=PARTLABEL=userdata ... root=PARTLABEL=rootfs`（root 只读 + userdata 作 overlay upper，**写入持久**） | `/proc/cmdline` |
| 温度（静置） | soc 40.6°C / gpu 39.4°C | `/sys/class/thermal/thermal_zone*` |
| GPU | Mali G51（`ff9a0000.gpu`，DRM `renderD128` 存在，devfreq 在管） | `ls /sys/class/graphics`、`/dev/dri` |

**设备当前状态提示**：`/userdata` 下存在一个人脸考勤类产品的完整环境（`webApp/`（libenrollCabinet、libdeviceDll 等）、`uiApp/`、`cdcDllTestApp/`、`tankDemo/`），`/root-ro` 有产品 dat 文件。设备处于"他人产品运行中"状态，**任何系统级变更都可能破坏现有环境**（与 PRD"不要一开始就升级驱动或替换系统组件"一致，本文 §9 给出分险分级方案）。

## 2. 存储

| 分区 | 大小 | 已用 | 可用 | 挂载 |
|---|---|---|---|---|
| mmcblk1p7 (ext4) | 1.9G | 1.8G | 0 | `/root-ro`（只读根） |
| mmcblk1p8 (ext4) | 12.5G | 2.7G | **9.6G** | `/userdata` → overlay 为 `/` |

- 顺序写实测（dd 64MB → /tmp，即 overlay）：**48.1 MB/s**
- 双路 2Mbps H.264 事件录像合计 ≈ 0.5 MB/s，9.6G ≈ **6.6 天满负荷连续录像**；事件制录像远低于此。仍需按 PRD §10 做低空间监控。
- 无 SD 卡槽数据盘、无外置磁盘。**本地缓冲容量受限于 9.6G**——NAS 长期不可用 + 高事件率时是真实风险点（P5/P6 必须处理）。

## 3. 关键硬件能力判定

### 3.1 NPU —— **不可用（当前镜像）**，证据链完整

1. 设备树全节点扫描：无任何 `npu` / `rkai` / `rockchip,ai` 兼容字符串，无 `ff570000.npu`（RK3399Pro NPU 控制器地址）节点 → 内核根本不会初始化 NPU；
2. `/sys/class/rknpu`、`/sys/class/rknpu2` 不存在；`/dev/rknpu*` 不存在；
3. **`/lib/modules/` 目录整体不存在**（`/boot/` 也是空的）→ `modprobe rknpu2` 返回 `FATAL: Module not found`，**没有任何路径可以事后加载内核模块**；
4. 全盘搜索无 `librknnrt.so` / `rknn_api.so` / rknn 任何产物；无 `rknnlite` Python 包。

**判定**：当前 4.4.194 内核 + 该设备树组合下，RK3399Pro 的 NPU（RK1808, 1TOPS）**无法启用**。这不是"缺个 .so"的问题——驱动不在内核里且模块目录不存在，只有**更换内核/系统镜像**才能改变。
（RK3399Pro 官方后续镜像（4.19/5.10 内核）带 rknpu2 驱动 + RKNN Toolkit 1.x 支持，该路径**尚未确认**可行细节，见 §9 方案 B。）

### 3.2 VPU 硬件编码 —— ~~当前 ffmpeg 下不可用~~ → **MPP C API 硬编可用（2026-12-05 第四轮更正，见 §14.2/§14.5）**

> **⚠️ 本节旧结论"MPP 用户态库 ↔ 内核 vcodec 不匹配、VPU 硬编不可用"是错的**，根因是第三轮探针
> `mpp_enc_probe.c` 的三处自身 bug（非硬件）：① 误用 `MPP_BUFFER_TYPE_NORMAL`（CPU 堆，VPU 无法 DMA）；
> ② `encode_get_packet(ctx, packet)` 漏了 `&`（应传 `MppPacket*`，否则永不返回/0 包）；
> ③ 未设 `MPP_SET_OUTPUT_TIMEOUT=MPP_POLL_BLOCK`。对照官方 `mpi_enc_test`/mpp v1.4.0 源码修正后
> **实测硬编成功**。仅"老 ffmpeg 的 `h264_rkmpp` 滤镜路径"仍因 ffmpeg↔vcodec 不匹配失败（与 MPP 无关）。
> 完整证据与可用配置见 **§14.2、§14.5**。

- 系统 ffmpeg：`4.1.4-1firefly2`（2019 年 firefly 定制构建；启动时打印 `Rga built version:06fc7c4`）。
- 编码器清单中有 `h264_rkmpp`，但**实际编码全部失败**，测试了 3 种输入路径：

| 输入 | 滤镜链 | 结果 |
|---|---|---|
| lavfi testsrc | `format=nv12` | `Failed to inject frame into filter network: Function not implemented`，输出 0 字节 |
| v4l2 MJPG 采集 | `format=yuv420p,format=nv12` | 同上 |
| v4l2 MJPG 采集 | `scale=...,format=nv12` | 同上 |

  合成源也失败 → 排除采集侧问题，是 **ffmpeg rkmpp 编码器 ↔ 内核 vcodec 驱动 API 不匹配**（dmesg 出现 `rk_vcodec: vpu_service_ioctl:2138: error: unknown vpu service ioctl cmd`，即内核里有 rk_vcodec 驱动但老 ffmpeg 的调用方式不被接受）。
- `h264_v4l2m2m` 编码器打开失败（无可用 m2m 设备节点）。
- `hevc_rkmpp` **只有解码器**，无 HEVC 编码器。
- MPP 用户态库存在（`librockchip_mpp.so.1`，firefly build `3fedc6cd` 2020-10-23、gstreamer `libgstrockchipmpp`）→ 2026-12-05 已直连 MPP C API 独立验证（`scripts/hwprobe/rga_poc/mpp_enc_probe.c`）：**同样失败**，`mpp_enc_hal_start failed return -1` + `VPU_IOC_SET_REG ioctl failed ret -1 errno 14 (EADDRNOTAVAIL)`，0 包输出——结论从"仅 ffmpeg 问题"升级为 **MPP 用户态库 ↔ 内核 vcodec 驱动版本不匹配**（完整证据链见 §13.4）。

**判定（第四轮更正）**：编码侧**生产改用 MPP C API 硬编**（`librockchip_mpp`，实测可用，§14.2/§14.5）；
**不依赖老 ffmpeg 的 `h264_rkmpp`**。libx264 软编仍可作为兜底/对照（§5 实测裕量充足）。
（以下为旧 ffmpeg 侧失败记录，保留作历史证据，但其"MPP 也不可用"推论作废。）

### 3.3 RGA / GPU —— ~~只能画小框，不能承担生产画框~~ → **全帧真色框可用（2026-12-05 第四轮更正，见 §14.3）**

> **⚠️ 本节旧结论有四处误判，第四轮全部推翻：**
> 1. **真色画框的正解不是 `c_RkRgaColorFill`**。本板 librga 2.0.0 的 color-fill 对 NV12 目标只把输入色的
>    绿通道写进 Y、U=V=128 固定（不做 RGB→YUV CSC），所以 `0xFFFF0000` 填出来是黑/灰而非红——第三轮据此
>    误判"画不出真色"。第四轮用 **5 点标定**坐实：本板 **2 端口 `c_RkRgaBlit(RGBA, NV12)` 是逐字节直通**
>    （`byte0(B)→V`、`byte1(G)→Y`、`byte2(R)→U`、`byte3(A)` 忽略，**无 per-pixel alpha**），把目标 NV12
>    值直接填进对应字节即可写任意真色。真红 = NV12(Y76,U86,V255) = word `0xFF564CFF`。
> 2. **3 端口 / per-pixel alpha 在本 librga 不可用**：`c_RkRgaBlit(src,dst,src1)` 的第三参被静默忽略
>    （dmesg `src1=00`、`blend mode is no blend`），故 RGBA 透明叠加/半透明框走不了三端口合成。
> 3. **"全分辨率 fill 挂死内核"只针对旧 color-fill 的 mmuFlag=1 bounce 路径**。第四轮 `mmuFlag=1` 的
>    **NV16→NV12 blit 与 4 段框 blit 在 1024×768 稳定工作**（2.9ms + 6.5ms），未复现挂死。
> 4. **RGA fd 可零拷贝进 MPP**：`mpp_buffer_import(MPP_BUFFER_TYPE_EXT_DMA, rga_fd)` 成功，VPU 直接 DMA
>    该 fd 编码（`mpp_buffer_get_ptr` 返回 NULL 可接受，编码器只用 fd）。E1/E2 输出逐字节一致。
>
> 完整证据、颜色映射表、可用配置与安全红线见 **§14.3、§14.4**。

- **RGA 2.0**（内核驱动 `RGA_GET_VERSION:3.02`）：`/dev/rga` 存在，`librga.so.2.0.0` + `/usr/include/rga` 头文件齐全。2026-12-05 第三轮实测（`scripts/hwprobe/rga_poc/`）修正早期"RGA 不能画框"的结论：
  1. **RGA2 有 color fill 能力**（驱动源码 `color_fill_mode` 确认），可以 `c_RkRgaColorFill` 在 NV12 上填任意矩形 → 空心框 = 4 段 fill 组合；
  2. **默认路径静默失败**：librga 2.0.0 不置 `mmuFlag` 时，驱动报 `Fix it please enable iommu flag` / `rga2_get_img_info fail` / `RGA2 : DMA buf copy error`，`c_RkRgaColorFill` 返回 0 但**像素完全没变**（读回校验）——根因是本板 RGA 设备树节点无 `iommus`（无 SMMU），且无 `/dev/ion*`、无 dma_heap、`swiotlb=1` 仅 1MB bounce 池；
  3. **`mmuFlag=1` 小尺寸可用**：置 `rga_info_t.mmuFlag=1` 走 swiotlb/CPU bounce 路径后，320×240 NV12 的 4 段 fill 真实写出（`rga_fill_evidence.c` PASS，证据图 `rga_poc/artifacts/rga_fill_evidence_320x240.ppm`；注意：本驱动 NV12 fill 实际只写 Y 平面为 0、UV 保持原值，框呈黑色而非红色，属驱动行为，不影响"能画框"判定）；
  4. **全分辨率不可行且危险**：1024×768 NV12 ≈ 1.18MB > 1MB swiotlb 池，`mmuFlag=1` 下反复 fill **挂死内核并触发 watchdog 重启**（`rga_diag4.c` 实测）。**安全上限 ≤ ~640×480**；
  5. **RGA → MPP 零拷贝不通**：MPP 无法 mmap/import RGA 分配的 DMA fd（`mpp_buffer_mmap ... map failed` + assert 崩溃），且 MPP 编码器本身在本板不可用（§3.2/§13.4）→ "RGA 画框 + MPP 硬编"这条免 CPU 路径整体不成立。
  用途修正：RGA 在本板**只能**用于小尺寸/缩略图的 fill 类操作（如缩略图标记），**不能**作为全帧 1024×768 检测框生产画框引擎。
- **GPU Mali G51**：DRM 节点齐全、devfreq 在管。可 GLES 画框，但 GPU→CPU 读回像素路径复杂、为画几个框引入 EGL 不值得。**不用**。

### 3.4 结论：画框可用硬件（RGA）或 CPU（2026-12-05 第四轮更正）

**更正：** 旧文称"硬件画框路径已实测排除、只能 CPU"。**第四轮已实证 RGA 全帧真色框 + RGA fd 零拷贝进
MPP 硬编整条硬件管线成立**（§14），生产画框**二选一**：

- **硬件路径（RGA + MPP，零拷贝，推荐高性能场景）**：MJPEG 硬解 → RGA NV16→NV12 → RGA RGBA→NV12 真红框
  → RGA 输出 fd 零拷贝 `mpp_buffer_import(EXT_DMA)` → MPP H.264 硬编。全程无整帧 CPU 拷贝，单路 1024×768
  解码 21ms + 转换/画框 9ms + 编码 ~10ms/帧（§14.5）。**代价**：需 C 代码直连 MPP/RGA（Python 侧需 ctypes
  封装或独立 C 服务进程），且依赖本板 firefly MPP 1.4.0 / RGA 3.02 的既有行为。
- **CPU 路径（libx264 软编，兼容性优先/兜底）**：ffmpeg drawbox/drawtext 烧框（§5.1 模板，实测写入 MP4），
  双路 1024×768@30 全链路 CPU ~41%，裕量充足。

NPU 仍只推理且当前镜像不可用（§3.1，未变）。**推荐**：V1 若以"最小侵入、最快落地"为目标可先 CPU 路径；
若以"降低 CPU/功耗、留推理算力"为目标，采用硬件路径（§14 已证明可行）。两条路都满足 PRD"录像含矩形框"。

- `drawbox`、`drawtext` 滤镜可用（DejaVu 字体存在）；
- 画框内容**真实写入 MP4 像素**（`ffprobe` + 抽帧 PNG 验证，§5.2）；
- 单帧画框+文字耗时远小于 1/30s（§5.1 双路 60fps 全链路仍有 59% CPU 余量）。
（以上为 CPU 路径证据；硬件路径证据见 §14。）

## 4. 摄像头实测

### 4.1 设备识别（稳定 by-id 路径，满足 PRD 不依赖 /dev/videoN）

| 摄像头 | by-id 路径 | 当前节点 | USB 总线 |
|---|---|---|---|
| EP17WD RGB | `usb-C-ASPIRE_EP17WD_RGB_ASPIRE2105280141-video-index0` | /dev/video0 | usb5 (xhci-hcd, 480M) 直连 |
| EP17LM NIR | `usb-C-ASPIRE_EP17LM_NIR_ASPIREIR2105280141-video-index0` | /dev/video2 | usb1 (ehci, 480M) 经 Terminus 4 口 Hub |

两路均 **USB 2.0 (480Mbps)**。带宽核算：1024×768 MJPG 30fps ≈ 3–4 MB/s/路，双路 < 8 MB/s ≪ 60 MB/s，**无带宽风险**（实测证实）。

### 4.2 支持格式（v4l2-ctl --list-formats-ext）

**EP17WD RGB**：
- MJPG：1024×768 **30/25/20/15/10/5fps**（另有 1920×1080@30、1280×960@30、1280×720@30 等）
- YUYV：1024×768 仅 5–10fps；640×480 可到 30fps

**EP17LM NIR**：
- MJPG：1024×768 **30/25/20/15/10/5fps**（1280×960@30 亦支持）
- YUYV：1024×768 仅 5–10fps

→ **1024×768@30 必须走 MJPG**（两路都是），与既定约束"两路都采用 MJPG 压缩"一致。

### 4.3 双路并发实测

**测试 1：纯采集 40s**（ffmpeg v4l2 MJPG 1024×768@30 → libx264 文件）

| 通道 | 帧数 | 目标 | 结果 |
|---|---|---|---|
| RGB | **1200 / 1200** | 40s×30fps | 零丢帧，完整 30fps |
| NIR | **1200 / 1200** | 40s×30fps | 零丢帧，完整 30fps |

两进程 exit=0，ff log 无错误。

**测试 2：全链路 30s**（采集 + drawbox + drawtext + libx264，双路同时）

| 通道 | 帧数 | 结果 |
|---|---|---|
| RGB | 900 / 900 | 完整 |
| NIR | 898 / 900 | 差 2 帧（<0.7%，采集时序抖动，非 USB 错误） |

**测试 3：30s 双路全链路负载**（`/proc/stat` 5s 窗口采样）

- CPU（6 核合计）：**user 39.8% + system 1.5% ≈ 41% 忙，58.8% 空闲**
- 内存：used 362MB / 1893MB
- 温度：soc 42.8°C / gpu 40.6°C（静置 ~39–40°C，负载仅 +3°C）
- iowait 0%

**结论**：A01/A02/A03 在当前硬件上**有充分裕量**。剩余 ~59% CPU 可容纳：YOLO CPU 推理（抽帧）、录像管理、NAS 同步、ntfy、以及未来加持续录像流。

## 5. 画框 + 编码 PoC（A08 前置验证）

### 5.1 命令模板（已实测通过）

```bash
ffmpeg -f v4l2 -input_format mjpeg -video_size 1024x768 -framerate 30 \
  -i /dev/v4l/by-id/usb-C-ASPIRE_EP17WD_RGB_...-video-index0 \
  -vf "drawbox=x=200:y=150:w=350:h=450:color=red:t=4,drawtext=text='person 0.92':x=200:y=110:fontsize=28:fontcolor=yellow:box=1:boxcolor=black@0.5" \
  -c:v libx264 -preset ultrafast -tune zerolatency -b:v 2M -an out.mp4
```

### 5.2 写入验证

- 输出 MP4：`codec_name=h264, 1024x768, 30/1 fps, 299 frames/10s`（ffprobe）；
- 抽取 t=5s 单帧为 PNG 成功（96KB），即**矩形框/文字已烧入编码后像素**——这正是 Shinobi 不具备、Petrel 必须自建的能力（见 SHINOBI_ANALYSIS.md §核心结论）。

### 5.3 与 Shinobi 的对比

Shinobi 的框只存在浏览器 DOM，录像文件无框；Petrel 的框在编码前由 ffmpeg 滤镜链（CPU）烧入，**天然满足 PRD §5 的强制要求**，且坐标即 ffmpeg 输入分辨率坐标系（无缩放时 1:1，缩放时用 `scale` 的坐标变换，见 P3 设计）。

## 6. 网络

| 项 | 实测 |
|---|---|
| 活动接口 | **wlan0（WiFi）192.168.31.208/24**，DHCP，网关 192.168.31.1 |
| eth0 | 存在但 `NO-CARRIER`（未插网线） |
| 到 NAS 192.168.0.110 | ping 通：4.5 / 91.1 / 9.98 ms（ttl=63 → **跨子网经路由器**） |
| SMB 445 端口 | TCP 连接成功 |

**风险提示**：NAS 同步目前走 WiFi + 跨子网路由。PRD A12（断线恢复）场景下 WiFi 抖动（实测单次 ping 尖峰 91ms）可能造成 SMB 会话中断——同步服务必须按"随时会断"设计（这本来就是 P6 要求）。**强烈建议给设备插网线（eth0）后再做 NAS 验收**，至少降低变量。

## 7. SMB 工具链

### 7.1 现状

- **内核无 cifs**（`/proc/filesystems` 无 cifs），且 `/lib/modules` 不存在 → **无法 `mount -t cifs`，也无法补装内核模块**；
- `mount.cifs` 未安装；`smbclient` CLI 未安装（只有 `smbpasswd`）；
- **`libsmbclient 4.7.6` 已安装**（samba 4.7.6 用户态库完整，ldd 依赖齐全）→ 用户态 SMB 客户端路线成立；
- Python 侧 `smbclient`（pysmb）包未装。

### 7.2 apt 状态

- 当前源 = aliyun ubuntu-ports bionic，**已失效**（`no longer has a Release file`——bionic 已移入 archive）；
- archive.ubuntu.com 与 aliyun 443 均可达 → **改源到 archive.ubuntu.com/ubuntu-ports 即可恢复 apt**。

### 7.3 P6 方案（待 P6 实施）

首选 `apt install smbclient`（用户态 CLI，不依赖内核 cifs）实现事务式流程：
`put → 本地/远端 size+SHA256 比对 → rename .part→正式名 → 复核存在性 → 删本地`。
备选：pip 装 `smbprotocol`（纯 Python）或 `pysmbclient`（依赖 libsmbclient 已备）。两条路都绕开内核 cifs 缺口。

## 8. Python / 推理工具链

| 项 | 现状 | 结论 |
|---|---|---|
| 系统 Python | 3.6.9（bionic 自带），python2.7 并存 | 只能基于 3.6 生态选轮子 |
| pip / ensurepip | **均无** | 需 `get-pip.py` 引导（pypi.org:443 可达） |
| numpy / cv2 / torch | 均无 | P2 安装 |
| 编译器 | **无 gcc/g++**（只有 make） | 设备上不能现场编译 C 扩展 → 所有 Python 包必须用**预编译 aarch64 轮子**或 apt 包 |
| 网络 | PyPI / GitHub / 阿里云镜像 443 全通 | 下载无障碍 |

**P2 推理路线预判**（NPU 不可用下）：
- 本地 x86（conda rknn 环境）完成 YOLOv5n `.pt` → **ONNX** 转换（转换一次，产物放设备）；
- 设备端 `onnxruntime`（aarch64 cp36 轮子存在性 **待 P2 验证**，onnxruntime ≤1.11.1 支持 py36；fallback：apt `python3-opencv` + 手写 YOLO 前处理/后处理，或 apt 系 opencv）；
- 性能预估（A72×2 + A53×4，未实测）：YOLOv5n 320×320 约 2–4 fps/路（ONNX Runtime CPU，NEON）——**满足 PRD 抽帧检测要求**（检测 FPS 可低于采集 FPS，事件触发 + no-person timeout 机制下 2fps 足够；P2 实测后修正）。
- 若走 NPU（§9 方案 B），则换 RKNN Toolkit 1.x 老工具链 + YOLOv5n/yolov3-tiny 老格式模型（该工具链对 RK3399Pro 的支持**尚未确认**，需在方案 B 立项后专门验证）。

## 9. 环境整改方案（风险分级，供用户决策）

> PRD 要求："对于可能破坏现有环境的操作，先提出方案并说明风险。"

### 方案 A：最小侵入（**推荐**，P0 实施）

只加用户态软件，不动内核/驱动/系统组件：
1. 改 apt 源 → `archive.ubuntu.com/ubuntu-ports`（bionic 归档源）；
2. `apt install smbclient python3-pip`（或 get-pip.py 引导，`--user` 级别）；
3. pip 安装 Petrel 依赖（numpy / opencv / onnxruntime / smbc 等，全部预编译轮子或 apt 包）。

- **风险**：低。apt 改源只影响包安装；安装的都是新增包。**可能影响**：bionic 归档源偶发慢；老 pip 与个别新轮子不兼容（逐个降级解决）。
- **对现有 webApp 产品环境的影响**：无（不升级系统库）。

### 方案 B：重刷带 NPU 的系统镜像（**高风险，需明确授权**）

换 Firefly 官方 4.19/5.10 内核镜像（含 rknpu2 + RKNN）以获得 NPU。
- **风险**：高。当前 root 为 overlayroot（只读根 + userdata overlay），设备在跑第三方产品（webApp 等）；重刷 = **现有环境全部丢失**，且 boot 状态为 `verifiedbootstate=orange`，刷写失败可能变砖（需恢复手段：Firefly 官方 recovery 流程，尚未验证）。
- **收益**：NPU 推理 30+ fps，可升实时逐帧检测。
- **结论**：除非用户明确要求 NPU，否则 V1 不采用。PRD A04 验收条款需相应修订（见 §10）。

### 方案 C：接受 CPU 推理（**V1 默认路线**）

不改动系统（叠加方案 A 的软件安装），YOLO 在 CPU 上抽帧推理。
- **风险**：无（纯新增用户态进程）。
- **代价**：检测延迟/帧率低于 NPU；对"事件触发录像 + 告警"场景够用（PRD §3.4 明确允许检测 FPS < 采集 FPS）。
- A04 验收口径建议改为"**YOLO 能在 RK3399Pro 板端（NPU 或 CPU）实际运行并达到抽帧检测要求**"，由用户确认。

## 10. PRD 验收项可行性对照（基于实测）

| 验收 | 可行性 | 依据 |
|---|---|---|
| A01 RGB 1024×768@30 持续采集 | ✅ 实测通过 | §4.3（1200/1200 帧） |
| A02 NIR 1024×768 持续采集（记录实际 FPS） | ✅ 实测 30fps | §4.3 |
| A03 双路并发稳定 | ✅ 实测通过 | §4.3（零/近零丢帧，CPU 41%） |
| A04 YOLO 在 **NPU** 上运行 | ❌ 当前镜像不可行 | §3.1 → 需方案 B（重刷）或改口径为 CPU（方案 C） |
| A05 检测 person | ⚠️ 待 P2（CPU ONNX 路线） | §8 |
| A06/A07 事件触发/自动结束 | ✅ 路线无障碍（纯软件逻辑） | 依赖 A05 |
| A08 录像文件含矩形框 | ✅ PoC 已验证烧框可行 | §5 |
| A09 本地存储优先 | ✅ 9.6G 可用 + 48MB/s | §2 |
| A10/A11 NAS SMB 同步/安全删除 | ⚠️ 可行但需用户态方案（无内核 cifs） | §7 |
| A12 NAS 断线恢复 | ⚠️ 逻辑上无障碍；**建议先插网线**降低 WiFi 变量 | §6 |
| A13 ntfy | ✅ 纯 HTTP，网络可达性 P7 验证 | — |
| A14 故障隔离 | ✅ 架构上保证（独立子进程/独立任务） | §3 各硬件无共享瓶颈 |
| A15 重启恢复 | ✅ 纯软件逻辑（状态持久化到本地文件/SQLite） | — |

## 11. 尚未确认清单（诚实记录）

1. NPU 重刷路线（方案 B）的具体镜像版本、RKNN Toolkit 1.x 版本兼容、YOLO 模型算子支持——**未实施，未确认**；
2. onnxruntime aarch64 cp36 轮子的确切可用版本与 YOLOv5n CPU 实测 FPS——**P2 验证**；
3. `python3-pip`/`smbclient` 在 archive 源（bionic arm64）的可用性与版本——**P0/P6 验证**；
4. 设备现有 webApp 产品是否在后台运行、与 Petrel 的资源竞争——进程表只截取了内核线程段，**待 P0 启动前再查一次**；
5. WiFi 长期稳定性（多日）——未做长时测试，建议插网线后以有线为准；
6. eMMC 长期写入寿命（事件录像 + overlay 日志写）——未测，P8 长稳阶段纳入监控；
7. ~~h264_rkmpp 是否可用更新版 ffmpeg 修复——未验证~~ **已关闭（2026-12-05 第四轮）**：无需改 ffmpeg，直接用 MPP C API 硬编已实测可用（§14.2/§14.5）；老 ffmpeg 的 rkmpp 滤镜路径仍坏（与 MPP 无关）。

## 12. 下一阶段输入（P0 → P3）

1. P0：方案 A 落地（apt 改源 + 基础包 + pip 引导 + 依赖清单锁定）；再查一次设备在跑进程。
2. P1：双路采集服务化（by-id 识别 + 独立进程/任务 + 断线重连 + 帧统计），复测 §4.3 作为基线。
3. P2：CPU 路线 YOLO（ONNX Runtime，YOLOv5n，抽帧 2–5fps 可配），实测单/双路 FPS 与延迟。
4. P3：画框管线定案——ffmpeg 滤镜链烧框（§5.1 模板）+ 坐标映射（检测输入分辨率 → 录像分辨率）+ 抽帧解码验证（PRD §5 强制）。

硬件画框/零拷贝编码路径**已由第四轮实测跑通**（§14：RGA 全帧真色框 + RGA fd 零拷贝进 MPP 硬编）；P3 可在此硬件管线或 CPU 画框 + libx264 兜底之间定案（§3.4）。

---

## 13. 第三轮实测：RGA 硬件画框 & MPP 零拷贝编码（2026-12-05）

> **⚠️ 本节（第三轮）核心结论「VPU 硬编不可用 / RGA 不能全帧画框 / RGA fd 不能零拷贝进 MPP」已被第四轮
> （§14）推翻。** 第三轮探针存在自身 bug：`mpp_enc_probe.c` 误用 `MPP_BUFFER_TYPE_NORMAL`、
> `encode_get_packet` 漏 `&`、未设 `MPP_SET_OUTPUT_TIMEOUT`；RGA 侧误用 `c_RkRgaColorFill`（本板对 NV12
> 只能出灰/青，不是 CSC）并据此误判"画不出真色"。第三轮的环境事实（§13.1：无 SMMU/无 ion/swiotlb=1MB）
> 仍然正确且仍是 RGA 行为的约束背景，但 Q1/Q2 的"不可用"判定作废。以下第三轮内容保留作历史证据链，
> **结论以 §14 为准**。

**目标：** 回答生产前两个硬件问题，判断 Petrel 能否绕开 CPU 画框 / 全帧 CPU 拷贝：

- **Q1**：RGA 硬件 color fill 能否在 NV12 视频帧上画（空心）矩形框？
- **Q2**：RGA 分配的 DMA 缓冲 fd 能否零拷贝传入 MPP H.264 硬件编码器？

**探测脚本：** `scripts/hwprobe/rga_poc/`（rga_drawbox_poc / rga_diag{,2,3,4} / mpp_enc_probe / rga_fill_evidence + run.sh），编排脚本 `scripts/hwprobe/run_rga_{poc,diag,evidence}.py`。证据图：`rga_poc/artifacts/rga_fill_evidence_320x240.ppm`。

### 13.1 环境事实（决定 RGA 行为的关键约束）

| 项 | 实测 |
|---|---|
| RGA 设备树节点 | `/proc/device-tree/rga@ff680000`，compatible `rockchip,rga2`，有 `dma-coherent`，**无 `iommus` 属性（无 SMMU）** |
| DMA 分配器 | **无** `/dev/ion*`、**无** `/dev/dma_heap/`、无可确认的 CMA 预留 |
| 内核 bounce 池 | cmdline `swiotlb=1` → **仅 1MB** swiotlb 池 |
| RGA 驱动版本 | `RGA_GET_VERSION:3.02`（firefly 4.4.194 内核定制 backport，与上游 rockchip develop-4.4 源码不完全一致，行为以设备实测为准） |
| MPP 运行时 | `librockchip_mpp.so.1`，firefly build `3fedc6cd` 2020-10-23 |

### 13.2 Q1 证据链（RGA 画框）

| 探针 | 配置 | 结果 |
|---|---|---|
| `rga_diag.c` T1 | 默认路径（mmuFlag=0）fill，128²/320×240/640×480，DRM 缓存/非缓存 | **全部静默失败**：`c_RkRgaColorFill` 返回 0，读回像素未变；dmesg：`rga: Fix it please enable iommu flag` / `src/dst:rga2_get_img_info fail` / `RGA2 : DMA buf copy error` |
| `rga_diag2.c` | 驱动级 blit 自拷贝（64×64 区域拷贝） | 同样 `get_img_info fail` → **默认路径 DMA 映射整体不可用**，与 fill 无关；也排除了"换分配者"思路（MPP 分配的 fd 交给 RGA 同样失败） |
| `rga_diag3.c` | `rga_info_t.mmuFlag=1`，256×256 NV12 | **突破口**：C2(fd+virAddr) 与 C3(仅 virAddr) 均 PASS，红像素读回确认 |
| `rga_diag4.c` | `mmuFlag=1`，1024×768 NV12（1.18MB > 1MB 池） | **内核挂死 → watchdog 重启**（bounce 路径被耗尽/挂住）⚠️ 禁止在本板重跑 |
| `rga_fill_evidence.c` | `mmuFlag=1`，320×240 NV12，4 段 fill 组成 6px 空心框（80,60,160×120） | **PASS**：框边 Y=0、框心/框外 Y=128，PPM 导出并经主机像素校验（3216 个框边像素） |

**API/布局要点（踩坑修正，P3 若再碰 RGA 必须遵守）：**

- 打包 NV12 布局：Y 行距 = `W`（**不是** librga 的 `bo.pitch`，打包格式下 `bo.pitch = W*1.5`，曾误用 1536 当 1024 行距）；UV 偏移 = `W*H`；总大小 = `W*H*1.5`。
- `mmuFlag=1` 下 CPU 读写 mmap 缓冲前后必须做 `__clear_cache`（clean + invalidate）。
- 本驱动 NV12 color fill 实际只把 Y 平面写成 0、UV 平面不动 → 视觉上是**黑色**框而非红色（Y=0, U/V=128 → RGB(0,0,0)）。画任意颜色需同时写 UV 段（额外 fill）或用 `c_RkRgaBlit` 覆盖 UV，均为可行扩展但未实现。
- `mmuFlag=1` **不是零拷贝**：RGA 经 swiotlb/CPU bounce 搬运数据，带宽与 CPU 占用均受 1MB 池限制。

### 13.3 Q2 证据链（RGA fd → MPP 零拷贝）

| 探针 | 结果 |
|---|---|
| `rga_drawbox_poc.c` T2 | `mpp_buffer_import(EXT_DMA, rga_fd)` 后 `mpp_buffer_get_ptr` 失败：`mpp_buffer_mmap ... map failed` + `Assertion p->info.ptr != __null failed` → **RGA fd 无法被 MPP 映射/导入** |
| 内核侧 | `rk_vcodec: vpu_service_ioctl:2138: error: unknown vpu service ioctl cmd 40086c01`（MPP 与 vcodec 驱动 ioctl 接口不匹配） |

### 13.4 MPP 编码器独立探针（排除探针自身 bug 的最后验证）

`mpp_enc_probe.c`：MPP **自分配**缓冲（不经 RGA），正确 1.0.x 配置键（`prep:width/height/hor_stride/ver_stride/format`、`rc:mode/fps_*/bps_*/gop`、`codec:type`、`MPP_VIDEO_CodingAVC`、`MPP_FMT_YUV420SP`），`encode_put_frame/encode_get_packet`。640×480@30、CBR 2Mbps、30 帧：

```
mpp[pid]: h264e_api_v2: MPP_ENC_SET_PREP_CFG w:h [640:480] stride [640:480]   ← 配置被接受
mpp[pid]: mpp_device: mpp_device_send_reg ioctl VPU_IOC_SET_REG failed ret -1 errno 14 Bad address
mpp[pid]: hal_h264e_vepu2_v2: mpp_device_send_reg failed ret -1
mpp[pid]: mpp_enc_v2: mpp_enc_hal_start failed return -1
[result] pkts=0 bytes=0
```

配置全部被接受（SET_CFG ok、prep/rc 日志正确），失败点在 **MPP 向 VPU 硬件写寄存器的 ioctl 被内核 vcodec 驱动拒绝**（`EADDRNOTAVAIL`），每帧重复失败、0 包输出。结合 §3.2 ffmpeg 侧 `unknown vpu service ioctl cmd`，双向坐实：**firefly MPP 用户态库（2020-10）与内核 rk_vcodec 驱动（2021-08 内核）版本不匹配，VPU 硬编在本板不可用**——与用户态代码写法无关，换 GStreamer rkmppenc 走同一驱动也不会有结果。

### 13.5 结论（对 Q1/Q2 的最终回答）— **⚠️ 已被第四轮 §14 推翻，仅作历史记录**

> 第四轮最终结论：**Q1 成立（全帧 1024×768 真色框可用，RGBA→NV12 blit 写 NV12）；Q2 成立（RGA fd 零拷贝进 MPP 硬编）**。生产路径见 §14.6。下方第三轮结论作废。

- **Q1：部分成立、生产不可用。** RGA2 有 color fill，`mmuFlag=1` 时 **≤~640×480 小尺寸**可真实写像素（swiotlb bounce，非零拷贝，有 CPU 代价）；默认路径静默失败；**1024×768 全帧 fill 会挂死内核（watchdog 重启）——安全上限 640×480，全分辨率画框不可行**。
- **Q2：不成立。** RGA fd 无法被 MPP mmap/import；且 MPP 编码器本身因驱动不匹配不可用。**"RGA 画框 + MPP 零拷贝硬编"的免 CPU 路径在本板不存在。**
- **生产路径维持不变**：CPU 在解码后的像素上画检测框（ffmpeg drawbox/drawtext 或进程内像素操作）→ libx264 软编（§5 实测裕量充足：双路 1024×768@30 全链路 CPU ~41%）。§5.1 模板即 P3 定案基础。
- **安全红线（后续实验必须遵守）**：本板禁止对 >640×480 的 NV12 缓冲使用 `mmuFlag=1` RGA 操作；MPP 编码器探针单次数帧 ≤ 少量帧并带 `timeout`，避免 VPU 侧长挂。

### 13.6 对本报告既有结论的修订 — **⚠️ 第二列"第三轮修订"已被第四轮 §14 推翻**

| 原结论 | 修订 |
|---|---|
| C2「h264_rkmpp 在当前 ffmpeg 下不可用」 | 升级为「VPU 硬编在本板完全不可用（ffmpeg 与 MPP C API 双路实测失败，根因 MPP↔vcodec 驱动不匹配）」 |
| C5 / §3.3「RGA 不能画框」 | 精确化为「RGA 默认路径静默失败；`mmuFlag=1` 小尺寸可 fill（bounce，非零拷贝）；全分辨率不可行且会挂死内核；RGA→MPP 零拷贝不通 → 生产画框走 CPU」 |
| §11.7「h264_rkmpp 可否用新 ffmpeg 修复——未验证」 | 已可关闭：问题在 MPP↔内核驱动层，换 ffmpeg（h264_rkmpp 同样经 MPP）无益；若未来要硬编，需 Firefly 出 MPP/vcodec 匹配版本或升级内核+系统（同 §9 方案 B 风险级） |

---

## 14. 第四轮实测：RGA 真色画框 + MPP 硬编 + 零拷贝全链路跑通（2026-12-05）

**目标：** 逐一推翻第三轮（§13）的"不可用"判定，在设备上实证生产硬件管线
`MJPEG 硬解 → RGA NV16→NV12 → RGA 真色红框 → MPP H.264 硬编`，并回答
**RGA 输出 DMA fd 能否零拷贝交 MPP 编码器**。

**探测脚本（`scripts/hwtest/`，均可重复执行）：**

| 脚本 | 作用 |
|---|---|
| `rga_csc_probe.c` | 5 点标定本板 2 端口 RGBA→NV12 blit 的通道映射（坐实逐字节直通） |
| `rga_box_edges.c` | 4 段 RGBA→NV12 blit 画真红空心框（1024×768），导出 PPM + 带框 NV12 |
| `mpp_enc_drm_probe.c` | 独立 MPP H.264 硬编探针（严格照 mpp v1.4.0 vendor 模式，E2 拷贝路径） |
| `mpp_enc_zerocopy_probe.c` | E1 零拷贝：RGA fd `mpp_buffer_import(EXT_DMA)` 直进 MPP 编码器 |
| `hwpipe_probe.c` | **全链路单进程**：MPP MJPEG 解码 → RGA 转换+画框 → MPP 硬编（E1/E2 对照） |
| `rga_box_rgba.c` / `rga_box3port.c` | 反例/定位脚本：证明 3 端口合成与 per-pixel alpha 在本 librga 被忽略 |

**环境（与 §13.1 一致，约束背景不变）：** RGA 3.02 / 无 SMMU / 无 ion / 无 dma_heap / `swiotlb=1`；
MPP `librockchip_mpp.so.1`（dpkg `1.4.0-1firefly1`，build `3fedc6cd` 2020-10-23）；`/usr/bin/mpi_enc_test` 可用。

### 14.1 第三轮错在哪（根因定位）

| 第三轮判定 | 实际根因 | 证据 |
|---|---|---|
| "MPP/VPU 硬编不可用"（`VPU_IOC_SET_REG errno 14`） | 探针误用 `MPP_BUFFER_TYPE_NORMAL`（CPU 堆，VPU 无法对其 DMA） | 官方 `mpi_enc_test` 用 `MPP_BUFFER_TYPE_DRM|CACHABLE`，同板成功 |
| "MPP 0 包 / 挂死" | `encode_get_packet(ctx, packet)` 漏了 `&`（签名是 `MppPacket*`），内部指针被破坏 → 永不返回；且未设 `MPP_SET_OUTPUT_TIMEOUT=MPP_POLL_BLOCK` | 对照 rockchip-linux/mpp v1.4.0 `test/mpi_enc_test.c` 逐行修正后立刻出包 |
| "NV12 上画不出真色" | 用 `c_RkRgaColorFill`，本 librga 对 NV12 目标只把输入色绿通道写 Y、U=V=128（**非 RGB→YUV CSC**），`0xFFFF0000` 填出黑/灰 | `rga_csc_probe.c` 5 点标定 + 读回 |
| "RGA fd 不能进 MPP" | 只看了 `mpp_buffer_get_ptr` 返回 NULL 就判失败；实际 VPU 只需 fd 做 DMA，`import` 本身成功 | §14.4 E1 出包且与 E2 逐字节一致 |

### 14.2 MPP H.264 硬件编码 —— **可用**（推翻 §3.2/§13.4）

独立探针 `mpp_enc_drm_probe.c`（1024×768 NV12，CBR 2Mbps，30 帧）实测：

```
[cfg] SET_CFG ok
[hdr] 37 bytes SPS/PPS
encoded frame  0   size 76037
encoded frame  1   size 1417
encoded frame  2   size 2091
[result] pkts=30 bytes=192847 elapsed=407.9ms (~73.6 fps) eos=1
[PASS] VPU 硬件编码出有效码流
```

主机/设备 `ffprobe` 均确认：`codec_name=h264, profile=High, width=1024, height=768`。
官方 `/usr/bin/mpi_enc_test` 同板对 RGA 画框后的 NV12 编码 30 帧成功（205,944 字节，High profile）。

**可用的最小配置（本 build，键名实测）**：

```c
mpp_init(ctx, MPP_CTX_ENC, MPP_VIDEO_CodingAVC);
// 缓冲: MPP_BUFFER_TYPE_DRM | MPP_BUFFER_FLAGS_CACHABLE（绝不可用 NORMAL）
// frm_buf = MPP_ALIGN(align(w,64),64)*MPP_ALIGN(align(h,64),64)*3/2 + header_size
// pkt_buf = 同 frame 对齐大小
set32 "codec:type"=AVC  "prep:width/height/hor_stride/ver_stride"  "prep:format"=MPP_FMT_YUV420SP
set32 "rc:mode"=CBR  "rc:fps_in_num=30" "rc:fps_in_denorm=1"   // 注意是 denorm 不是 denom
      "rc:fps_out_num=30" "rc:fps_out_denorm=1"
      "rc:bps_target/max/min"  "rc:gop"
set32 "h264:profile=100" "h264:level=40" "h264:cabac_en=1" "h264:trans8x8=1"
mpi->control(ctx, MPP_SET_OUTPUT_TIMEOUT, &MPP_POLL_BLOCK);   // mpp_init 前
```

**必须遵守的循环模式（否则 0 包/挂死）：**

```c
// SPS/PPS: 编码循环前取一次（packet 按值传入 control）
mpp_packet_init_with_buffer(&hd, pkt_buf); mpp_packet_set_length(hd, 0);
mpi->control(ctx, MPP_ENC_GET_HDR_SYNC, hd);  // 写 SPS/PPS；随后 mpp_packet_deinit(&hd)

for (每帧) {
    memcpy(帧内容到 frm_buf); __clear_cache(...);        // CPU 写缓冲后必须清缓存
    mpp_frame_set_buffer(frame, frm_buf);
    mpp_frame_set_pts(frame, n); mpp_frame_set_eos(frame, n==last);
    ret = mpi->encode_put_frame(ctx, frame);

    MppPacket packet = NULL;                               // 每帧一个 packet
    mpp_packet_init_with_buffer(&packet, pkt_buf);
    mpp_packet_set_length(packet, 0);
    int eoi = 1;
    do {
        ret = mpi->encode_get_packet(ctx, &packet);        // ★ 必须传 &packet
        if (!ret && packet) {
            fwrite(mpp_packet_get_pos(packet), 1, mpp_packet_get_length(packet), fo);
            pkt_eos = mpp_packet_get_eos(packet);          // 先读 eos 再 deinit
            mpp_packet_deinit(&packet);
        }
    } while (!eoi);
}
```

> 注：本 MPP 1.4.0 在 `mpp_buffer_group_put` 时会对"被 `encode_get_packet` 增引用"的 pkt_buf 打印
> `not released / cleaning leaked buffer` 并在退出时 `munmap_chunk(): invalid pointer`（exit 134）——
> 这是 **vendor demo 同样存在的清理期告警**，发生在码流已完整写盘之后，不影响产物有效性。

### 14.3 RGA 真色画框 —— **1024×768 可用**（推翻 §3.3/§13.2）

**关键标定（`rga_csc_probe.c`，320×240 全帧 RGBA→NV12 blit，读回中心像素）：**

| 写入 word (RGBA 字节序) | 读出 NV12 | 结论 |
|---|---|---|
| `0xFFFF0000` | Y=0 U=255 V=0 | byte0→V, byte1→Y, byte2→U（**逐字节直通，非 CSC**） |
| `0xFF00FF00` | Y=255 U=0 V=0 | 同上 |
| `0xFF0000FF` | Y=0 U=0 V=255 | 同上 |
| `0xFF564CFF`（=NV12 真红 Y76,U86,V255） | Y=76 U=86 V=255 → **RGB(254,0,2)** | ✅ 真红 |
| `0xFF2C9615`（=NV12 绿） | → RGB(0,255,2) | ✅ |
| `0xFFFF1D6B`（=NV12 蓝） | → RGB(0,1,254) | ✅ |

→ **写目标 NV12 颜色的通用公式：`word = 0xFF<<24 | U<<16 | Y<<8 | V`**（本板无 per-pixel alpha，A 位忽略）。

**画框方法（`rga_box_edges.c`，1024×768，box 200,150 400×300，t=8）：** 分配 4 个小 RGBA 条带
（top/bottom `400×8`、left/right `8×300`），CPU 填 `0xFF564CFF`，逐条 `c_RkRgaBlit(&rgba, &nv12, NULL)`
贴到 NV12 对应矩形（`mmuFlag=1`）。读回：

```
top-edge (400,154): Y=76 U=86 V=255 -> RGB(254,0,2)  [真红 PASS]
box-cent (400,300): Y=129 U=86 V=164 -> RGB(179,118,55)  [≈原图, 未被填 PASS]
outside  (180,130): Y=155 U=86 V=166 -> RGB(208,143,81)  [≈原图 PASS]
```

**证据图：** `scripts/hwtest/evidence/ev1_box_true_red.png`（真红空心框，框内/框外原样）。

**3 端口 / alpha 反例（`rga_box_rgba.c` / `rga_box3port.c`）：** `c_RkRgaBlit(src,dst,src1)` 的第三参
`src1` 被本 librga 2.0.0 静默忽略——dmesg 恒为 `mmu: src1=00`、`blend mode is no blend`、`alpha flag 0`，
无论 `blend` 设 `1`/`0xff0105` 都不写 RGBA 前景。故**透明/半透明框在三端口不可用**；要"框"就用 4 段
实心条带（§14.3 方法）或整帧 RGBA 叠加（无 alpha，不推荐）。

**安全红线（收窄）：** 挂死只发生在**旧 `c_RkRgaColorFill` + `mmuFlag=1` 的 bounce 路径**（§13.2 `rga_diag4`）。
本轮 **NV16→NV12 blit（2.9ms）与 4 段框 blit（6.5ms）在 1024×768 稳定**，未复现挂死；仍建议所有 RGA 调用
带 `timeout` + dmesg 校验。

### 14.4 零拷贝：RGA 输出 fd 直进 MPP 编码器 —— **成立**（推翻 §13.3）

`mpp_enc_zerocopy_probe.c`（E1）与 `hwpipe_probe.c`（全链路 E1）实测：

```
[E1] RGA buffer: fd=5 size=1179648
[E1] mpp_buffer_import(fd=5, size=1228800) ret=0x0 buf=0x...
mpp: mpp_buffer_mmap ... fd 5 map failed        ← 预期：DRM 句柄不可 mmap
mpp: mpp_buffer_get_ptr ... ret NULL from main   ← 预期且可接受：编码器只用 fd
[enc E1] import ok: ptr=(nil) fd=13 size=1179648 (零拷贝自 RGA 缓冲)
encoded frame 0 size 76358 ... [enc mode=1] pkts=30 bytes=193352 elapsed=322.0ms (~93.2 fps) -> PASS
```

**判据：** `mpp_buffer_import(MPP_BUFFER_TYPE_EXT_DMA)` 成功后，把导入的 `MppBuffer` 交给
`mpp_frame_set_buffer(frame, imported)`，VPU 直接对该 **RGA fd** 做 DMA 编码——**无整帧 CPU 拷贝**。
`mpp_buffer_get_ptr` 返回 NULL **不影响**（编码器经 fd 取数，不经指针）。

**E1 vs E2 对照：** E1（RGA fd 零拷贝）与 E2（RGA→MPP DRM 缓冲一次 memcpy）两条路 30 帧输出
**逐字节一致**（E1=E2=193352 字节，`memcmp` 相同）→ 零拷贝路径正确且等价，**生产优先 E1**。

### 14.5 全链路单进程实测（`hwpipe_probe.c`）

单进程内串起整条生产链（输入 `/tmp/rgb_1024x768.jpg`）：

```
[dec] MJPEG 1024x768 → NV16(MPP_FMT_YUV422SP), DRM 缓冲   elapsed 21.28 ms
[rga] NV16→NV12 blit ok (2.85 ms)      [src fd = MPP 解码输出 fd, 零拷贝]
[rga] 4-seg RGBA→NV12 box ok (6.48 ms)  RED=0xff564cff
[enc E1] RGA fd 零拷贝 import ok        -> pkts=30 bytes=193352 ~93.2 fps PASS
[enc E2] 进程内 DRM 缓冲(对照)          -> pkts=30 bytes=193352 ~94.1 fps PASS
=== RESULT === E1: PASS  E2: PASS
PRODUCTION: RGA box -> fd direct to MPP encode, no full-frame CPU copy
```

单路 1024×768 每帧硬件耗时 ≈ 解码 21ms + 转换 3ms + 画框 6.5ms + 编码 ~10ms（30 帧 322ms），
**远低于 1/30s≈33ms 预算的大部分环节**（解码+编码合计 ~31ms，画框 <10ms，余量给检测/IO）。
主机侧对 E1 产物 `ffprobe` = `h264/High/1024x768`；抽帧 PNG `evidence/ev2_pipeline_decoded.png`
确认**红框已烧入解码后像素**；`ffmpeg -c:v libx264 pipe_e1_full.h264 → .mp4` 封装成功
（1.0s / 30 帧 / 136KB）→ MP4 封装无问题。

### 14.6 生产推荐（取代 §3.4 旧"只能 CPU"结论）

**硬件管线在本板成立且零拷贝**，推荐优先级：

1. **首选：RGA + MPP 硬件管线（E1 零拷贝）**。链路与 §14.5 一致，全程无整帧 CPU 拷贝，
   CPU 只处理检测与少量元数据，给推理/IO 留算力。集成方式：C 服务进程（或 Python ctypes 封装
   MPP/RGA），帧在 MPP 解码 fd ↔ RGA fd ↔ MPP 编码 fd 间流转。
   - 颜色用 §14.3 公式 `word=0xFF<<24|U<<16|Y<<8|V`（真红=`0xFF564CFF`）；
   - 框 = 4 段 RGBA 条带 blit（本 librga 无 per-pixel alpha，不要走三端口）；
   - RGA 各调用 `mmuFlag=1` + `timeout`；CPU 写 mmap 缓冲后 `__clear_cache`。
2. **兜底：CPU 画框 + libx264（§5.1）**。兼容性最好、无需 C 集成；双路 CPU ~41% 仍有裕量。
   建议作为硬件管线不可用/回退路径，以及 P3 首版快速落地手段。

**两条路都满足 PRD"录像文件含矩形框"（A08）。** 选择取决于 V1 是否接受为画框引入 C 集成成本：
接受→硬件管线（更省 CPU）；不接受→CPU 路径（更快落地）。

### 14.7 待确认 / 风险

1. ~~多路/长时稳定性未测~~ → **P3 已测**：单路带框长跑 + 双路并发均通过；但
   **发现并修复 3 处长跑泄漏/耗尽**（MPP 池、RGA strip fd、MPP 解码 packet），详见 §14.8。
2. **MPP 1.4.0 清理期告警**（`not released`/`munmap_chunk`）：产物有效，但退出码非 0。
   P3 生产方案（已验证）：daemon 长驻不 create/destroy MPP 上下文；SIGTERM 收尾先停录像
   （ffmpeg 子进程先正常退出），再 `_exit(0)` 跳过 MPP/RGA 静态析构。
3. **老 ffmpeg `h264_rkmpp` 仍坏**（与 MPP 无关）：不要在生产用 ffmpeg rkmpp 滤镜；一律走 MPP C API。
4. **dmesg 周期性 `rga: req argument is inval`**（约每 60s）：未定位持有进程，与成功画框/编码无直接关系，
   低优先级；若 P3 观察到与 RGA 管线相关再查（§13 已记录）。
5. **本结论绑定具体固件**：结论针对本板 firefly 内核 4.4.194 + MPP `3fedc6cd` + RGA 3.02。
   换内核/系统（§9 方案 B）后 RGA/MPP 行为需重新验证（新版 librga 的三端口/alpha、`blend` 编码可能不同）。

### 14.8 P3 生产集成实测：长跑稳定性的 3 处隐藏泄漏/耗尽（2026-12-06）

§14 的 PoC 均为"跑几十帧即退出"的探针，未触发长跑问题。P3 把管线做成长驻 daemon 后，
下列 3 处逐一暴露并修复——**任何复用本板 MPP/RGA 的生产代码都必须避开**：

1. **MPP buffer 池 `mpp_buffer_get` 每帧新分配、归还后不复用**（最隐蔽）。
   每帧 `mpp_buffer_get` 取新 buffer、用完 `mpp_buffer_put`，表面引用计数正确，
   但 MPP 1.4.0 的 pool 不复用已归还的物理块 → `VmSize` 线性增长（解码 in+out、
   编码输出包三处叠加，实测 ~1MB/帧，daemon 稳态 ~33MB/s，1–2 分钟即 OOM）。
   probe 跑 80 帧同样可见 VmSize 增长（RSS 稳定，纯地址空间/DRM-CMA 侧）。
   **修法：固定 buffer + 轮转**——解码输入 1 个常驻、输出 NV16 2 个轮转（延迟一帧
   消费需 2 个）、编码输出包 3 个轮转；热路径完全不调 `mpp_buffer_get`。
   修后 60s+ 带框运行 VmSize/VmRSS 恒定。
2. **RGA `c_RkRgaFree` 每次泄漏 1 个 fd**（per-strip alloc/free 画框必踩）。
   画框若每条 strip 都 `c_RkRgaGetAllocBuffer`+`c_RkRgaFree`，`c_RkRgaFree` 并不
   `close` 之前 `c_RkRgaGetBufferFd` 返回的 fd → fd 线性泄漏（`rga_fdleak.c` 实测：
   60 次 alloc/free = +60 fd）。画框长跑（8s ≈ 464 条 strip）逼近 `ulimit -n`（1024）
   后 `pipe: Too many open files`，启动录像失败。
   **修法：固定 2048×8 / 8×2048 RGBA 条池**（覆盖 1024×768 全尺寸），整程零
   alloc/free；`rga_draw_strip` 用 src rect 从池裁出 `ew×eh`（纯色缩放无损）。
3. **MPP 解码成功路径漏 `mpp_packet_deinit`**。失败路径都 deinit 了，成功路径忘了；
   packet 持有 `in_buf` 的引用，不 deinit → in_buf 永不真正归还，与 (1) 叠加放大。

其余 P3 生产坑（非 §14 硬件结论范畴，一并记录，详见 docs/P3_ACCEPTANCE.md）：
- **录像不能用"raw 文件 + ffmpeg `-f h264` 读文件"**：ffmpeg 文件 demuxer 不 tail
  追加，读到当前 EOF 即判定输入结束退出（560KB raw 只产出 778B 空壳）。
  **改匿名管道 `-i pipe:0`**（父进程写、ffmpeg 读、关写端=EOF）；此设计还让
  `kill -9` 时内核关闭 daemon 写端 → ffmpeg 收 EOF 自行 finalize frag，无孤儿进程。
- **MPP SPS/PPS 在首帧就发出**：晚于首帧的 `start_rec` 流头无参数集
  （ffmpeg 报 `non-existing PPS`）。hwpipe 缓存 37B SPS/PPS，`start_rec` 时补写流头。
- **ffmpeg `-framerate 0`**：`r->fps` 必须在 `fork()` 前赋值（子进程 fork 后立即用），
  否则继承 0；输出名以 `.incomplete` 结尾须显式 `-f mp4`（扩展名猜格式失败）。
- **RGA 分配+绿色自检必须先于一切 MPP**：MppFrame/allocator 初始化先于 RGA 自检会
  破坏堆（自检读回全 0 / `free(): invalid pointer`）。顺序对齐 `hwpipe_live_probe.c`。
- **cconfig 数值解析**：`strtol(v, 0)`（base 0）才支持 `0xff2c9615` 十六进制；
  base 10 会静默解析成 0（曾导致"绿框自检全 0"的假故障——硬件路径其实正确）。


## 15. 第五轮实测：640×480 目标、AEP 控制自动化与 USB 链路陷阱（2026-12-06）

### 15.1 USB 链路质量是帧率最大变量（曾误判为 AEP）

**现象**：RGB（EP17WD）640×480 MJPG 帧率塌到 ~16 fps。

**误判过程**：最初把 15.7 fps 归因于 `exposure_auto_priority=1`（"置 0 后 29 fps"）。
实际排查发现该归因不成立——16 fps 与以下**全部**变量无关：

- AEP（=0/=1 同样 16）
- 分辨率（320×240 / 480×360 / 640×480 同样 ~16）
- 请求帧率（15/20/25/30 全请求，交付 ~14–16）
- 消费速度（紧循环 DQBUF / 每帧 sleep 4ms / `--no-pipeline` 纯 V4L2，全部 ~16）
- MPP 管线（`--no-pipeline` 与全管线帧率一致 → 瓶颈在采集层）

**真因**：RGB 的 USB 线接松。插紧后同链路：RGB ~28.5–28.9 / NIR ~28.9–29.7 fps。
期间链路状态多次在 16↔29 之间跳变，与物理插拔/触碰强相关。

**诊断特征（沉淀）**：帧率对一切软件变量（AEP/分辨率/请求帧率/消费模式/管线开关）
不敏感、只对链路物理状态敏感 → 查 USB 物理连接与协商速率
（`/sys/bus/usb/devices/*/speed` 应为 480Mbps），再看 by-id 路径是否漂移
（重枚举后 `/dev/videoN` 会变，本项目一律 by-id）。

### 15.2 AEP 真实增益（健康链路下 A/B）

| 配置 | RGB 640×480 raw V4L2 交付 |
|---|---|
| AEP=1（芯片默认） | ~26.6 fps |
| AEP=0 | ~28.5–28.9 fps |

AEP 有效但增益有限（~+2 fps）。PRD 据此要求生产启动**自动下发 AEP=0**：
`cameras.<cam>.controls.0x009a0903: 0`，petrel-pipe 在每次 `open()`（含断连重连、
USB 重枚举）后 `VIDIOC_S_CTRL` 逐条下发并读回确认，失败只告警不拒开
（另一相机可能没有该控制）。

### 15.3 内核 4.4 V4L2 控制按名查询不可用（bool 控制）

本机 kernel 4.4.194 的 `VIDIOC_QUERY_EXT_CTRL`：

- **按名查询只接受 int/menu 类控制**；AEP 是 bool → `EINVAL`。
- 按 ID 查询可用，但返回**人类可读名**（`Exposure, Auto Priority`），
  与 v4l2-ctl 显示的 programmatic 名不一致——按名匹配不可靠。
- 老 `VIDIOC_QUERYCTRL` 扫描只命中 14 个控制，漏掉 AEP。

**结论**：`controls` 配置段键名支持两种形式——`0x........`（hex 控制 ID，主路径）
与普通控制名（best-effort 按名解析）。AEP 用 ID `0x009a0903`
（= V4L2_CID_EXPOSURE_AUTO_PRIORITY，标准用户控制区，跨芯片稳定；
本机头文件未定义该宏）。下发/读回用遗留单数 `VIDIOC_S_CTRL`/`VIDIOC_G_CTRL`
（`v4l2_control{ id, value }`）——4.4 头文件没有 `VIDIOC_S_EXT_CTRL` 单数变体。

### 15.4 设备 v4l2-ctl 版本限制

设备 v4l2-ctl 过旧，**不支持逗号多控制**（`-c a=1,b=2` → `EINVAL`）。
自动化脚本/诊断必须逐条 `-c`，且设置后逐条 `-C` 读回验证
（`-C` 多控制同样会 `failed: Invalid argument`）。

## 16. 第六轮实测：V1.1 RTSP Probe-1（RGA 640×960 双 blit → MPP 硬编，2026-12-10）

**结论：PASS。** 640×960 NV12 上下 1:1 合成（RGA 3.02 双 `c_RkRgaBlit`，
dst 走 DRM prime fd）→ MPP H.264 High/100 CBR 2Mbps 15fps GOP30 硬编
（`mpp_buffer_import(MPP_BUFFER_TYPE_EXT_DMA)` 整程一次），300 帧 0 错误。

| 项 | 实测 |
|---|---|
| 双 blit 耗时 | 中位 **1.25 ms**（预算 66ms/帧） |
| 编码耗时 | 中位 **9.1 ms** |
| fd | f16 后 **恒 27**（热身后零增长；前 16 帧 +6 为 VPU 惰性初始化，非泄漏） |
| 合成正确性 | CPU 回读上半/下半 Y 值符合预期（blit 真实发生） |
| 码流 | H.264 High 640×960 yuv420p 15/1，ffprobe `nb_read_frames=302` 零告警 |

新增设备事实：
- 本机 RGA 走 **DRM allocator**（`/dev/dri/renderD128`；MPP 日志
  "NOT found ion allocator / found drm allocator"）——与 §14 的
  `EXT_DMA` import 路径同源，640×960 尺寸无新坑。
- 640×960 全偶数，RGA blit 无对齐问题（§14 的偶数对齐约束在此尺寸
  天然满足）。
- MPP 编码器 config 键名实测有效：`rc:fps_in_denorm`/`rc:fps_out_denorm`
  （非 `*_den`）、`h264:profile=100`（High）、`h264:cabac_en`、
  `h264:trans8x8`。

已知坑（probe 开发期踩中，生产 petrel-rtsp 实现须规避）：
1. CPU 填充 NV12 时 UV 平面是 **w*h/2 字节**（w*h/4 个交错对），
   按 w*h 字节写即越界 segfault。
2. 顺序：RGA 自检（真实 blit+回读）必须**先于** MPP init
   （§14 diag3 同坑）。
3. 退出时 MPP 1.4.0 析构 abort（R6）——生产长驻不 destroy 不受影响；
   测试程序统计输出后应 `_exit()`。

完整判据对照、fd 判据修正论证与 `rga_set_rect` 等 API 细节：
`docs/RTSP_PROBE_RESULTS.md` §Probe-1；源码 `probes/rtsp/probe1.c`
（复跑 `python3 probes/rtsp/run_probe1.py`）。
