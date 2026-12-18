# 模型溯源 —— yolov8n_640x480.onnx（当前生产）/ yolov5n_640x480（历史，A/B 对照）

P2 决策（D6）：模型产物**不入 git**（`.gitignore` 已忽略 `*.rknn` / `*.onnx` / `*.pt`）。
本文件记录完整溯源，保证模型可从「权重 + 转换脚本」复现。

**2026-12-18 起默认推理后端 = ONNX Runtime CPU（`.onnx`）**；`.rknn`（RK1808 NPU）为可选
加速路径（`detector.backend: rknn` 切换）。

**生产模型演进**：v5n（初始，漏检严重）→ **v8n（当前生产，2026-12-18）**。v5s 同轮
评估后**未采用**（召回与 v8n 持平、慢 1.66 倍）。A/B 数据与决策见文末
「模型演进记录（2026-12-18）」。

## 产物

### A. `yolov5n_640x480_sim.onnx`（历史，CPU 后端，已被 B 替代）

| 项 | 值 |
|---|---|
| 文件名 | `yolov5n_640x480_sim.onnx` |
| 大小 | 7497696 字节（~7.2 MB） |
| SHA256 | `7c84a61cebefde687939e12dcabdc923716a23f347d403f87a6af31e409f580e` |
| 输入 | `(1, 3, 480, 640)` NCHW float32，0-1（`onnx_bind` 前处理：RGB→NCHW→/255） |
| 输出 | 3 个 float32 raw 卷积张量 d0/d1/d2，各 `(1, 255, gy, gx)`（NMS 外置） |
| 来源 | 转换链步骤 1 的 `onnxsim.simplify()` 产物（`_sim` = 形状标注已传播），即步骤 2 喂给 `rknn.load_onnx` 的同一文件——与 `.rknn` **同源同口径** |
| 精度验证 | 2026-12-11 金标准：ONNX raw 卷积输出 vs yolov5 pytorch 参考 max\|diff\| < 2e-5；设备端真人过场 RGB/NIR 均检出 person（INCIDENT_NPU_FAILURE §4） |
| 性能（设备） | A72×2+A53×4，intra_op=2：~360ms/帧 → ~2.7fps（onnxruntime 1.10.0 cp36） |

### B. `yolov8n_640x480.onnx`（**当前生产**，CPU 后端，2026-12-18 起）

| 项 | 值 |
|---|---|
| 文件名 | `yolov8n_640x480.onnx` |
| 大小 | 12808964 字节（~12.2 MB） |
| SHA256 | `d1a30fe66fb9e294164412a89bb3098b8a9ee2410adf8643e2497ab5293e399e` |
| 输入 | `(1, 3, 480, 640)` NCHW float32，0-1（`onnx_bind` 前处理：RGB→NCHW→/255，与 v5 一致） |
| 输出 | **单张量** `(1, 84, 6300)`——anchor-free 已解码（4 box + 80 cls），84 = 4 + nc，6300 = 锚点数（320² + 160² + 80² 各尺度） |
| opset | 12，ultralytics 8.4.246 导出（`simplify=True` 内置，无需再 onnxsim） |
| 精度 | float32（**未量化**，318 万权重全 FLOAT；无 QuantizeLinear 算子） |
| 变体判定 | `onnx_bind.ONNX.__init__` 以**输出个数**判别：`len(outputs) == 1` → `variant="v8"`，否则 `"v5"`（v5 恒 3 个 raw 卷积张量）。`main.Detector.infer` 按 variant 分派 `decode_person_v8` / `decode_person` |
| 性能（设备） | A72×2+A53×4，640×480：intra=2 ~562ms / **intra=4 ~509ms**（median，停 detector 干净测量，2026-12-18）→ ~2fps。生产配置 `detector.onnx_intra_op_threads: 4` |
| 阳性验证 | 设备端真人帧：NIR conf=0.75 box≈(212,35,214,361)；RGB conf=0.77 box≈(201,74,205,308)（/tmp/test_{nir,rgb}.raw，640×480 rgb24） |

