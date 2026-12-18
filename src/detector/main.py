# -*- coding: utf-8 -*-
"""
petrel-detector — RKNN / RK1808 NPU 人员检测（YOLOv5n）

架构（P2）：
  帧源（P2：静态 .npz，主机侧已解码为 640×480 RGB uint8；P3：pipe UDS request_frame 活帧）
    -> RKNN 1.x C API（rknn_bind.py，纯 ctypes，无第三方依赖）-> RK1808 NPU（PCIe）
    -> 3 个 raw 卷积张量反量化 -> decode_yolo.py（numpy NMS + person 过滤）
    -> 框坐标 (×1.6) 线性映射回 1024×768 录像分辨率
  P3 在此接 set_boxes（画框）+ 上抛 ctrl（事件语义）；P2 只产 person 框并记录证据。

模型链（主机侧离线完成，见 scripts/convert_yolov5n_rknn.py + docs/MODEL_PROVENANCE.md）：
  YOLOv5n .pt -> ONNX(640×480 静态输入, NMS 外置) -> rknn-toolkit 1.x int8 -> .rknn

设备依赖：仅 numpy + ctypes（librknn_api.so 由 ctypes 加载）。无 cv2/PIL/onnxruntime/rknnlite。
"""
from __future__ import print_function

import argparse
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)  # rknn_bind / decode_yolo 与本文件同目录


# ----------------------------------------------------------------------------
# 配置
# ----------------------------------------------------------------------------
def load_config(path):
    """读取 config 的 detector 段。缺文件/缺段返回 {}（各字段用默认值）。"""
    if not path or not os.path.exists(path):
        return {}
    import yaml  # python3-yaml（设备自带）
    with open(path) as f:
        cfg = yaml.safe_load(f) or {}
    return cfg.get("detector", {}) or {}


def resolve_model(model, dsec):
    """按后端标记解析实际模型路径（2026-12-11，NPU 复测通过后的切换开关）。

    配置（detector 段）：
      backend: rknn | onnx | auto        # 标记：取 rknn 跑 NPU、取 onnx 跑 CPU
      models: {rknn: <path>, onnx: <path>}   # 可选；缺省回退单键 model
    规则：
    - backend 缺省/"auto"：沿用旧行为，直接用 model 键、按扩展名选后端
      （.rknn -> RKNN NPU，.onnx -> ONNX Runtime CPU）。
    - backend 显式指定：优先取 models.<backend>；无 models 段回退 model 键，
      且其扩展名必须与 backend 一致（rknn 配 .onnx 之类直接报错，防误配）。
    返回解析后的路径；路径为空由调用方按 "model MISSING" 处理。
    下游（Detector 后端选择、live.py is_npu 门控）一律按返回路径的扩展名，
    因此解析正确则行为正确。"""
    def _ext(p):
        return ".onnx" if (p or "").endswith(".onnx") else ".rknn"
    backend = dsec.get("backend") if isinstance(dsec, dict) else None
    backend = (str(backend).strip().lower() if backend is not None else "auto")
    if not backend:
        backend = "auto"
    if backend == "auto":
        return model
    if backend not in ("rknn", "onnx"):
        raise ValueError("detector.backend 非法值: %r（应为 rknn / onnx / auto）" % backend)
    models = (dsec.get("models") if isinstance(dsec, dict) else None) or {}
    p = models.get(backend) or model
    if not p:
        raise ValueError("backend=%s 但未配置模型：需 detector.models.%s 或 detector.model"
                         % (backend, backend))
    want = ".onnx" if backend == "onnx" else ".rknn"
    if _ext(p) != want:
        raise ValueError("backend=%s 与模型扩展名不符: %s（期望 %s）" % (backend, p, want))
    return p

def detector_cfg(cfg):
    """归一化 detector 段为带默认值的 dict。"""
    d = dict(cfg)
    d.setdefault("model", None)
    d.setdefault("input_width", 640)
    d.setdefault("input_height", 480)
    d.setdefault("conf_threshold", 0.5)
    d.setdefault("conf_threshold_nir", 0.45)
    d.setdefault("poll_interval_ms", 250)
    d.setdefault("iou_threshold", 0.45)
    d.setdefault("max_det", 30)
    npu = d.get("npu", {}) or {}
    d["rpath"] = npu.get("rpath", "/usr/lib")
    # 后端标记解析：backend 取 rknn/onnx 时决定实际跑哪个模型（见 resolve_model）
    d["model"] = resolve_model(d.get("model"), d)
    return d


