# EP17LM NIR IR 补光灯 — 控制项勘察结论

> 设备: EP17LM NIR (1871:0110), USB `1-1.2`, SN `ASPIREIR2105280141`, UVC 1.00
> 日期: 2026-12-12 (本会话)
> 结论:**IR 补光灯没有软件控制项** —— 固件声明的 5 个 UVC 扩展单元 vendor 控制
> 全部是**只读遥测 / 空操作按钮**,没有一个是 IR LED 的开关或亮度寄存器。

## TL;DR

| 问题 | 结论 |
|------|------|
| 能否通过 UVC vendor 控制开关 IR 灯? | **不能。** 5 个 selector 全部实测无效 |
| 灯是常亮吗? | 是。场景始终被照亮(AE 固定时整帧 YAVG ≈ 47,无控制可改变) |
| 灯由谁控制? | 相机固件内部自管理(可能按环境光自动调),对外只暴露只读状态 |
| 之前为什么全 ERR? | 三个叠加 bug:写错 unbind 目标 + selector 用 0 起算 + UVC 请求码写错 |
| 正确(且不打断流)的控制路径 | `UVCIOC_CTRL_QUERY` V4L2 ioctl —— 内核代我们发 USB 控制传输 |

## UVC 描述符事实

扩展单元(Extension Unit):
- `bUnitID = 3`
- GUID `7033f028-1163-2e4a-ba2c-6890eb334016`
- `bNumControl = 8`
- `bControlSize = 1`
- `bmControls(0) = 0x1f` = `0b0001_1111` → **bit 0–4 置位 → 5 个控制 → UVC selector 1–5**
  (内核 `uvc_ctrl_fill_xu_info`: `selector = bit + 1`,即 **1 起算**。)

视频: MJPEG 640x480, ISO EP1 IN。

## 控制映射(`ir_ctrl.c` 经 `UVCIOC_CTRL_QUERY` 读出)

| sel | len | GET_INFO | GET_CUR(当前值) | 可写字节(回读实测) | 性质 |
|-----|-----|----------|------------------|----------------------|------|
| 1   | 4   | 0x03 | `01 00 00 00`(会变) | 4 字节全写 | 触发/按钮(SET 后 GET 时 STALL) |
| 2   | 0   | **GET_LEN STALL** | (零长,无法经 UVCIOC 读) | — | **零长触发**;只能 raw usbfs 够到 |
| 3   | 11  | 0x03 | `00 00 00 01 15 16 05 00 00 00 00` | 仅 byte 0–1 | 只读遥测 |
| 4   | 11  | 0x03 | `00 00 00 01 15 16 05 00 00 00 00` | 仅 byte 0–1 | 只读遥测(与 sel3 同构) |
| 5   | 11  | 0x03 | `39 04 01 01 15 16 05 00 00 00 00` | byte 3–10(0–2 只读) | 只读遥测(`0x00010439` 计数) |

- 中间 `15 16 05 00` 在 sel3/4/5 里重复出现,且随时间漂移 → 共享的传感器/寄存器
  读出(曝光时长或帧时间戳之类),**只读自动更新**。
- 写字节实测(回读):写 `a0 a1 a2 …` 后,sel3/4 只回 `a0 a1`,sel5 回 `39 04 01 a3 a4…`
  → 固件对只读字节**拒绝写入**(部分拒绝),这正是"全写 0"实验可能漏掉真正 LED 字节的原因。
  所以最终实验**只翻转各控制真正可写的字节**。

## 亮度实验(AE 固定,整帧 YAVG)

关键点:**必须关掉自动曝光**(`exposure_auto=1` manual,`exposure_absolute=157`)。
否则 IR 一变 AE 会补偿,整帧亮度看不出变化(第一轮实验全无效就是因为 AE 开着)。

对每个控制的**真正可写区域**做 原值 / 0 / ff 三态翻转,每态采 24 帧:

| 控制 | 翻转字节 | ON | ZERO | MAX | 结论 |
|------|----------|----|----|----|------|
| sel3 | 0–1 | 47.0 | 46.9 | 46.8 | 无变化 |
| sel4 | 0–1 | 47.0 | 46.8 | 46.8 | 无变化 |
| sel5 | 3–10 | 47.9 | 46.7 | 46.6 | 无变化 |
| sel1 | 按钮 press `01 00 00 00` ×2 | 47.1 | 47.1 | 47.7 | 无变化 |
| sel2 | 零长触发(raw)×2 | 48.8 | 48.9 | 48.7 | 无持久变化;逐帧 flash 测试亦无瞬变 |
| vendor device-IN (0xC1) req 0x00–0x14 | — | 全部 **STALL**(-EPIPE) | | | 无响应 |

**没有任何控制能改变场景亮度 ≥ 1 gray。** 结论成立:IR 灯不受这 5 个 vendor 控制管辖。

## 为什么之前"全 ERR"(根因,供以后避坑)

初始 raw-usbfs 枚举所有控制都 ERR,是**三个独立 bug 叠加**:

