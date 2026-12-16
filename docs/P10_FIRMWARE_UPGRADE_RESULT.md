# P10 整镜像升级结果 —— 20.04/r240 已上线，MPP 1.5.0 假设被证伪，1.4.0 基线移植成功

日期：2026-12-15/16（刷写 + 恢复 + 验证）
分支：local/p0
关联：FIRMWARE_AIO_U2004_R240_INSPECTION.md（勘察）、P10_PREFLASH_STATE_20261215.md（刷前快照）

## 1. 做了什么

1. 全量备份到宿主 `firmwares/backup-preflash-20261215/`（/opt/petrel、systemd units、1.4.0 MPP/VPU .so、soak 证据、incident 日志）
2. `upgrade_tool UF` loader 模式刷写 `AIO-RK3399PROC_Ubuntu20.04-r240_v1.4.2e_231222.img`（用户手动执行）
3. 新系统恢复：`/opt/petrel` + 8 个 service 部署、Python 3.8 依赖（numpy 1.17.4 / yaml 5.3.1）、NPU 驱动 1.7.1→1.7.3（apt 仓库最新）、MPP 回装 1.4.0 .so、librga 2.2.0→2.1.0-1（bionic SoC 匹配版）、ntfy 用户 + 服务、time-sync timer、soak sampler 重启

## 2. 最终生产配置（已验证）

| 项 | 版本 | 备注 |
|---|---|---|
| OS | Ubuntu 20.04.6 focal | overlayroot 仍在（lower=/root-ro, upper=/userdata/rootfs_overlay，改动持久） |
| 内核 | **4.4.194 #4 (2023-12-21, HEAD 1510ccff)** | 与 MPP 1.5.0 同 SDK 出厂 |
| MPP/VPU | **1.4.0 .so（md5 1e32b296…）+ 原始 vpu（28c3ac72…）** | 磁盘实际；dpkg 元数据仍显示 1.5.0-1firefly2（已知不匹配）；`apt-mark hold` ×3 |
| librga | 2.1.0-1（bionic firefly-rk3399-repo） | 2.2.0-1 与内核 rga2 builtin 驱动 ioctl 不匹配（unknown ioctl cmd） |
| NPU 驱动 | firefly-3399pronpu-driver 1.7.3（仓库最新） | RK1808 独立 PCIe，proxy + 固件 1.7.3；npu-S11 service |
| rknn_api | /usr/lib/librknn_api.so **1.6.0** | 实测可用：真实模型 init=0、全帧推理 13.5ms；**不需要** rknnlite 1.7.5 wheel（旧系统那份已在刷写中丢失，且非必需） |
| Python | 3.8.10 | 纯 ctypes 绑定（rknn_bind.py 候选路径命中 /usr/lib/librknn_api.so，服务 LD_LIBRARY_PATH=/usr/lib），无需 wheel 重装 |
| MPP 1.5.0 备份 | /usr/lib/aarch64-linux-gnu/librockchip_mpp.so.0.bak-15.0 + vpu 同 | 如需再试 |

## 3. 关键结论（P10 假设裁决）

### 3.1 MPP 1.5.0 在 2023 新内核上**同样 SEGV** —— 勘察假设被证伪

- 旧内核（4.4.194 #1 2021）：1.5.0 编码器 SEGV（已记录）
- 新内核（4.4.194 #4 2023）：1.5.0-1firefly2 编码器**首帧 SEGV**，petrel-rtsp（不依赖相机）复现，确定性 rc=139
- 崩溃点：`mpp_enc: send header for set cfg change input/format/color` 之后（编码器首帧出图前）
- 根因推断：r240 SDK 的 MPP 1.5.0 userspace 与 **4.4 系内核 rk_vcodec** 的 mmap/DRM 路径不匹配**依然存在**——2023 内核只是同基线重构建（#4），不是主线升级，驱动接口未变。"镜像内核与 MPP 配套出厂"仅对 Firefly 自己的 5.x 系 SDK 内核成立，对 4.4 系不成立
- **硬规则更新**：本设备任何 4.4.194 内核上**禁止**装 MPP 1.5.0（1.5.0-1firefly1 / 1.5.0-1firefly2 均 SEGV）

### 3.2 MPP 1.4.0 在 2023 新内核上**验证通过**

