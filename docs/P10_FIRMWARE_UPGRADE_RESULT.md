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

## 4. 2026-12-17/18 全新重刷 + 重部署（"恢复 Ubuntu 20.04" 轮次）

用户恢复出厂 20.04 固件后整系统重部署。本轮挖出并修复了 3 个独立故障，设备
最终全栈恢复（9 服务 active，detector 双路 13ms 检出，RTSP 零错误）。

### 4.1 故障 A（14:18 整机自动重启）：`.so.1` soname 链指错 → MPP 1.5.0 被实际加载

- 现象：恢复部署后 pipe-rgb/nir、rtsp、ntfy 全部 SEGV 崩溃循环（NRestarts 178+），
  detector 拿不到帧 → 60s INIT WATCHDOG → 14:18:13 P8.8 `AUTO REBOOT invoked`（journal 实锤）
- 根因：**本次恢复把 1.4.0 放进 `librockchip_mpp.so.0`，但二进制 NEEDED 的是
  soname `librockchip_mpp.so.1`**（dpkg 布局 `.so -> .so.1`）。`.so.1` 符号链接
  仍指向 1.5.0 备份（`.so.0.bak-15.0`），进程实际加载 1.5.0 → 4.4.194 内核下
  编码器首帧确定性 SEGV。日志版本串 `8a85dc5d 2022-03-14`（1.5.0）与磁盘 md5
  （1.4.0 `1e32b296`）对不上，据此定位
- 修复：`librockchip_mpp.so.1 -> librockchip_mpp.so.0`、
  `librockchip_vpu.so.1 -> librockchip_vpu.so.0`（overlay upper 持久，重启存活）
- **硬规则补充**：本设备替换 MPP/VPU .so 时**必须同时改 `.so.1` 符号链接**
  （改 `.so.0` 文件本身无效——loader 按 soname `.so.1` 解析）。12/16 验证通过
  的部署隐含了这一步，本次 fresh flash 恢复遗漏才暴露

### 4.2 故障 B（当晚 3 次硬挂死）：相机 MJPG 解码错误风暴 → SoC 卡死

- 现象：16:02 / 16:37 / 16:58 三次 boot 在 1-54 分钟内整机失联（ping/ARP 全无），
  需手动断电重启
- 证据（19:57 boot 的 `journalctl -b -1`）：journal 于相机 `jpegd EOI marker not
  found` 解码错误风暴中**戛然而止**，无 panic 无 shutdown 序列 = 典型 SoC 硬挂死；
  崩溃前 2 秒 RGB 相机 `usb 5-1: error -71`（USB 掉线）。19:57 boot 还抓到一次
  `vpu_reset+0x38` 内核 call trace（rk-vcodec "1 task not return, reset
  hardware" → `cut here`）——**相机 USB 掉线 → VPU 喂数异常 → 4.4 内核 VPU 驱动
  reset 路径崩溃**，是 4.4.194 内核驱动 bug
- 修复（用户操作，实证有效）：**交换两路相机的 USB 口**（by-id 按序列号寻址，
  配置零改动）。交换后 boot（20:02 起）相机 EOI 速率归零、`usb 5-1 -71` 归零，
  存活时间从 1-54 分钟 → 2h+。结论：原口（ehci hub 口）对 RGB 相机的 MJPG 流
  容错差；xhci 口干净
- 显示器关联（用户观察）：关显示器（DP 睡眠）与挂死相关；拔 HDMI/保持亮则无此
  问题。与 4.4 内核 DRM/DP 电源路径问题吻合，**运行建议：显示器保持亮或拔线，
  不要让其进入 DP 睡眠**
- P10 未决事项 #1（"间歇性掉线待查电源/USB/散热"）**关闭**：根因 = 相机 USB 口
  + 4.4 内核 VPU/DRM 缺陷，非电源/散热（散热与电源均为原配正常件，用户确认）

### 4.3 故障 C：ntfy 二进制截断

- 现象：`/usr/local/bin/ntfy` 启动即 SEGV（rc=139，零输出）
- 根因：设备侧 curl 下载中断，装上的是 **19MB 截断文件**（完整 v2.38.4 arm64
  = 75,438,680 字节）。重下载 + md5 校验（`67a9c8b5…`）+ 安装后 `active`，
  `/v1/health = {"healthy":true}`。坏文件留档 `/usr/local/bin/ntfy.old-corrupt`

### 4.4 NPU 修正认知 + 芯片级自愈 watchdog（新增）

- **修正**：NPU **不是坏的**。多 boot 实测 `rknn_init rc=0`、
  `devs: [('PCIE', …)]`、`infer 13.4ms`、detector 双路 `person n=1 npu=13ms`。
  12/17 早期"95s 测试挂死"的 boot 恰是 NPU 固件下载异常的那批（`npu_acm` USB
  回退口 10s 一次重枚举 = RK1808 芯片复位循环）。PCIe 路径正常时一切健康
