# Firefly AIO-RK3399PROC Ubuntu20.04 r240 v1.4.2e 固件镜像勘察（只读，未刷）

> 状态：**勘察完成，未刷写，未写入设备**。本文档是决策依据，不是执行记录。
> 结论先行：这是**完整 OS 镜像**（Rockchip RKFW 容器），内核与 MPP 1.5.0 是**配套**的
> 2023 新构建——刷了大概率能解决 **MPP 1.5.0 SEGV**；但**没有任何证据表明它修复了
> 逐帧内存泄漏**（当前真正的生产痛点），且会**回退 RK1808 NPU 驱动**（1.7.3/1.7.5 → 1.7.1），
> 并抹掉全部 userdata 需要完整重部署。**建议暂不刷写**，保留 MPP 1.4.0 + MEM LEAK GUARD
> 作为当前生产基线；把本次刷写作为一个**独立里程碑（P10：整镜像升级）**，由用户决策 +
> 刷后跑泄漏实测 soak 来判定，而不是当作"泄漏修复"来盲刷。

---

## 1. 文件身份

| 项 | 值 |
|---|---|
| 原始包 | `firmwares/AIO-RK3399PROC_Ubuntu20.04-r240_v1.4.2e_231222.7z`（596,440,639 B） |
| 解出镜像 | `firmwares/AIO-RK3399PROC_Ubuntu20.04-r240_v1.4.2e_231222.img`（2,628,119,000 B） |
| 头魔数 | `52 4b 46 57 66` = `RKFWf`（Rockchip 固件容器，非裸盘 / 非 MBR / 非 GPT） |
| 镜像性质 | **完整 OS 镜像**：loader + uboot + trust + boot + rootfs + userdata |
| 内核文件 | `Image-4.4.194`（2023-12-21 构建）+ `rk3399pro-firefly-aioc.dtb` |
| rootfs | **明文未压缩 ext4**（strings 可直接读到完整 Ubuntu 20.04 用户空间 / dpkg status / apt 源） |

> 注：`RKFW` entry 表是 Rockchip 私有格式，用通用 struct 偏移解析不出干净的
> 分区偏移（本仓库无官方 `rkImageMaker`/`upgrade_tool`）。但 rootfs 明文，
> 所有**决策关键字段**（内核串、MPP 版本、NPU 驱动版本、apt 源、overlayroot）
> 均已从明文直接提取，不依赖 entry 表解析。分区边界只影响刷写时刻，不影响本决策。

---

## 2. 与当前设备的逐项对照（决定性证据）

### 2.1 内核

| | 设备当前 | 镜像内 |
|---|---|---|
| 版本串 | `Linux firefly 4.4.194 #1 SMP Tue Aug 10 22:27:53 CST 2021` | `Linux version 4.4.194 (liangkd@tchip-server15) (HEAD: 1510ccff63a5… fix) #4 SMP Thu Dec 21 17:50:42 CST 2023` |
| 判定 | 2021-08 构建 | **同一 4.4.194 基线，但 2023-12 重构建**，HEAD 提交名带 `fix` |

- 与文件名 `r240` 一致（Rockchip 2023 SDK 线）。
- **SEGV 关联**：此前 MPP 1.5.0 SEGV 的根因是"MPP 1.5.0 userspace（firefly1）↔ 旧 2021
  4.4.194 `rk_vcodec` 驱动"不配套。镜像把 **MPP 1.5.0（firefly2）与 2023 新内核配套**出厂——
  这正是解决 SEGV 的组合。✅（静态上"配套"成立，但 vcodec 具体修复内容无法从 strings 证实，
  需刷后实测。）

### 2.2 MPP / VPU 库版本

镜像内 `/var/lib/dpkg/status`（明文）：

```
Package: librockchip-mpp1    Version: 1.5.0-1firefly2   Status: install ok installed
Package: librockchip-vpu0    Version: 1.5.0-1firefly2   Status: install ok installed
Package: librockchip-mpp-dev Version: 1.5.0-1firefly2   Status: install ok installed
```