**导出命令**（主机 conda env `/mnt/D/conda_envs/yoe8`：Python 3.10，torch 2.14.1+cpu，
ultralytics 8.4.246）：

```python
from ultralytics import YOLO
m = YOLO("yolov8n.pt")   # SHA256 f59b3d83...（见源权重表）
m.export(format="onnx", imgsz=(480, 640), dynamic=False, opset=12, simplify=True)
# 产出 ./yolov8n.onnx（12,808,964 B）→ 拷贝为 yolov8n_640x480.onnx
```

备选 `yolov8n_416.onnx`（SHA256 `8b00d13b...`，416×416）：设备 ~300ms/帧（+66% 吞吐）
但 4:3 画面需轻微拉伸、召回略降，**未采用**（当前 ~2fps 已满足事件触发需求）。

### C. `yolov5s_640x480_sim.onnx`（评估未采用，2026-12-18）

| 项 | 值 |
|---|---|
| 文件名 | `yolov5s_640x480_sim.onnx` |
| 大小 | 28931778 字节（~27.6 MB） |
| SHA256 | `3da21e40739986a5e097210ed4510383b226e52d5c596ea5c63b034f4ab4d77a` |
| 输入/输出 | 与 v5n 完全同构（3 个 raw 卷积张量 `(1,255,gy,gx)`，opset 11，onnxsim）——**直接走现有 `decode_person`，零解码改动** |
| 导出 | 复用 `scripts/convert_yolov5n_rknn.py` 的 `load_fused_model` + raw wrapper（`/mnt/D/tmp/rknn-pkg/export_v5s.py`，conda `/mnt/D/conda_envs/rknn` torch 1.10.0+cpu），输入 yolov5s.pt |
| 性能（设备） | 640×480：intra=2 ~972ms / **intra=4 ~845ms**（median）→ ~1.2fps |
| 结论 | 召回与 v8n 持平（NIR 29/30 vs 30/30）但**慢 1.66 倍**（28.8 GMAC vs 8.7），且 v8n 已上线验证——不采用。文件留设备 `/opt/petrel/models/` 备用 |

### D. `yolov5n_640x480.rknn`（可选，NPU 后端）

| 项 | 值 |
|---|---|
| 文件名 | `yolov5n_640x480.rknn` |
| 大小 | 2009887 字节（~1.9 MB） |
| SHA256 | `6d6f280007808e917e187ab2536cd2bf22c9ff403193fd1853aa87ffb6c27bae` |
| 输入 | `(1, 3, 480, 640)` NCHW，uint8（模型内 `std_values=[[255,255,255]]`，CPU 不再 /255） |
| 输出 | 3 个 raw 卷积张量 d0/d1/d2，各 `(1, 255, gy, gx)`，int8 非对称量化（`qnt=2`，`want_float=0` → uint8，反量化 `(u8 - zp) * scale`） |
| 量化类型 | int8（`do_quantization=True`，200 帧实拍校准） |
| 目标平台 | `rk3399pro`（RK1808 NPU over PCIe） |
| 类别 | COCO 80 类，person = index 0（NMS 外置，不剪类） |

## 源权重

| 项 | 值 |
|---|---|
| 文件 | 大小 | SHA256 | 来源 |
|---|---|---|---|
| `yolov5n.pt` | 4062133 字节 | `4f180cf23ba0717ada0badd6c685026d73d48f184d00fc159c2641284b2ac0a3` | ultralytics/yolov5 **v7.0** release（COCO 80 类） |
| `yolov8n.pt` | 6549796 字节 | `f59b3d833e2ff32e194b5bb8e08d211dc7c5bdf144b90d2c8412c47ccfc83b36` | ultralytics/hub（YOLOv8 nano，COCO 80 类） |
| `yolov5s.pt` | 14808437 字节 | `8b3b748c1e592ddd8868022e8732fde20025197328490623cc16c6f24d0782ee` | ultralytics/yolov5 **v7.0** release（COCO 80 类） |