- 真实行为：**间歇性 hang**（init >60s 或 infer >15s），P8.8 整机重启是原兜底
  （2h+ 运行中出现 1-2 次，每次整机重启 2-3 分钟）
- 新增 `petrel-npu-watchdog`（`src/npu/npu_watchdog.py` +
  `deploy/systemd/petrel-npu-watchdog.service`，deploy.sh 已纳管）：
  10min 周期独立 rknn 探活（真实模型 + 4 参 rknn_init）；hang 时**先芯片级
  恢复**——`sudo /usr/bin/npu-init`（RK1808 电源循环 + 固件重下载，~1min，
  该脚本每次开机都跑、幂等、恒 exit 0）+ 重启双 detector，不动相机/编码
  管线；30min 内 3 次芯片级恢复失败 → 交还 P8.8 整机重启兜底（不改变原有
  安全边界，只把恢复粒度从"整机"细化到"NPU 芯片"）。日志
  `/var/tmp/petrel-npu-watchdog.log`，状态 `fails.json` 持久
  `/var/tmp/petrel-npu-watchdog/`
- 实测：部署后 2 个心跳周期 `healthy=True NPU TEST OK`，期间 detector 持续
  检出（人站机前时 `person n=1 npu=13ms` 双路），无整机重启

### 4.5 最终服务矩阵（2026-12-17 20:43，boot 20:02 起 41min，全绿）

| 服务 | 状态 | 备注 |
|---|---|---|
| petrel-pipe-rgb / -nir | active NR=0 | 交换 USB 口后 EOI≈0 |
| petrel-detector-rgb / -nir | active | 双路 `person n=1 npu=13ms` 实测 |
| petrel-ctrl / -rtsp | active NR=0 | `encode ok/err=35999/0`，15fps 640x960 |
| petrel-ntfy | active | v2.38.4 完整二进制，health OK |
| petrel-soak-sampler | active | 300s 采样正常 |
| petrel-npu-watchdog | active | 新增，心跳 healthy |
| petrel-time-sync.timer | active | |

RTSP 抓帧人眼验证（交换口后）：RGB 自然彩色 / NIR 灰阶 / 水印时间戳正确，
画框色正常 —— §3.4 遗留的"画框/水印叠加色视觉确认"一并关闭。

### 4.6 运行建议（20.04 基线长期项）

1. 显示器保持亮或拔 HDMI，**不要进入 DP 睡眠**（4.4 内核 DRM/DP 电源缺陷）
2. 相机保持交换后的口位（RGB→xhci，NIR→ehci hub）
3. MPP 维持 1.4.0 + `.so.1` 链指向 `.so.0`（§4.1 硬规则），hold 三件套不变
4. NPU 偶发 hang 由 watchdog 芯片级自愈；如 30min 内 3 次恢复失败才整机重启
5. 24h 干净 soak 待本 boot 累计 ≥24h 后开窗（soak-sampler 已在积累）

## 5. 未决事项

| # | 事项 | 状态 |
|---|---|---|
| 1 | ~~设备间歇性掉线~~ | **已关闭**（§4.2：相机 USB 口 + 4.4 内核 VPU/DRM 缺陷，交换口后消失） |
| 2 | green-selfchk 标定 + 画框/水印叠加色视觉确认 | **已关闭**（§4.5 抓帧确认画框色正常；selfchk 标定仍低优先可跳过） |
| 3 | NAS 离线期间同步队列积压（pending=4, nas=down） | 待 NAS 恢复，自动消化 |
| 4 | 24h 干净 soak（新基线） | soak-sampler 运行中，待本 boot ≥24h 开窗 |
| 5 | A16/A22/A23/A24/A28 回归（新系统） | 待 soak 窗口一并跑 |
| 6 | dpkg 元数据（1.5.0）与磁盘 .so（1.4.0）不匹配 | 已知，hold 保护 + §4.1 `.so.1` 链规则，不动 |
| 7 | NPU 间歇 hang 的根治（5.x 内核 SDK / Firefly 咨询 RK1808 PCIe 稳定性） | 芯片级 watchdog 已兜底（§4.4）；根治另立项 |

## 5. 回退路径（如需）

- 旧系统不可一键回退（未做 18.04 全量 dd，用户决策放弃）；数据/配置全部在宿主备份，20.04 上按备份重建即为当前状态
- MPP 1.5.0 .so 备份在设备上（.bak-15.0），但**禁止换回**（SEGV，见 §3.1）
- 整机回退 = 重刷 18.04 镜像（需重新获取）或保留 20.04 现状（推荐）