# ----------------------------------------------------------------------------
# 推理核心
# ----------------------------------------------------------------------------
class Detector(object):
    """YOLOv5 person 解码封装，推理后端按模型扩展名自动选择：
      .rknn -> rknn_bind（RK1808 NPU，原路线）
      .onnx -> onnx_bind（ONNX Runtime CPU，NPU 硬件故障降级路线，2026-12-11）
    一帧进（NHWC uint8），person 框出（录像分辨率）。live.py 对后端无感知。
    两后端 infer 输出契约一致：3 个 raw 张量 + run_us（RKNN run_us 为 NPU
    纯推理时长；onnx 为含前处理的墙钟），decode_yolo 按 stride 自匹配。"""

    def __init__(self, model, rpath=None, conf_thres=0.5, iou_thres=0.45, max_det=30,
                 onnx_threads=None):
        self.backend = "rknn"
        if model and model.endswith(".onnx"):
            import onnx_bind
            # onnx_threads: ORT intra_op 线程数（配置 detector.onnx_intra_op_threads）。
            # v5n(7.2 GMAC) 甜点 = 2（onnx_bind 默认，12-11 实测）；v8n(8.7 GMAC)
            # 干净测量 intra=4 更快（509 vs 562ms，12-18），由调用方按模型传。
            if onnx_threads:
                self.rk = onnx_bind.ONNX(model, intra_op_threads=int(onnx_threads))
            else:
                self.rk = onnx_bind.ONNX(model)
            self.backend = "onnx"
        else:
            import rknn_bind
            self.rk = rknn_bind.RKNN(model, rpath=rpath)
        self.conf_thres = conf_thres
        self.iou_thres = iou_thres
        self.max_det = max_det
        if self.backend == "onnx":
            self.in_w = self.rk.in_w
            self.in_h = self.rk.in_h
        else:
            self.in_w = int(self.rk.in_attr.dims[0])   # dims 顺序 [W,H,C,N]
            self.in_h = int(self.rk.in_attr.dims[1])
        self._import_decode()

    def _import_decode(self):
        try:
            import decode_yolo as dy
        except ImportError:
            sys.path.insert(0, HERE)
            import decode_yolo as dy
        self.dy = dy

    def sdk(self):
        """返回 (后端名, 版本, 设备列表)。onnx 无设备概念 -> 空列表。"""
        if self.backend == "onnx":
            return ("onnx", self.rk.version(), [])
        api, drv = self.rk.sdk_version()
        return api, drv, self.rk.list_devices()

    def infer(self, img_nhwc_uint8):
        """img_nhwc_uint8: (H,W,3) uint8 NHWC。
        返回 (boxes_xyxy 列表, run_us)。boxes 在 (in_w,in_h) 检测分辨率。"""
        raws, run_us = self.rk.infer(img_nhwc_uint8)
        # 后处理按模型变体分派（onnx_bind 以"输出个数"判定 v5/v8）：
        #   v5 = 3 个 raw 卷积张量 -> decode_person（anchor + obj*cls）
        #   v8 = 单张量 (1,4+nc,n)  -> decode_person_v8（框/置信度已解码）
        variant = getattr(self.rk, "variant", "v5")
        if self.backend == "onnx" and variant == "v8":
            import numpy as np
            boxes = self.dy.decode_person_v8(
                np.asarray(raws[0], dtype="float32"),
                conf_thres=self.conf_thres, iou_thres=self.iou_thres,
                img_w=self.in_w, img_h=self.in_h, max_det=self.max_det)
        else:
            if self.backend == "onnx":
                import numpy as np
                reshaped = [np.asarray(r, dtype="float32") for r in raws]
            else:
                reshaped = [self._reshape(r, self.rk.out_attrs[i])
                            for i, r in enumerate(raws)]
            boxes = self.dy.decode_person(reshaped, self.in_w, self.in_h,
                                          conf_thres=self.conf_thres,
                                          iou_thres=self.iou_thres,
                                          max_det=self.max_det)
        return boxes, run_us

    def _reshape(self, flat, attr):
        """RKNN 输出 dims=[W,H,C,N]，物理内存 NCHW 连续 -> (N,C,H,W)=(1,255,gy,gx)。"""
        w, h, c, n = int(attr.dims[0]), int(attr.dims[1]), int(attr.dims[2]), int(attr.dims[3])
        import numpy as np
        return np.asarray(flat, dtype="float32").reshape(n, c, h, w)

    def to_video(self, boxes, dst_w, dst_h):
        return self.dy.boxes_to_video(boxes, self.in_w, self.in_h, dst_w, dst_h)

    def release(self):
        self.rk.release()

    def __del__(self):
        try:
            self.release()
        except Exception:
            pass


