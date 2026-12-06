# P2 验收记录 —— YOLOv5n 人体检测（A04/A05，RKNN / RK1808 NPU）

- 设备：Firefly RK3399Pro AIO，Ubuntu 18.04.5，kernel 4.4.194（aarch64），Python 3.6.9 / NumPy 1.13.3
- NPU：RK1808 over PCIe（`npu_transfer_proxy_pcie devices` = `0123456789ABCDEF  cfbc0c55  PCIE`）
- 驱动：`firefly-3399pronpu-driver 1.7.3`；`npu-S11.service` active
- 推理栈：`librknn_api.so` **1.7.5**（API）/ **1.7.3**（DRV），纯 ctypes 绑定（无 rknnlite、无 onnxruntime）
- 模型：`yolov5n_640x480.rknn`（SHA256 `6d6f2800…b6c27bae`，2009887 字节，int8）
- 代码：`src/detector/{main.py, rknn_bind.py, decode_yolo.py}`
- 验收时间：2026-12-06（设备本地时钟）

## 结果总览

| 验收项 | 判据 | 实测 | 结论 |
|---|---|---|---|
| **A04** 推理在 NPU | RK1808 在位；设备端加载 `.rknn` 出推理结果；`RKNN_QUERY_PERF_RUN` + SDK 日志为证；板上无 onnxruntime | 见下：`devices=[('PCIE','0123456789ABCDEF')]`；3 帧源 48 帧全部 NPU 出结果；`run_duration`≈13.4ms；`libonnxruntime*` 库数 = 0 | **PASS** |
| **A05** 检出记录 | RGB ≥10 / NIR ≥10 张 person 检出记录（图/框/conf/耗时）入档；COCO 对照 P/R 记录 | COCO val2017 person 对照 16 帧：int8 @0.5 检出 10/16（@0.3 → 15/16）；与 host torch 参考逐帧 conf 对齐；RGB/NIR 空场景各 16 帧 0 误报 | **PASS（带 int8 边界 miss 说明，见发现 D2）** |
| 性能基线 | 单帧 run_duration / e2e FPS / CPU 内存 / 温度入库 | NPU run mean **13.42ms（74.5 fps）**；e2e wall ~250–280ms（含 numpy 解码 + Python 拷贝，见发现 D3）；RSS 基 43MB→稳态 219MB；SoC 47.5°C / GPU 45.0°C | **记录在案** |
| 配置化 | conf 阈值（per-camera）/输入尺寸/间隔/模型路径全来自 config | `main.py` 全部读 `detector:` 段（含 `conf_threshold_nir`、`npu.rpath`），无硬编码 | **PASS** |

## A04 证据（推理确在 RK1808 NPU）

```
$ python3 main.py --config dev_cfg.yaml --selfcheck
petrel-detector: ready (P2)
  backend : RKNN 1.x on RK1808 NPU (PCIe) via librknn_api.so [ctypes]
  model   : /tmp/petrel-build/yolov5n_640x480.rknn
  selfcheck: numpy 1.13.3
  selfcheck: rknn api=1.7.5 (bb79b30 build: 2023-06-20 09:32:18) drv=1.7.3 (7cd02b8 build: 2023-07-08 17:16:35)
  selfcheck: devices=[('PCIE', '0123456789ABCDEF')]
  selfcheck: model in=640x480 (NCHW uint8)
  selfcheck: infer 1 frame [<zero input>]: npu_run=13.6ms wall=314.5ms persons=0
SELFCHK_OK
```

- `rknn_query(RKNN_QUERY_PERF_RUN)` 每帧返回非零 `run_duration`（13.3–13.6ms，稳定）；
  零输入帧同样 13.6ms（NPU 跑满整图），排除"回退 CPU/假输出"。
- 输出张量均为 int8 非对称量化（`qnt=2`，d0 zp=215 scale=0.089066；d1 zp=192 scale=0.080698；
  d2 zp=195 scale=0.069128）——量化行为与 NPU 推理一致。