许可：AGPL-3.0（ultralytics/yolov5 与 ultralytics/ultralytics 同属）—— 内部自用/
自托管 NVR，无对外分发，合规。

## 转换环境（主机）

- 主机：`/mnt/D/conda_envs/rknn`（conda，**Python 3.6.9**）
- 关键包（钉死版本）：
  - `torch 1.10.0+cpu` / `torchvision 0.11.0+cpu`
  - `rknn-toolkit 1.7.5`（官方 `cp36` wheel；D3 原计划 1.7.5 cp36 命中）
  - `onnx 1.10.0` / `onnx-simplifier`（`onnxsim`，传播中间形状标注）
  - `opencv-python 4.5.1.48` / `numpy`（calib 帧读取）
- **偏差**：`psutil 5.8.0`（计划 5.6.2 的 cp36 wheel 不可得；仅转换期 toolkit 内部用，不进设备）。

## 转换链（可复现）

脚本：`scripts/convert_yolov5n_rknn.py`（入库；命令 `python convert_yolov5n_rknn.py all`）。

1. **ONNX 导出**（`export_traced()`）
   - 加载 `yolov5n.pt` → `m.float().eval().fuse()`。
   - **关键**：YOLOv5 v7.0 的最终 `Detect` 头用 `det.m`（3 个 1×1 卷积）而非 `det.cv2`；完整
     Detect 解码含动态 grid/anchor/Resize/Where/ConstantOfShape/Expand 算子，RKNN 1.x 无法
     干净导入。wrapper 旁路完整 Detect，只取 3 个 raw 卷积输出（`[1,255,gy,gx]`），box 解码
     + NMS 移到 CPU（`src/detector/decode_yolo.py`）。
   - `torch.onnx.export(..., input_names=["img"], output_names=["d0","d1","d2"], opset_version=11)`，
     静态输入 `(1,3,480,640)`。
   - torch 1.10 导出的 ONNX 缺中间形状标注，RKNN 1.7.5 importer 的 shape-inference 会崩；
     **必须 `onnxsim.simplify()` 传播标注**后才可 `load_onnx`。
2. **RKNN build**（`build_rknn()`）
   ```python
   rknn.config(batch_size=1, mean_values=[[0,0,0]], std_values=[[255,255,255]],
               reorder_channel="0 1 2", output_optimize=1, target_platform="rk3399pro")
   rknn.load_onnx(model="yolov5n_640x480_sim.onnx", input_size_list=[[1,3,480,640]])
   rknn.build(do_quantization=True, dataset="calib_all.txt")
   rknn.export_rknn("yolov5n_640x480.rknn")
   ```
3. **量化质量抽检**（`verify()`）：calib 前 4 帧，torch raw 输出 vs RKNN 输出逐尺度余弦相似度
   （第一道量化质量闸）。

## 校准集（int8 量化）

- `calib_all.txt`：200 张**设备实拍真实场景帧**（RGB 100 + NIR 100，MJPG 由 C 采集脚本抓取上主机）。
- 量化校准只需图像强度分布、不需语义标签；实拍帧比 COCO 子集更贴合部署域（D2），NIR 域单独
  纳入避免单域失真。
- 校准集**不入 git**（设备实拍，来源 = 本设备 EP17WD RGB / EP17LM NIR，1024×768 MJPG 降采样
  640×480）。

## 设备端推理

- **默认（`backend: onnx`）**：onnxruntime **1.10.0**（aarch64 cp36，firefly user site；
  1.11+ 无 cp36 aarch64 构建）+ 源码编译 numpy（不链 OpenBLAS——预编译轮子内嵌 OpenBLAS
  含 A53 非法指令 dotprod，import 即 SIGILL；板上 CPU=2xA72+4xA53 无 dotprod）。
  绑定 = `src/detector/onnx_bind.py`（intra_op=2 / inter_op=1，不绑核）。
