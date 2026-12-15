# P10 刷写前状态快照（2026-12-15 ~20:35 CST）

> 整镜像升级 AIO-RK3399PROC Ubuntu20.04/r240 v1.4.2e 之前的设备状态与备份清单。
> 刷写会抹掉 overlayroot userdata + 全部服务，本文 + `firmwares/backup-preflash-20261215/` 为回退锚点。
> **尚未刷写；设备未写。**

## 1. 新事件：19:16 重启后 USB 相机消失（刷机前必须记录）

- 设备于 **2026-12-15 19:03–19:16 一次干净 systemd shutdown + 重启**（`last`：`shutdown system down 4.4.194 Tue Dec 15 19:03 - 19:16 (00:12)`；`uptime -s = 2026-12-15 19:16:01`）。非 OOM、非内核 panic。
- 重启前（17:35–19:03 会话）双路相机在 USB 总线、pipe 正常。
- 重启后 **USB 相机从总线消失**：
  - `ls /dev/video*` → No such file
  - `ls /dev/v4l/by-id/` → No such file
  - 板内 USB host 仅剩 `1-1`（MTT USB2.0 hub）+ `5-1 vid=2207 pid=1005 mfg=rockchip prod=rk3xxx`（异常 Rockchip 设备，身份待定）。
  - ASPIRE EP17WD RGB / NIR 相机均未枚举。
- 结果：`petrel-pipe-rgb` / `petrel-pipe-nir` 进入 **SEGV 崩溃循环**（`NRestarts=1773`，2s/次）。
  - 崩溃点：MPP 编码器 init **成功**（`hwpipe ready ... OK`、`mpp_enc_v2: send header...`）→ 随后 `v4l2cap: open /dev/v4l/by-id/...: No such file or directory` → **SEGV**。
  - **根因判定 = 缺相机**：petrel-pipe 在"相机打不开"路径上空指针，而非 MPP 编码器。
  - 旁证：**MPP 1.4.0 编码器本身正常**——`petrel-rtsp` 同用 MPP 编码器，`encode ok/err=58500+/0`、15fps 稳定，RSS ~19MB 无泄漏迹象。detector/ctrl 均 active。
- 这是相机/USB 硬件问题（重启后未重新枚举），**不是 MPP 回归**。若重启/重插相机恢复，可先复确认；否则 P10 刷机顺带换内核，相机能否恢复需刷后验证。

### MPP `.so` 版本↔banner 对照（本次实测，纠正早期记录）
| 文件 | md5 | 内置 banner | dpkg 版本 |
|---|---|---|---|
| 磁盘 `.so.0`（= 工厂 `/root-ro` = rollback 文件） | `1e32b296…` | `3fedc6cd` zouxf **2020-10-23** | 1.4.0 |
| `x15/.../librockchip_mpp.so.0` | （1414000 B） | `49f29006` Jeffy Chen **2021-08-04** `[drm]: Add mmap flag detection` | 1.5.0 |

- 1.5.0 的 "Add mmap flag detection"（DRM buffer/mmap 检测）正是当年 1.5.0 SEGV 根因，与设备 4.4.194(2021-08) `rk_vcodec` 不配套。
- 磁盘当前为 1.4.0（3fedc6cd），与工厂一致，正确。
- `librockchip_vpu.so.0` 磁盘 `28c3ac72…`(2021-08) vs 工厂 `/root-ro` `f90045ff…` —— **磁盘 vpu 与工厂不一致**，待确认是否也是 1.5.0 残留（不影响本次崩溃判定，RTSP 正常）。

## 2. 备份清单（宿主 `firmwares/backup-preflash-20261215/`，均已校验）

| 文件 | 大小 | 说明 |
|---|---|---|
| `petrel-backup-opt.tgz` | 61.4 MB | `/opt/petrel` 全量（bin/src/config/models/data/state） |
| `petrel-backup-sysd.tgz` | 4 KB | 8 个 `petrel-*.service` |
| `petrel-backup-etc.tgz` | 239 B | `firefly-rk3399.list` + hosts |
| `petrel-backup-manifest.txt` | — | 内核/dpkg/关键 md5 清单 |
| `so-librockchip_mpp-1.4.0.so.0` | 1215608 B | **回退关键** 1.4.0 MPP（md5 `1e32b296…` 已核） |
| `so-rollback-1.4.0` | 1215608 B | 同上（冗余副本，md5 一致） |
| `so-librockchip_vpu-original.so.0` | 60152 B | 磁盘 vpu（md5 `28c3ac72…`） |
| `deb-mpp-1.5.0-firefly1` | 491556 B | 1.5.0 包（证据留存） |
| `petrel-soak-sampler.py` / `restart-mon.sh` | — | 监控脚本 |
| `soak-samples.jsonl`(1.25MB) / `soak-window.txt` / `temps.log` | — | 40.1h soak 证据 |
| `incident-*.txt` ×6 | — | 19:16 重启 + 崩溃循环 + 相机消失证据 |

> ⚠️ 备份在**宿主 D 盘**，刷机失败/成功都不随设备丢失。设备侧 `/var/tmp` 全部已拉取。

## 3. 刷写阻塞点（当前无法直接刷）

1. **板子不在 loader 模式**：现仍跑正常 OS（SSH 通、服务 active）。`upgrade_tool` 需板子在 **MASKROM/loader**（host 侧枚举 `2207:3304` 或 `2207:3505`）。宿主 USB 当前 **无 2207 设备**，`upgrade_tool LD` = `rockusb connected(0)`。
   - → 需**物理操作**：按住 RECOVERY/BOOT 键 + 重新上电/插 USB-C，让板子进 loader。沙箱无法代做。
2. **宿主 root/USB 权限**：`upgrade_tool` 直开 `/dev/bus/usb/*`（`root:root 664`）。沙箱用户 `junyius-ai` 非 root，`sudo` 需密码（无交互密码），`pkexec` 需 GUI polkit 代理（无头不可用）。
   - → 需宿主提供 **root/sudo**（供我执行并校验），或由用户**亲自在宿主跑** upgrade_tool（我给精确命令序列）。

## 4. 就绪的刷写命令序列（loader 模式 + root 到位后）

```
# 宿主，root，工具目录 firmwares/Linux_Upgrade_Tool_v2.4
cd firmwares/Linux_Upgrade_Tool_v2.4
./upgrade_tool LD                      # 期望: 出现 2207:3505 / 3304
# 整镜像（RKFW 容器）走 UF，工具自动解包刷全部分区：
./upgrade_tool UF ../AIO-RK3399PROC_Ubuntu20.04-r240_v1.4.2e_231222.img
# （或按工具 readme 分步：CD 选设备 → DI -l/-b/-k/-s ... → RUN）
```
刷后：eMMC 重分区（boot/recovery/rootfs/userdata 全新）→ 首次进 OS → 按 `P10` 清单重部署 Petrel + 验证相机/NPU/RKNN/MPP 1.5.0-firefly2 + 24h soak。

## 5. 回退锚点（P10 失败时）
- 备份 `petrel-backup-opt.tgz` + 1.4.0 `.so`（`so-librockchip_mpp-1.4.0.so.0`）。
- 但 **整镜像刷写无"卸载"式回退**：userdata/rootfs 已抹，只能**重新刷回旧镜像**（需另备旧版 18.04 整镜像）或按本文档重部署到 20.04 镜像上。
- → 若要保留"一键回退 18.04 旧系统"能力，**刷前需另存一份当前 18.04 整镜像**（设备 eMMC `mmcblk1` 全量 dd），当前未做。