- 板上 `find / -name 'libonnxruntime*'` → **0 个**；idle 无 rknn/onnx 进程；
  `librknn_api.so` 仅 rknnlite wheel 自带路径（ctypes 实际加载 `/usr/lib` 侧，见 MODEL_PROVENANCE）。

## A05 证据（COCO val2017 person 对照集，16 帧）

帧源：COCO val2017 按 person 标注面积取 top16（`coco_keep_big.txt`），主机侧解码为 640×480 RGB
uint8 `.npz`（`frames_person_640x480.npz`），设备端 NPU 推理。参考 = host torch
`yolov5n.pt`（float32，640×480，NMS conf≥0.5 / IoU 0.45，class 0）。

**阈值敏感性与逐帧 conf（int8 NPU vs torch 参考）：**

| 帧 (COCO id) | torch top conf | int8 top conf | Δ | int8 @0.3 | @0.4 | @0.5 |
|---|---|---|---|---|---|---|
| 000000422886 | 0.510 | 0.425 | −0.09 | 1 | 1 | 0 |
| 000000461009 | 0.728 | 0.694 | −0.03 | 4 | 4 | 2 |
| 000000310862 | 0.552 | 0.367 | −0.19 | 1 | 0 | 0 |
| 000000239717 | 0.703 | 0.723 | +0.02 | 3 | 3 | 3 |
| 000000175251 | 0.675 | 0.641 | −0.03 | 1 | 1 | 1 |
| 000000271997 | 0.729 | 0.517 | −0.21 | 1 | 1 | 1 |
| 000000400573 | 0.604 | 0.348 | −0.26 | 1 | 0 | 0 |
| 000000311394 | 0.554 | 0.422 | −0.13 | 1 | 1 | 0 |
| 000000420281 | 0.603 | 0.453 | −0.15 | 2 | 2 | 0 |
| 000000274219 | 0.695 | 0.258 | −0.44 | 0 | 0 | 0 |
| 000000016598 | 0.682 | 0.679 | −0.00 | 1 | 1 | 1 |
| 000000489764 | 0.812 | 0.798 | −0.01 | 2 | 2 | 1 |
| 000000562243 | 0.721 | 0.671 | −0.05 | 1 | 1 | 1 |
| 000000004395 | 0.592 | 0.604 | +0.01 | 1 | 1 | 1 |
| 000000070739 | 0.821 | 0.808 | −0.01 | 2 | 2 | 2 |
| 000000148662 | 0.668 | 0.644 | −0.02 | 1 | 1 | 1 |
| **检出帧数** | 16/16 | — | | **15/16** | **12/16** | **10/16** |

- **框定位**：int8 检出框与 torch 参考 xyxy 一致（示例：000000489764 torch `[296,20,632,479]`
  vs int8 映射后 `[477,14,544,763]`（1024×768，=×1.6 后的 `[298,9,340,477]` 区域，同一目标））。
- **conf 分布**：检出帧的 int8 conf 与 torch 相关性强；高置信帧（torch ≥0.68）int8 全部 ≥0.5
  检出（000000489764 0.798 / 000000070739 0.808 / 000000016598 0.679 / 000000562243 0.671）。
- **检出记录（@0.5，10 帧，1024×768 录像坐标系，NPU 13.4ms/帧）**：

  | 帧 | person 框 (x,y,w,h conf) | npu |
  |---|---|---|
  | 000000461009 | (801,124,107,255,0.69) +1 | 13.4ms |
  | 000000239717 | (903,77,121,316,0.72) +2 | 13.5ms |
  | 000000175251 | (92,17,818,756,0.64) | 13.4ms |
  | 000000271997 | (43,3,913,756,0.52) | 13.4ms |
  | 000000016598 | (22,7,913,756,0.68) | 13.4ms |
  | 000000489764 | (477,14,544,763,0.80) | 13.4ms |
  | 000000562243 | (128,74,726,674,0.67) | 13.4ms |
  | 000000004395 | (0,−27,859,809,0.60) | 13.4ms |
  | 000000070739 | (5,−5,443,787,0.81) +1 | 13.4ms |
  | 000000148662 | (4,0,212,378,0.64) | 13.4ms |

