# HARDWARE_COMPATIBILITY.md — RK3399Pro 硬件调查报告

**阶段：** 第二阶段（硬件调查）+ 2026-12-05 追加第三轮 RGA/MPP 硬件画框 & 零拷贝编码实测（§13）
**目标设备：** Firefly RK3399Pro AIO（`192.168.31.208`，SSH user `firefly`）
**调查方式：** 全部通过 SSH 远程执行；以只读命令为主，辅以 3 组短时非破坏性实测（采集测试仅写 `/tmp`，测后已清理；未安装/卸载任何包，未改动系统组件）
**调查日期：** 2026-08-20（设备 uptime 16h+）；2026-12-05 追加 RGA/MPP 探针实测
**探测脚本：** `scripts/hwprobe/`（probe_broad / probe_deep / probe_cam_dual / probe_poc_drawbox / probe_poc2 / probe_poc3，可重复执行；RGA/MPP 专项见 `scripts/hwprobe/rga_poc/` + run_rga_poc.py / run_rga_diag.py / run_rga_evidence.py）

---

## 0. 结论摘要（TL;DR）

| # | 结论 | 证据 |
|---|---|---|
| C1 | **NPU 在当前系统上完全不可用**：设备树无 NPU 节点、无驱动、无 /lib/modules（无法加载任何内核模块）、无 RKNN 运行时 | §3.1 |
| C2 | **VPU 硬件编码器（h264_rkmpp）在当前 ffmpeg 下不可用**（firefly 定制 ffmpeg 4.1.4 的 rkmpp 编码器与内核 vcodec 驱动不匹配，所有编码尝试失败） | §3.2 |
| C3 | **CPU 软件编码完全够用**：双路 1024×768@30fps + drawbox 画框 + drawtext 文字 + libx264 同时运行，6 核 CPU 总占用 ~41%，温度 42.8°C，内存富余 | §5 |
| C4 | **双路摄像头 1024×768 MJPG@30 并发实测通过**：纯采集 40s 各 1200/1200 帧零丢帧；全链路 30s 各 ~900/900 帧 | §4 |
| C5 | **矩形框生产路径只能由 CPU 画**（drawbox/drawtext 滤镜实测可用并已抽帧验证写入 MP4）。RGA 修正结论（2026-12-05 实测）：RGA2 **具备** color fill 能力，默认路径因驱动 DMA 映射失败而静默不写；`mmuFlag=1` 时**小尺寸（≤~640×480）可真实写像素**（走 swiotlb bounce，非零拷贝）；**全分辨率（1024×768）fill 会耗尽 1MB swiotlb 池 → 内核挂死 + watchdog 重启**；且 RGA fd 无法被 MPP 导入做零拷贝编码。**RGA 不能承担全帧画框生产路径** | §3.3, §5.2, §13 |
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

### 3.2 VPU 硬件编码 —— **当前 ffmpeg 下不可用**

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

**判定**：编码侧走 **libx264 软编**（实测性能见 §5，裕量充足）。这是 Petrel V1 的既定路线，不依赖 VPU。

### 3.3 RGA / GPU —— RGA 能画小框（mmuFlag=1），但不能承担生产画框（2026-12-05 修正）

- **RGA 2.0**（内核驱动 `RGA_GET_VERSION:3.02`）：`/dev/rga` 存在，`librga.so.2.0.0` + `/usr/include/rga` 头文件齐全。2026-12-05 第三轮实测（`scripts/hwprobe/rga_poc/`）修正早期"RGA 不能画框"的结论：
  1. **RGA2 有 color fill 能力**（驱动源码 `color_fill_mode` 确认），可以 `c_RkRgaColorFill` 在 NV12 上填任意矩形 → 空心框 = 4 段 fill 组合；
  2. **默认路径静默失败**：librga 2.0.0 不置 `mmuFlag` 时，驱动报 `Fix it please enable iommu flag` / `rga2_get_img_info fail` / `RGA2 : DMA buf copy error`，`c_RkRgaColorFill` 返回 0 但**像素完全没变**（读回校验）——根因是本板 RGA 设备树节点无 `iommus`（无 SMMU），且无 `/dev/ion*`、无 dma_heap、`swiotlb=1` 仅 1MB bounce 池；
  3. **`mmuFlag=1` 小尺寸可用**：置 `rga_info_t.mmuFlag=1` 走 swiotlb/CPU bounce 路径后，320×240 NV12 的 4 段 fill 真实写出（`rga_fill_evidence.c` PASS，证据图 `rga_poc/artifacts/rga_fill_evidence_320x240.ppm`；注意：本驱动 NV12 fill 实际只写 Y 平面为 0、UV 保持原值，框呈黑色而非红色，属驱动行为，不影响"能画框"判定）；
  4. **全分辨率不可行且危险**：1024×768 NV12 ≈ 1.18MB > 1MB swiotlb 池，`mmuFlag=1` 下反复 fill **挂死内核并触发 watchdog 重启**（`rga_diag4.c` 实测）。**安全上限 ≤ ~640×480**；
  5. **RGA → MPP 零拷贝不通**：MPP 无法 mmap/import RGA 分配的 DMA fd（`mpp_buffer_mmap ... map failed` + assert 崩溃），且 MPP 编码器本身在本板不可用（§3.2/§13.4）→ "RGA 画框 + MPP 硬编"这条免 CPU 路径整体不成立。
  用途修正：RGA 在本板**只能**用于小尺寸/缩略图的 fill 类操作（如缩略图标记），**不能**作为全帧 1024×768 检测框生产画框引擎。
