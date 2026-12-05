# NPU (RK1808) 固件恢复手册

> 适用：Firefly RK3399Pro AIO（Petrel NVR 设备）
> 依据：2026-12-05 实测验证（见 §4 附录），非推断。
> 目标读者：任何需要在 NPU 固件损坏后恢复设备的人。

## 1. 架构事实（决定恢复可行性的三点）

1. **RK1808 是独立协处理器**，有自己独立的存储（flash）和启动链
   （MiniLoaderAll → uboot → trust → boot），与主机内核（4.4.194）解耦。
2. **主机对 NPU flash 的读写走 USB-DFU（Rockchip RKU / rockusb）**，
   由 `upgrade_tool` 驱动；`upgrade_tool` 只有 `WL`（WriteLBA）写命令，**没有读回命令**。
3. **RK1808 的 BootROM MaskROM 烧在芯片硅片里**，不依赖 flash 内容、不依赖 PCIe 链路。
   通过 GPIO 电源控制可以让 NPU 进入 MaskROM 的 USB-DFU 模式（Vid=0x2207, Pid=0x180a）。
   **因此任何 flash 写入损坏（部分写入、断电、写坏 MiniLoaderAll/uboot）都不会破坏恢复通道本身。**

## 2. 唯一不可逆项（已知悉并接受）

首次刷入 1.7.3 会**永久覆盖 RK1808 出厂存储内容**。出厂内容因无读回命令而无法备份。
此后 NPU 的"基线"就是 1.7.3，恢复 = 重刷 1.7.3。

## 3. 恢复步骤（NPU 不枚举 / 无响应时）

```sh
# 前置：root；/usr/bin 下为 firefly-3399pronpu-driver 1.7.3 提供的工具
# 若驱动包已被卸载，可从 wiki.t-firefly.com 重新获取（版本钉死 1.7.3）

# (1) 让 NPU 进入 MaskROM USB-DFU（GPIO 电源复位，vendor 自带序列）
sudo /usr/bin/npu_powerctrl -i        # gpio init
sleep 1
sudo /usr/bin/npu_powerctrl -o        # power up / reset
sleep 3

# (2) 确认 NPU 出现在 rockusb（MaskROM）
sudo /usr/bin/upgrade_tool ld
#   期望输出:
#   List of rockusb connected(1)
#   DevNo=1  Vid=0x2207,Pid=0x180a,LocationID=301  Mode=Maskrom
#   若为 connected(0)：检查 NPU 供电/排线（AIO 板上为板载 PCIe，通常为软件状态问题），
#   重复 (1) 一次；仍失败则联系硬件支持。

# (3) 重刷 4 个固件（PCIe 接口 NPU）
sudo /usr/bin/npu_upgrade_pcie MiniLoaderAll.bin uboot.img trust.img boot.img
#   该脚本自动执行: db(下载loader到RAM) -> td(等待) -> wl x3(写 uboot/trust/boot)
#   -> rs(run system) -> 写 pcie_deferred
#   日志: /tmp/npu.log；期望末行 "run system ok"

# (4) 验证
sudo systemctl restart npu-S11
/usr/bin/npu_transfer_proxy_pcie devices
#   期望: 0123456789ABCDEF    cfbc0c55    PCIE
```

## 4. 附录：2026-12-05 实测记录（本次勘察）

设备：Firefly RK3399Pro AIO，192.168.31.208，Ubuntu 18.04.5，内核 4.4.194

| # | 操作 | 结果 |
|---|------|------|
| 1 | 安装前 `npu_transfer_proxy_pcie devices` | 空（NPU 未上电） |
| 2 | `npu_powerctrl -i/-o`（root，未写 flash） | GPIO 4/10/11/54/55/56/32/35/36 操作成功 |
| 3 | `upgrade_tool ld`（复位后） | `Vid=0x2207,Pid=0x180a, LocationID=301, Mode=Maskrom`（usb 3-1） |
| 4 | `npu_transfer_proxy_pcie devices`（复位后，出厂 flash） | `0123456789ABCDEF  cfbc0c55  PCIE` |
| 5 | `apt-get install firefly-3399pronpu-driver=1.7.3` + 重启 | `/tmp/npu.log`：loader/uboot/trust/boot 全部 write ok，`run system ok` |
| 6 | 重启后 `npu_transfer_proxy_pcie devices` | `0123456789ABCDEF  cfbc0c55  PCIE` |
| 7 | `librknn_api.so`(1.7.5) `rknn_find_devices` | `n_devices=1 type=PCIE id=0123456789ABCDEF` |
| 8 | `rknn_init` yolov5s_relu_out_opt.rknn（7.4MB） | ret=0；API 1.7.5 / DRV 1.7.3 版本匹配 |
| 9 | 推理（640x640x3 uint8 随机输入） | e2e ≈100–119ms；`rknn_query(RKNN_QUERY_PERF_RUN)` NPU 段 ≈26.6ms；输出 3 张量正常 |

固件 MD5（firefly-3399pronpu-driver 1.7.3，`usr/share/npu_fw_pcie/`）：

```
d40795f5f4f15624ac8588637f12edb1  MiniLoaderAll.bin
89aa625bf0a3b515fe85085a280a1ed4  uboot.img
aa367f628db686be0403db1bf8f62277  trust.img
e8c8de5f18817f8f4e8d671c05bb15c0  boot.img
```

## 5. 回滚说明（准确口径）

- `dpkg -r firefly-3399pronpu-driver` + 重启：**只还原主机侧**（二进制/脚本/固件文件/systemd 单元）。
  RK1808 保留 1.7.3、不再被上电，主机功能不受影响。
- **不存在**"dpkg 卸载即恢复 NPU 出厂固件"的路径（出厂内容不可读回/不可重刷）。
- NPU 路线放弃 ≠ 主机损坏：视频管线（MPP/RGA/V4L2）与 NPU 完全独立。
