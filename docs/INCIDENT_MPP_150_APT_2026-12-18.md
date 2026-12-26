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

## 复发记录（2026-12-26）

**第二次同一根因**：12-25 15:08 `apt install iperf3`（firefly 发起，装 iperf3/
libsctp1/libiperf0，**未动 rockchip 包且 4 包 hold 仍在**），但同刻
`librockchip_mpp.so.1` / `librockchip_vpu.so.1` 符号链接又被翻到 `.bak-15.0`
（MD5 `ebd384...`）。dpkg.log 该事务无 rockchip 包操作记录——翻转来源未坐实，
**hold 只防 dpkg 重 unpack 升级，防不了符号链接被其它路径翻走**。

现象同第一次（pipe/rtsp SEGV 重启循环、detector 断 socket、重启设备无效），
且首次排查走了弯路：基线核对只比 `librockchip_mpp.so.0` 的文件 MD5
（`1e32b296` 完好），而程序经 `.so.1` 加载，链接被翻照样"核对通过"——
**核对必须解析符号链接后的有效文件**（`md5sum $(readlink -f ...so.1)`）。

处置同第一次：`ln -sf` 两个 `.so.1` 指回 `.so.0`，重启 3 服务，RTSP/录像恢复。

**根治（2026-12-26 合入 main）**：`deploy/hwlib-guard.sh` +
`petrel-hwlib-guard.{service,timer}`（timer 每 5 分钟）——核对符号链接解析后
有效 MD5，失配自动 `ln -sf` 指回并重启 pipe/rtsp（带 25s 稳定观察），
`.so.0` 基线文件本身损坏则 CRITICAL 不动手。deploy.sh 安装并首跑一次。
教训 #2 的核对口径更新为：**有效 MD5 = `md5sum $(readlink -f $LIB/xxx.so.1)`**。

## 教训（规则）

1. **本设备禁止无审计的 `apt-get install` / `apt upgrade`**：构建工具链需求
   用 `apt-get install --no-install-recommends <精确包名>`，装前
   `apt-get -s` 过一遍将升级的包清单，凡 rockchip/firefly 包一律排除并
   手动处理。
2. **任何 apt 操作后必须核对硬件库基线（核对符号链接解析后的有效文件）**：
   - `md5sum $(readlink -f /lib/aarch64-linux-gnu/librockchip_mpp.so.1)`
     必须 = `1e32b296e4bbaf123c582246dd78adb4`
   - `md5sum $(readlink -f /lib/aarch64-linux-gnu/librockchip_vpu.so.1)`
     必须 = `28c3ac72c7dde16b56ff5a655cf1b37d`
   - `ntfy` MD5 `67a9c8b5b0828e1dc91e0578eb649b5f`
   - 只比 `.so.0` 文件名 MD5 不够（2026-12-26 复发即漏在此）；
     `petrel-hwlib-guard.timer` 每 5 分钟自动执行同一核对 + 自愈。
3. 相关 rockchip 包已 hold；如未来确需升级 MPP/VPU，必须先在新 kernel/
   环境验证编码器 init 不 SEGV（P2 的 `1.5.0 crash loop` 结论未推翻）。