1. **写错 unbind 目标**。之前往
   `/sys/bus/usb/drivers/uvcvideo/1-1.2:1.0`(每接口**目录**)写 → "Is a directory",
   uvcvideo 从未真正释放接口,于是所有控制传输 EINVAL。
   **正确**:写驱动级 `unbind` 文件:
   ```sh
   echo 1-1.2:1.0 | sudo tee /sys/bus/usb/drivers/uvcvideo/unbind
   echo 1-1.2:1.1 | sudo tee /sys/bus/usb/drivers/uvcvideo/unbind
   ```
2. **selector 用了 0 起算**。bmControls bit 0–4 → UVC selector **1–5**,不是 0–4。
   探 selector 0 → STALL。
3. **UVC 请求码写错**(早期迭代用了 `0x03/0x04`)。内核头
   `/usr/include/linux/usb/video.h` 定义:`UVC_SET_CUR=0x01 GET_CUR=0x81
   GET_MIN=0x82 GET_MAX=0x83 GET_RES=0x84 GET_LEN=0x85 GET_INFO=0x86 GET_DEF=0x87`,
   `bRequestType = 0xA1`(IN | class | interface)。

## 正确的(不打断流)控制路径 —— `UVCIOC_CTRL_QUERY`

内核 uvcvideo 把扩展单元控制暴露成 **V4L2 ioctl `UVCIOC_CTRL_QUERY`**
(`<linux/uvcvideo.h>`:`_IOWR('u', 0x21, struct uvc_xu_control_query)`)。
**已绑定该接口的 uvcvideo 驱动替我们发 USB 控制传输**,所以:
- **不用 unbind uvcvideo、不用 raw usbfs、不用停服务、流可保持运行**;
- 这是 `v4l2-ctl` user control 的同一条路。

`struct uvc_xu_control_query { u8 unit; u8 selector; u8 query; u16 size; u8 *data; }`,
对 unit=3、selector=1..5、query=GET_CUR(0x81)/SET_CUR(0x01) 等即可。

**唯一够不到的**: sel2(零长)。内核懒初始化要 `GET_LEN` 才能注册该控制,而它对
sel2 STALL → 内核从不注册 → `UVCIOC_CTRL_QUERY` 也够不到。sel2 只能 raw usbfs
(`ir_trigger.c`,需 unbind + 停服务)。实测 sel2 触发是空操作。

## 工具(已入库)

| 文件 | 用途 | 是否需 unbind |
|------|------|----------------|
| `scripts/hwprobe/ir_ctrl.c` | **主工具**:经 `UVCIOC_CTRL_QUERY` 读写 XU sel 1–5。子命令 `info`/`get`/`set`/`zero`。 | 否,流可运行 |
| `scripts/hwprobe/ir_vendor.c` | 只读 vendor device-recipient IN 探测(0xC1 req 0x00–0x14),确认 vendor 面为空。 | 否 |
| `scripts/hwprobe/ir_trigger.c` | raw-usbfs 触发零长 selector(sel2)。 | **是**(stop 服务 + unbind) |
| `scripts/hwprobe/ir_ledfield.sh` | 决定性实验:AE 固定下翻转各控制可写区域,测整帧 YAVG。 | 否(停 pipe 采帧即可) |

设备上编译:`gcc -O2 -o /tmp/ir_ctrl scripts/hwprobe/ir_ctrl.c`。

## Fallback(既然没有软件控制)

1. **物理遮挡** —— 黑胶带/遮光片盖住 IR LED,做暗场对照测试。
2. **问厂商** —— 描述符 GUID(`7033f028-…`)是 C-ASPIRE/EP17LM 模组私有协议标识;
   向 C-ASPIRE 或 EP 模组厂商要 IR LED 寄存器地址或配套工具。
3. **硬件断电** —— 若 IR LED 走独立于 USB VCC 的电源轨,可单独断电;否则它硬接 USB
   供电,只能拔相机。
4. **RGB 单目测试** —— 用 EP17WD RGB(无 IR)做纯可见光测试(该相机当前未插,见下)。

## 状态与恢复

- 所有 NIR 实验结束都把 XU 控制恢复原值、`exposure_auto` 恢复为 3(auto)。
- raw-usbfs 实验(`ir_trigger.c`)后须 rebind uvcvideo 并重启服务:
  ```sh
  echo 1-1.2:1.0 | sudo tee /sys/bus/usb/drivers/uvcvideo/bind
  echo 1-1.2:1.1 | sudo tee /sys/bus/usb/drivers/uvcvideo/bind
  sudo -n systemctl start petrel-pipe-nir petrel-detector-nir
  ```
- **收尾验证(2026-12-12)**: 4 个 petrel 服务全部 active、NRestarts=0、NPU
  `0123456789ABCDEF cfbc0c55 PCIE` 健康、无残留测试进程。
- **注意**: RGB 相机(EP17WD,USB `5-1`)**当前物理断开**(不在 USB 树里,by-id 只有
  NIR)。`petrel-pipe-rgb` 在重连循环(每 ~16s `open … No such file`)。这是**独立于本次
  NIR 工作**的线缆/相机问题(上一次会话就发生过,重插后恢复)—— 需**重插 USB 线**。
  本次 NIR 实验只动过 `1-1.2`,未触碰 `5-1`。