# ----------------------------------------------------------------------------
# 帧源（P2：静态 .npz）
# ----------------------------------------------------------------------------
def load_npz(path):
    """读 .npz -> (frames (N,H,W,3) uint8, names list, meta dict)。"""
    import numpy as np
    z = np.load(path)
    frames = z["frames"]
    if "names" in z:
        names = list(z["names"])
    else:
        names = ["f%02d" % i for i in range(len(frames))]
    meta = {}
    for k in z.files:
        if k not in ("frames", "names") and z[k].ndim == 0:
            meta[k] = z[k].item()
    return frames, names, meta


def guess_cam(path, meta):
    """帧源所属相机（决定 conf 阈值）：meta['cam'] 优先，否则按文件名。"""
    if meta.get("cam"):
        return meta["cam"]
    base = os.path.basename(path).lower()
    if "nir" in base:
        return "nir"
    if "rgb" in base:
        return "rgb"
    return "rgb"  # person 对照集按 RGB 域阈值


# ----------------------------------------------------------------------------
# 自检
# ----------------------------------------------------------------------------
def selfcheck(cfgd, frame_path=None):
    """模型加载 + 1 帧真实推理 + perf 输出。返回 (ok, lines)。"""
    lines = []
    ok = True
    try:
        import numpy as np
        lines.append("numpy %s" % np.__version__)
    except Exception as e:
        return False, ["numpy MISSING: %s" % e]

    if not cfgd["model"] or not os.path.exists(cfgd["model"]):
        return False, lines + ["model MISSING: %s" % cfgd["model"]]

    det = Detector(cfgd["model"], rpath=cfgd["rpath"])
    api, drv, devs = det.sdk()
    if det.backend == "onnx":
        lines.append("backend=onnxruntime cpu ort=%s" % drv[1])
        lines.append("model in=%dx%d (NCHW float32 /255, 0-1)" % (det.in_w, det.in_h))
    else:
        lines.append("rknn api=%s drv=%s" % (api, drv))
        lines.append("devices=%s" % devs)
        lines.append("model in=%dx%d (NCHW uint8)" % (det.in_w, det.in_h))

    # 取 1 帧做真实推理（无帧源则零输入仅验链路 + perf）
    import numpy as np
    if frame_path and os.path.exists(frame_path):
        frames, names, _ = load_npz(frame_path)
        img = frames[0]
        src = os.path.basename(frame_path) + " " + names[0]
    else:
        img = np.zeros((det.in_h, det.in_w, 3), dtype="uint8")
        src = "<zero input>"
    t0 = time.time()
    boxes, run_us = det.infer(img)
    wall = (time.time() - t0) * 1000.0
    lines.append("infer 1 frame [%s]: npu_run=%.1fms wall=%.1fms persons=%d"
                 % (src, run_us / 1000.0, wall, len(boxes)))
    for b in det.to_video(boxes, 1024, 768)[:5]:
        lines.append("  box 1024x768 (%d,%d %dx%d conf=%.3f)"
                     % (int(b[0]), int(b[1]), int(b[2]), int(b[3]), b[4]))
    det.release()
    if det.backend != "onnx" and not devs:
        ok = False
        lines.append("WARNING: no NPU device reported")
    return ok, lines