| | 设备当前 | 镜像内 |
|---|---|---|
| 包元数据 | `librockchip-mpp1 / -vpu0 = 1.5.0-1firefly1`（hold，但 `.so.0` 已手工回退为 1.4.0） | `1.5.0-1firefly2`（比崩溃的 **firefly1** 又高一个修订号） |
| 实际 `.so.0` | 1.4.0（md5 `1e32b296…`，工作基线） | 1.5.0（随 2023 内核配套） |

- **SEGV**：镜像的 1.5.0-**firefly2** + 2023 内核，是官方配套，比当初崩溃的 firefly1+2021
  内核组合可靠得多。刷后 MPP 1.5.0 应能正常起编码器。✅
- **内存泄漏（当前真痛点）**：这是 MPP 编码器逐帧 RSS 增长（1.4.0 上 +3.4~+8.7 MB/h，
  靠 MEM LEAK GUARD ~300MB 自重启兜底）。**镜像里没有任何字符串/包证据表明
  1.5.0-firefly2 修复了该泄漏。** 泄漏是否被修，只有刷后跑编码器 soak 实测 RSS 曲线才能判定。❓

### 2.3 RK1808 PCIe NPU 驱动 / 运行时

| | 设备当前 | 镜像内 |
|---|---|---|
| NPU 驱动包 | `firefly-1808npu-driver`（`DRV: 1.7.3`，build 2023-07-08） | `firefly-3399pronpu-driver` **Version 1.7.1** |
| RKNN 运行时 | `librknn_api.so` **1.7.5** | `/lib/librknn_api.so`（版本串未独立暴露，随 1.7.1 驱动线） |

- ⚠️ **回退风险**：镜像 NPU 驱动 **1.7.1 比设备当前的 1.7.3 / 1.7.5 更旧**。刷写会把当前
  唯一"基本稳定"的 NPU 子系统（infer hang 频率可控、无整板死机）降级，可能引入新的 NPU 行为变化，
  需重新验证 RK1808 上电、`librknn_api` 加载、现有 `.rknn` 模型推理。
- 设备 DTB 含 `PCIE_RK1808_OPTIMIZATION`，镜像 DTB 亦为 `rk3399pro-firefly-aioc`，硬件匹配。✅

### 2.4 用户空间 / Petrel 兼容性

| | 设备当前 | 镜像内 |
|---|---|---|
| OS | Ubuntu 18.04 (bionic) | **Ubuntu 20.04 (focal)** |
| Python | **3.6.9**（Petrel 全栈 + cp36 `rknnlite`） | **3.8**（rootfs 内 `python3.8` / `libpython3.8`） |
| apt 源 | `firefly-rk3399-repo bionic` | `firefly-ubuntu-repo focal` + `firefly-rk3399-repo/ffgo` |
| overlayroot | 有（`PARTLABEL=userdata`） | 有（明文出现 7 处 overlayroot 引用） |
| 持久化 | `/opt/petrel` + 配置 + 模型 + 同步 DB + systemd units 全在 **userdata** | 刷写会**抹掉 userdata** → 全部丢失，需完整重部署 |

- ⚠️ **Petrel 重部署成本**：
  - Python 3.6 → 3.8，需换 **cp38 `rknnlite`**、重装整个 Python 依赖栈（numpy/opencv/systemd 绑定等）。
  - `.rknn` 模型是 RK1808 硬件级，**不随 Python 版本变**，理论上 cp38 runtime 可加载同一模型，
    但需实测（模型 provenance 见 `MODEL_PROVENANCE.md`）。
  - `/opt/petrel`、`config.local.yaml`、`credentials.local.yaml`、`data/state/sync_queue.db`、
    `models/`、所有 `petrel-*.service`、自定义脚本——**全部在 userdata，刷后归零**。

---

## 3. 四判据裁决