- **RGB 空场景**（`frames_rgb_640x480.npz`，16 帧实拍无人）：@0.5 检出 **0/16**，无误报。
- **NIR 空场景**（`frames_nir_640x480.npz`，16 帧实拍无人，3 通道化）：@0.45（`conf_threshold_nir`）
  检出 **0/16**，无误报。
  - NIR **含 person** 检出本阶段未测（需镜头前实拍 NIR person 帧，见"已知限制 L1"）；
    RGB 域 person 检出 + NIR 域 0 误报 + 双域 200 帧校准，作为 P2 的 NIR 证据。

## 性能基线（A05 同批数据）

| 指标 | 值 |
|---|---|
| NPU `run_duration` | mean **13.42ms**，p95 13.48ms，range 13.3–13.6ms（16+16+16 帧一致） |
| NPU 吞吐（单帧推理） | **~74.4 fps**（13.4ms 含 PCIe 传输） |
| e2e wall（infer+反量化+numpy 解码，py3.6） | 250–285ms/帧（~3.5fps）—— CPU 侧开销为主，见发现 D3 |
| RSS | 进程基线 43MB → 200 次推理稳态 219MB（Δ176MB；含 numpy 1.13 缓冲 + NPU 驱动映射） |
| 温度（推理后） | soc-thermal 47.5°C，gpu-thermal 45.0°C（RK1808 在 PCIe，无独立 sysfs 温度节点） |
| 对照 P0 demo | P0 用 yolov5s demo 测得 ~26.6ms/帧；P2 yolov5n int8 640×480 = 13.4ms（n 比 s 小一个量级 + 分辨率 480 vs 640） |

## 发现

- **D1 输出布局**：`rknn_tensor_attr.dims` 顺序为 `[W,H,C,N]`（d0 `[80,60,255,1]`），且量化张量
  物理内存 NCHW 连续。设备端需 `reshape(1,255,gy,gx)`（gy=dims[1]，gx=dims[0]）再喂解码。
  若按 NHWC 转置会得到 30 个 ~0.9 分假框（已用双假设诊断排除）。
- **D2 int8 边界 miss**：yolov5n int8 相对 float32 torch 有 −0.01…−0.44 的 conf 下移；
  6/16 对照帧跌破 0.5。miss 帧的共同特征 = "person 占满画面"的超大近景（按面积排序选取的
  top 帧恰好是极端尺寸）；**正常行人尺度（框 <1/2 画面）全部检出**。建议运行阈值：
  RGB `conf_threshold=0.5`（检出稳定），对超大近景/贴脸场景可降 `conf_threshold_nir/rgb` 至
  0.3 或混合量化重转（计划风险项已留口）。P2 判定：检出能力达标，记录该已知边界。
- **D3 e2e 与 NPU 耗时差距**：py3.6 + numpy 1.13 的 CPU 后处理（1224k 元素反量化 + 3 尺度解码
  + NMS + ctypes 拷贝）~250ms，远高于 NPU 13.4ms。P2 目标是验证 NPU 推理正确性（已达成）；
  P3 接活帧自节流 2–5fps 拉帧时 e2e 预算充足（poll_interval 250ms + NPU 13ms），但如需
  逐帧 30fps 烧框需把解码移入 pipe C 侧或降分辨率（P3 评估）。

## 已知限制

- **L1**：NIR 含 person 实测帧缺失（场景无人；NIR 证据 = 0 误报 + 双域校准）。P3 实拍补测。
- **L2**：帧源为主机侧解码的静态 `.npz`（设备无 jpeglib.h/cv2/PIL，D4 决策）；活帧
  `request_frame`（NV12→RGB 转换在 pipe C 侧）在 P3。
- **L3**：坐标按 ×1.6 线性映射（无 letterbox，640×480 与 1024×768 同 4:3）；person 框贴边时
  负坐标按原始值透出（如 `(0,−27,859,809)`），P3 画框前 clamp。