# ----------------------------------------------------------------------------
# 主流程：静态帧检出 + 性能
# ----------------------------------------------------------------------------
def run_frames(det, npz_paths, dst_w, dst_h, cfgd):
    """对每个 .npz 帧源跑检出，逐帧打印并汇总。返回汇总 dict。"""
    import numpy as np
    summary = {}
    for path in npz_paths:
        frames, names, meta = load_npz(path)
        cam = guess_cam(path, meta)
        conf = cfgd["conf_threshold_nir"] if cam == "nir" else cfgd["conf_threshold"]
        det.conf_thres = conf
        # 预热（避免首帧 PCIe/驱动初始化拖累均值）
        det.infer(frames[0])
        run_ms = []
        n_det = 0
        per = []
        for i in range(len(frames)):
            t0 = time.time()
            boxes, run_us = det.infer(frames[i])
            wall = (time.time() - t0) * 1000.0
            vboxes = det.to_video(boxes, dst_w, dst_h)
            run_ms.append(run_us / 1000.0)
            if boxes:
                n_det += 1
            per.append({"name": names[i], "npu_ms": run_us / 1000.0, "wall_ms": wall,
                        "n": len(boxes), "boxes": [tuple(int(round(v)) if j < 4 else round(v, 3)
                                                     for j, v in enumerate(b)) for b in vboxes]})
            top = ""
            if vboxes:
                b = vboxes[0]
                top = "(%d,%d %dx%d %.2f)" % (int(b[0]), int(b[1]), int(b[2]), int(b[3]), b[4])
            print("  %-22s npu=%.1fms wall=%.1fms n=%d %s"
                  % (names[i], run_us / 1000.0, wall, len(boxes), top))
        a = np.array(run_ms)
        fps = 1000.0 / a.mean() if a.mean() > 0 else 0.0
        summary[path] = {
            "cam": cam, "conf": conf, "n_frames": len(frames), "n_det_frames": n_det,
            "npu_ms_mean": float(a.mean()), "npu_ms_p95": float(np.percentile(a, 95)),
            "fps": float(fps), "per_frame": per,
        }
        print("  [%s/%s] NPU run mean=%.2fms p95=%.2fms -> %.2f fps | person frames %d/%d (conf>=%.2f)"
              % (os.path.basename(path), cam, a.mean(), np.percentile(a, 95), fps,
                 n_det, len(frames), conf))
    return summary


def main(argv=None):
    ap = argparse.ArgumentParser(description="petrel-detector (ONNX CPU / RKNN NPU person detector)")
    ap.add_argument("--config", default=None, help="config.local.yaml 路径")
    ap.add_argument("--model", default=None, help="覆盖 config 的 .rknn 路径")
    ap.add_argument("--frames", nargs="*", default=None,
                    help="静态 .npz 帧源（可多个）；缺省用 config frames")
    ap.add_argument("--selfcheck", action="store_true",
                    help="模型加载 + 1 帧推理 + perf 后退出")
    ap.add_argument("--stats", action="store_true",
                    help="运行后打印 e2e 性能汇总（默认已打印逐帧）")
    args = ap.parse_args(argv)

    cfgd = detector_cfg(load_config(args.config))
    if args.model:
        cfgd["model"] = args.model

    print("petrel-detector: ready (P2)")
    print("  backend : %s (RKNN 1.x on RK1808 NPU / ONNX Runtime CPU, 按模型扩展名)"
          % (cfgd.get("backend") or "auto"))
    print("  model   : %s" % cfgd["model"])
    print("  input   : %sx%s uint8 NHWC (no-letterbox) -> x%.2f map -> 1024x768"
          % (cfgd["input_width"], cfgd["input_height"], 1024.0 / cfgd["input_width"]))

    if not cfgd["model"] or not os.path.exists(cfgd["model"]):
        print("  ERROR: model not found: %s" % cfgd["model"])
        return 2

    frames = args.frames if args.frames else (cfgd.get("frames") or [])

    if args.selfcheck:
        ok, lines = selfcheck(cfgd, frame_path=frames[0] if frames else None)
        for l in lines:
            print("  selfcheck: %s" % l)
        print("SELFCHK_OK" if ok else "SELFCHK_DEGRADED")
        return 0 if ok else 1

    if not frames:
        print("  ERROR: no frame source. Pass --frames <npz ...> or set detector.frames.")
        return 2

    det = Detector(cfgd["model"], rpath=cfgd["rpath"],
                   conf_thres=cfgd["conf_threshold"],
                   iou_thres=cfgd["iou_threshold"], max_det=cfgd["max_det"])
    try:
        print("== running %d frame source(s) ==" % len(frames))
        summary = run_frames(det, frames, 1024, 768, cfgd)
    finally:
        det.release()

    if args.stats:
        print("\n== e2e stats ==")
        for path, s in summary.items():
            print("  %s cam=%s fps=%.2f npu_mean=%.2fms p95=%.2fms det_frames=%d/%d"
                  % (os.path.basename(path), s["cam"], s["fps"], s["npu_ms_mean"],
                     s["npu_ms_p95"], s["n_det_frames"], s["n_frames"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