| 判据 | 结果 | 依据 |
|---|---|---|
| ① 内核更新 + 配套 `rk_vcodec`（修 SEGV） | ✅ 大概率 | 2023-12 的 4.4.194 重构建 + MPP 1.5.0-firefly2 官方配套；vcodec 具体修复无法静态证实 |
| ② RK1808 NPU 驱动存在 | ✅ 有 / ⚠️ **回退** | `firefly-3399pronpu-driver 1.7.1` < 设备当前 1.7.3/1.7.5 |
| ③ MPP/VPU 与内核配套 | ✅ | 1.5.0-firefly2 ↔ 2023 内核成对出厂 |
| ④ **修复当前生产痛点（MPP 逐帧泄漏）** | ❓ **无证据** | 镜像内无任何泄漏修复的字符串/包证据；只有刷后 soak 能判定 |
| Petrel 兼容 / 重部署成本 | ⚠️ 高 | Python 3.8 换栈 + 全部 userdata 归零 + 完整回归 + 重跑 soak |

**净结论**：镜像技术上是"可用的整镜像"（配套内核+MPP，能解除 MPP 1.5.0 SEGV 这条路），
但它**不是"泄漏修复"**——对当前真正在兜底的生产问题没有已验证收益，同时确定带来
NPU 驱动回退与全量重部署成本。**收益未证实 + 成本确定 + 有回退**，不满足"现在就刷"的条件。

---

## 4. 建议

1. **当前不动**：维持 **MPP 1.4.0（`/usr/lib/aarch64-linux-gnu/librockchip_mpp.so.0`，
   md5 `1e32b296…`）+ MEM LEAK GUARD** 作为生产基线；保留现有 40.1h soak 证据与
   RTSP intra-join / 弱网 / ctrl 僵尸任务修复。继续让 soak 长跑，作为泄漏速率 / NPU hang
   频率 / RTSP 稳定性的长期证据。
2. **不现在刷写**。本镜像定位为**可选里程碑 P10（整镜像升级到 Ubuntu 20.04 / r240）**，
   触发条件（满足才做）：
   - 用户明确要追求"MPP 1.5.0 正式化"或"内核/MPP 整线升级"，而非只修泄漏；
   - 且接受 NPU 驱动 1.7.1 回退并愿重新验证 RK1808；
   - 且排出一整天做全量备份 + 刷写 + 重部署 + 回归 + 24h 泄漏实测 soak。
3. 若 P10 触发，**第一验证目标是泄漏**：刷后先空载/轻载跑编码器，观察 `petrel-pipe-*`
   与 `petrel-rtsp` 的 RSS 是否仍逐帧上涨。若 1.5.0-firefly2 仍泄漏 → 升级白付成本，
   回退预案必须就位（见 §5 备份即回退锚点）。

---

## 5. 刷写前备份清单（备好未执行；回退锚点）

> 目的：刷后若 NPU 回退 / 泄漏未修 / Petrel 不兼容，可把设备还原到当前生产基线。
> 全部从设备拉到本地（本机有 `/mnt/D` 空间），落盘后再谈刷写。

```
# 拉取到本地 ./firmwares/backup-<date>/
/opt/petrel/                          # 全量：bin/src/config/data/models
/etc/systemd/system/petrel-*.service  # 全部服务单元
/etc/apt/sources.list.d/firefly-rk3399.list
/opt/petrel/credentials.local.yaml    # NAS/凭据（敏感，本地保管不入库）
/usr/lib/aarch64-linux-gnu/librockchip_mpp.so.0   # 当前 1.4.0 工作 .so（md5 1e32b296…）
/etc/os-release  /proc 无关           # 记录当前 uname -a / dpkg -l 快照
# 另：记下当前 MPP hold 状态、gop:1 / bitrate_kbps:2000 / poll_interval_ms:250 配置值
```