- **GPU Mali G51**：DRM 节点齐全、devfreq 在管。可 GLES 画框，但 GPU→CPU 读回像素路径复杂、为画几个框引入 EGL 不值得。**不用**。

### 3.4 结论：画框走 CPU（回答"能否用硬件画 YOLO 矩形框"）

**生产路径上不能（硬件路径已实测排除），也不需要。** 逐加速器排除（2026-12-05 后）：NPU 只推理且当前镜像不可用（§3.1）、VPU 只编码且本板 VPU 编码已证实不可用（§3.2/§13.4）、RGA 有 fill 能力但默认路径静默失败 + `mmuFlag=1` 仅限小尺寸 bounce 路径 + 全分辨率会挂死内核 + 无法零拷贝进 MPP（§3.3/§13）、GPU 读回成本高。行业标准做法（含 Rockchip 官方 AI 流水线）就是 **CPU 在解码后的像素上画框 → 交编码器**。实测证明这条路在本设备完全成立：

- `drawbox`、`drawtext` 滤镜可用（DejaVu 字体存在）；
- 画框内容**真实写入 MP4 像素**（`ffprobe` + 抽帧 PNG 验证，§5.2）；
- 单帧画框+文字耗时远小于 1/30s（§5.1 双路 60fps 全链路仍有 59% CPU 余量）。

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
7. h264_rkmpp 是否可用更新版 ffmpeg 修复——未验证（静态编译 ffmpeg 5/6 arm64 + MPP 的可行性 P3 评估，V1 默认不依赖）。

## 12. 下一阶段输入（P0 → P3）

1. P0：方案 A 落地（apt 改源 + 基础包 + pip 引导 + 依赖清单锁定）；再查一次设备在跑进程。
2. P1：双路采集服务化（by-id 识别 + 独立进程/任务 + 断线重连 + 帧统计），复测 §4.3 作为基线。
3. P2：CPU 路线 YOLO（ONNX Runtime，YOLOv5n，抽帧 2–5fps 可配），实测单/双路 FPS 与延迟。
4. P3：画框管线定案——ffmpeg 滤镜链烧框（§5.1 模板）+ 坐标映射（检测输入分辨率 → 录像分辨率）+ 抽帧解码验证（PRD §5 强制）。

硬件画框/零拷贝编码路径已由第三轮实测排除（§13），P3 直接按 CPU 画框 + libx264 定案。

---

## 13. 第三轮实测：RGA 硬件画框 & MPP 零拷贝编码（2026-12-05）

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

### 13.5 结论（对 Q1/Q2 的最终回答）

- **Q1：部分成立、生产不可用。** RGA2 有 color fill，`mmuFlag=1` 时 **≤~640×480 小尺寸**可真实写像素（swiotlb bounce，非零拷贝，有 CPU 代价）；默认路径静默失败；**1024×768 全帧 fill 会挂死内核（watchdog 重启）——安全上限 640×480，全分辨率画框不可行**。
- **Q2：不成立。** RGA fd 无法被 MPP mmap/import；且 MPP 编码器本身因驱动不匹配不可用。**"RGA 画框 + MPP 零拷贝硬编"的免 CPU 路径在本板不存在。**
- **生产路径维持不变**：CPU 在解码后的像素上画检测框（ffmpeg drawbox/drawtext 或进程内像素操作）→ libx264 软编（§5 实测裕量充足：双路 1024×768@30 全链路 CPU ~41%）。§5.1 模板即 P3 定案基础。
- **安全红线（后续实验必须遵守）**：本板禁止对 >640×480 的 NV12 缓冲使用 `mmuFlag=1` RGA 操作；MPP 编码器探针单次数帧 ≤ 少量帧并带 `timeout`，避免 VPU 侧长挂。

### 13.6 对本报告既有结论的修订

| 原结论 | 修订 |
|---|---|
| C2「h264_rkmpp 在当前 ffmpeg 下不可用」 | 升级为「VPU 硬编在本板完全不可用（ffmpeg 与 MPP C API 双路实测失败，根因 MPP↔vcodec 驱动不匹配）」 |
| C5 / §3.3「RGA 不能画框」 | 精确化为「RGA 默认路径静默失败；`mmuFlag=1` 小尺寸可 fill（bounce，非零拷贝）；全分辨率不可行且会挂死内核；RGA→MPP 零拷贝不通 → 生产画框走 CPU」 |
| §11.7「h264_rkmpp 可否用新 ffmpeg 修复——未验证」 | 已可关闭：问题在 MPP↔内核驱动层，换 ffmpeg（h264_rkmpp 同样经 MPP）无益；若未来要硬编，需 Firefly 出 MPP/vcodec 匹配版本或升级内核+系统（同 §9 方案 B 风险级） |
