# 模型溯源 —— yolov5n_640x480_sim.onnx（默认）/ yolov5n_640x480.rknn（可选）

P2 决策（D6）：模型产物**不入 git**（`.gitignore` 已忽略 `*.rknn` / `*.onnx`）。本文件记录
完整溯源，保证模型可从「权重 + 转换脚本」复现。

**2026-12-18 起默认推理后端 = ONNX Runtime CPU（`.onnx`）**；`.rknn`（RK1808 NPU）为可选
加速路径（`detector.backend: rknn` 切换）。两模型同源（下表同权重/同输入口径）。

## 产物

### A. `yolov5n_640x480_sim.onnx`（**默认**，CPU 后端）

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

### B. `yolov5n_640x480.rknn`（可选，NPU 后端）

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
| 文件 | `yolov5n.pt` |
| 大小 | 4062133 字节（~3.9 MB） |
| SHA256 | `4f180cf23ba0717ada0badd6c685026d73d48f184d00fc159c2641284b2ac0a3` |
| 来源 | ultralytics/yolov5 **v7.0** release（`yolov5n` 预训练，COCO 80 类） |
| 许可 | AGPL-3.0（ultralytics/yolov5）—— 内部自用/自托管 NVR，无对外分发，合规 |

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