- 换回 1.4.0 .so + 原始 vpu 后：RTSP 编码器 `enc ready 640x960 CBR 2000kbps 15fps GOP1`、`SPS/PPS ready`、12s 跑满 182 帧 `enc ok/err=182/0`，RC=0
- 6 服务全部 active、NRestarts=0（10:04 验证窗口）
- RTSP cycle60s：`encode ok/err=895/0, blit 900/0, 15.0fps, sync_diff avg=52ms max=83ms p99=83ms`（恢复初期 p99 偏高，因 pipe 刚起）
- 结论：**1.4.0 是本设备当前内核基线下的最新可用 MPP**；1.5.0 无修复价值（同 SEGV），唯一升级路径 = 5.x 内核 SDK（另立项）

### 3.3 NPU：系统 1.6.0 rknn_api 直接可用（重大修正）

- 勘察阶段误判"需要 rknnlite 1.7.5 wheel"：实为 rknn_init 测试签名错误（单参 vs 四参）导致的假象 `Alloc buffer failed 2.2GB`
- 正确签名 + 真实模型：`rknn_init rc=0`，输入 [640,480,3]、3 路输出 dims 与模型规格逐维吻合（[80,60,255,1]/[40,30,255,1]/[20,15,255,1]），int8 量化 zp/scale 正常
- 生产验证：detector 真实场景 `person n=1 npu=13ms`（rgb/nir 双路），事件/录像/入队链路全通
- DRV banner 1.6.0 与驱动包 1.7.3 版本号不同属正常（API 库版本 vs 固件/proxy 包版本），握手成功

### 3.4 RGA：2.1.0-1 为 SoC 匹配版，green-selfchk 旧标定失效（已知限制）

- 2.2.0-1（20.04 镜像出厂）→ `rga2: unknown ioctl cmd / enable iommu flag` → RkRgaInit FAIL
- 2.1.0-1（bionic 仓库）→ 握手成功，相机视频**颜色完全正常**（RTSP 抓帧人眼验证：RGB 自然色 / NIR 灰阶 / 水印 / 检测框均正确）
- green-selfchk `Y=101 U=101 V=79`（期望 150/44/21）：该自检测 RGBA→YUV 叠加路径（画框/水印），与真实相机 MJPG→NV16→NV12 路径不同；旧标定基于 librga 3.02 full-range BT.601，2.1.0-1 色度约定不同。**不影响生产画面**；画框/水印叠加色待后续视觉确认（若偏色只需调 hwpipe.c 叠加源色值，一行级改动）

### 3.5 内存泄漏问题：未解决（P10 范围外，如实记录）

- MPP 1.4.0 逐帧泄漏是 userspace 问题，换 OS/内核不修复；guard（~300MB 自重启）仍在
- 新基线 soak sampler 已重启（/var/tmp/petrel-soak/samples.jsonl，300s 采样），2023 内核 + 1.4.0 的泄漏速率将积累新证据
- 长期修复仍需：5.x 内核 SDK（MPP 主线）或 RTSP 软编降级

## 4. 未决事项

| # | 事项 | 状态 |
|---|---|---|
| 1 | **设备间歇性掉线**（本次第 3 次：旧系统 2 次 + 新系统恢复收尾时 1 次，每次 10-15 分钟后自行恢复） | 待用户查电源/USB/散热；非刷机引入 |
| 2 | green-selfchk 标定 + 画框/水印叠加色视觉确认 | 待办（低优先） |
| 3 | NAS 离线期间同步队列积压（pending=4, nas=down） | 待 NAS 恢复，自动消化 |
| 4 | 24h 干净 soak（新基线） | 待设备稳定后开窗 |
| 5 | A16/A22/A23/A24/A28 回归（新系统） | 待 soak 窗口一并跑 |
| 6 | dpkg 元数据（1.5.0）与磁盘 .so（1.4.0）不匹配 | 已知，hold 保护，不动 |

## 5. 回退路径（如需）

- 旧系统不可一键回退（未做 18.04 全量 dd，用户决策放弃）；数据/配置全部在宿主备份，20.04 上按备份重建即为当前状态
- MPP 1.5.0 .so 备份在设备上（.bak-15.0），但**禁止换回**（SEGV，见 §3.1）
- 整机回退 = 重刷 18.04 镜像（需重新获取）或保留 20.04 现状（推荐）