**回退锚点**：本地已握有 1.4.0 `.so.0`（md5 `1e32b296…`）与 `/var/tmp/mpp-upgrade/rollback/`
备份——即使刷了新镜像，只要把 Petrel C 编码器组件 + 1.4.0 `.so` + 配置 + 模型搬回去，
即可在新系统上重建当前生产行为（前提是新内核下 1.4.0 `.so` 仍兼容，需实测）。

---

## 6. 刷写 / 重部署 / 回归清单（P10 触发时用）

### 6.1 刷写（Rockchip 整镜像，**非 dd 裸盘**）
- 镜像是 `RKFW` 容器 → 用 **Rockchip upgrade_tool（Linux）/ RKDevTool（Windows）**
  在 **loader 模式**刷写，**不要 `dd`**（头非 MBR/GPT，直接 dd 会破坏 loader/uboot 布局）。
- 刷前把设备进 loader（Recovery/Loader 键或 `reboot loader`，视 Firefly AIO-C 具体方式）。
- 刷写会重写 loader+uboot+trust+boot+rootfs，**userdata 归零**。

### 6.2 重部署
1. 起 focal 系统，确认 `uname -a` = 2023 4.4.194、`librockchip-mpp1=1.5.0-1firefly2`。
2. 验证 NPU：`lspci | grep 1808`、`librknn_api` 加载、`rknn_demo` 跑通、现有 `.rknn` 推理正常
   （**确认 1.7.1 驱动不回退行为**）。
3. 换 **cp38 `rknnlite`**，重装 Petrel Python 依赖栈（按 `MODEL_PROVENANCE.md` / 部署文档）。
4. 还原 `/opt/petrel` + 配置 + 模型 + systemd units + 凭据。
5. 验证 MPP 1.5.0：起 `petrel-pipe-rgb/nir` + `petrel-rtsp`，确认**不再 SEGV**（编码器 init 正常）。

### 6.3 回归（对齐 A16/A22/A23/A24/A27/A28）
- **泄漏实测（P10 首要）**：编码器 soak ≥24h，画 `petrel-pipe-*` / `petrel-rtsp` RSS 曲线，
  对比 1.4.0 基线（+3.4~+8.7 MB/h）。**泄漏是否消失 = P10 是否成立的核心判据。**
- RTSP 弱网 / tinyCam 回放、VLC Android、悬浮窗（A22/A23/A24）。
- 双路 RGB/NIR pipe 连续采集（A16）、检测器推理 + NPU hang 频率（对比 1.7.5 基线）。
- NAS 同步（ctrl 僵尸任务修复是否随代码迁移保留）。
- MEM LEAK GUARD 是否还需要：若泄漏已修，可评估调高/移除 guard。
- 24h soak 收尾（A27 重新判定）。

### 6.4 回退预案
- 任一回归项失败（尤其 NPU 回退不可接受 / 泄漏未修）→ 用 §5 备份把设备还原到
  1.4.0 + guard 基线，P10 判定为"升级不成立"，归档结论。

---

## 7. 附：勘察命令（可复现）

```bash
cd firmwares
IMG=AIO-RK3399PROC_Ubuntu20.04-r240_v1.4.2e_231222.img
xxd "$IMG" | head                        # RKFW 头
strings -n 8 "$IMG" | grep -aE 'Linux version [0-9]' | sort -u   # 内核串
grep -aboE 'Package: (librockchip-mpp1|librockchip-vpu0|firefly-3399pronpu-driver)' "$IMG" \
  | while IFS=: read o _; do dd if="$IMG" bs=1 skip=$o count=120 2>/dev/null | tr -d '\0' | grep -aE '^(Package|Version):'; done
strings -n 6 "$IMG" | grep -aiE 'firefly-3399pronpu|firefly-ubuntu-repo focal|Image-4.4.194|rk3399pro-firefly-aioc.dtb'
strings -n 4 "$IMG" | grep -aoE 'python3\.[0-9]+|libpython3\.[0-9]+' | sort | uniq -c | sort -rn | head
```
