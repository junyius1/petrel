# 事故记录 —— apt 安装 gcc/cmake 连带升级 Rockchip MPP/VPU 到 1.5.0（2026-12-18）

## 现象

部署 V1.3 预缓冲版 `petrel-pipe` 后，`petrel-pipe-rgb/nir` 在 MPP 编码器
初始化后 **~200ms 内 SEGV**（systemd `status=11`），陷入 restart loop
（2 分钟 NRestarts 涨到 29）。前台旧二进制正常，新二进制必崩。

## 定位

1. 前台新二进制 40s 稳定 → 排除"新代码在 systemd 环境必崩"。
2. `journalctl` 显示崩溃点在 `send header for set cfg change` 之后（编码器
   init 末尾）。
3. 查库：**`librockchip_mpp.so.1 -> librockchip_mpp.so.0.bak-15.0`**
   （MD5 `ebd384...`，MPP **1.5.0**），符号链接时间戳 = 事故前几分钟。
   `.so.0`（MD5 `1e32b296...`，MPP 1.4.0 known-good，见
   `INCIDENT_NPU_FAILURE_2026-12-11.md` 记录）完好。
4. `dpkg -l` + `/var/log/dpkg.log` 坐实：**当天 `apt-get install gcc make
   cmake` 连带把 `librockchip-mpp1` / `librockchip-vpu0` /
   `rockchip-mpp-demos` 从 1.4.0 升到 1.5.0-1firefly2**（gcc 构建链的依赖）。
5. 旧进程没崩 = 内存里已加载 1.4.0 的 inode；新进程加载 1.5.0 → SEGV。
   与 P2 时代结论一致：**本 kernel 4.4.194 下 MPP/VPU 必须 1.4.0**。

## 处置

- `ln -sf librockchip_mpp.so.0 librockchip_mpp.so.1`（恢复 1.4.0，MD5 核对）
- `ln -sf librockchip_vpu.so.0  librockchip_vpu.so.1`（VPU 同样被翻，一并恢复）
- `dpkg --set-selections` 将 4 个 rockchip 包置 **hold**
  （`librockchip-mpp1 / -dev / librockchip-vpu0 / rockchip-mpp-demos`）
- 恢复后新二进制前台 25s + 服务 100s 稳定，NRestarts 归零，RTSP/录像正常。

## 教训（规则）

1. **本设备禁止无审计的 `apt-get install` / `apt upgrade`**：构建工具链需求
   用 `apt-get install --no-install-recommends <精确包名>`，装前
   `apt-get -s` 过一遍将升级的包清单，凡 rockchip/firefly 包一律排除并
   手动处理。
2. **任何 apt 操作后必须核对硬件库基线**：
   - `librockchip_mpp.so.1` → `.so.0`，MD5 `1e32b296e4bbaf123c582246dd78adb4`
   - `librockchip_vpu.so.1` → `.so.0`，MD5 `28c3ac72c7dde16b56ff5a655cf1b37d`
   - `ntfy` MD5 `67a9c8b5b0828e1dc91e0578eb649b5f`
3. 相关 rockchip 包已 hold；如未来确需升级 MPP/VPU，必须先在新 kernel/
   环境验证编码器 init 不 SEGV（P2 的 `1.5.0 crash loop` 结论未推翻）。