- **可选（`backend: rknn`）**：`librknn_api.so`（RKNN **1.7.5**，rknnlite wheel 自带 /
  `/usr/lib`）+ RK1808 NPU。绑定 = `src/detector/rknn_bind.py`（**纯 ctypes**，零第三方
  依赖）—— 因设备 `import rknnlite` 失败（缺 `ruamel.yaml`，py3.6 源码编译失败），走纯
  ctypes 路线（D3 备选）。
- 后处理（两后端共用）= `src/detector/decode_yolo.py`（纯 numpy NMS + person 过滤，设备
  py3.6 / numpy 1.13.3）。
- 注：P2 时代板上无 onnxruntime（纯 RKNN 路线）；2026-12-11 NPU 硬件故障降级时已安装
  onnxruntime cp36 轮子（见 `docs/INCIDENT_NPU_FAILURE_2026-12-11.md`），2026-12-18 起
  成为默认后端。整机重刷固件后需重装（deploy.sh 有 libonnxruntime 软检查告警）。

## 关键 RKNN 1.x 约定（设备端踩坑记录）

- 成功常量是 `RKNN_SUCC`（=0），**不是** `RKNN_SUCCESS`。
- 输入 `RKNN_TENSOR_UINT8` / `RKNN_TENSOR_NHWC`，`pass_through=0`；CPU 侧**不**再除 255。
- 输出 `rknn_tensor_attr.dims` 顺序是 **`[W, H, C, N]`**（d0 = `[80,60,255,1]`），物理内存
  **NCHW 连续** → 设备端 reshape 为 `(N,C,H,W)=(1,255,gy,gx)` 后喂 `decode_yolo`。
- 量化输出 `want_float=0` → uint8 非对称，反量化 `float = (u8 - zp) * scale`。

## 模型演进记录（2026-12-18）

**背景**：v5n 生产运行后用户反馈漏检严重（尤其 NIR）。A/B 对照 60 张真人帧
（motion 录像抽取，RGB 30 + NIR 30，640×480），生产阈值 NIR 0.45 / RGB 0.50：

| 模型 | NIR 检出 | RGB 检出 | 逐帧最高 conf | 设备延迟（640×480，median，intra 线程数） |
|---|---|---|---|---|
| yolov5n | 4/30（13%） | 13/30（43%） | NIR 0.17–0.83（大量 <0.45）/ RGB 0.00–0.78 | 335ms（intra=2） |
| **yolov8n** | **30/30（100%）** | **29/30（97%）** | NIR 0.71–0.87（avg 0.81）/ RGB 0.54–0.90（avg 0.82） | 562ms（intra=2）/ **509ms（intra=4）** |
| yolov5s | 29/30（97%） | 29/30（97%） | NIR 0.45–0.92 / RGB 0.39–0.83 | 972ms（intra=2）/ 845ms（intra=4） |

**决策**：
- **生产 = yolov8n_640x480.onnx**（CPU/ONNX，fp32，intra=4）。v8n 同速度档（8.7 GMAC
  vs v5n 7.2）召回大幅提升、COCO mAP 37.3；v5s（28.8 GMAC，4 倍算力）召回仅持平
  v8n、设备慢 1.66 倍，**不采用**（已上传设备备用）。
- 漏检根因：v5n 为最弱档，小目标/低对比/边缘召回低；NIR 单色夜视是 COCO 彩色日间
  训练域的域外样本，v5n 置信度系统性偏低（大量 0.2–0.4）。
- 代码改动：`decode_yolo.py` 新增 `decode_person_v8`（v5 原 `decode_person` 保留）；
  `onnx_bind.py` ONNX 会话按输出个数判 `variant`（1 个=v8 / 3 个=v5）；`main.py`
  `Detector` 支持 `onnx_threads` 并按 variant 分派解码；`live.py` 两处 `Detector(...)`
  传入 `detector.onnx_intra_op_threads`。v5 系（v5n/v5s/RKNN）路径零行为变化。
- 设备配置：`detector.onnx_intra_op_threads: 4`（backup `config.local.yaml.bak-v8n`）。
