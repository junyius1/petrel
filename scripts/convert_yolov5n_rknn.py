#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""yolov5n 640x480 -> RKNN (rk3399pro / RK1808 NPU) —— 主机侧离线转换（可复现）。

链：yolov5n.pt -> ONNX(3 raw detect conv, NCHW, 模型内 /255)
     -> onnxsim(传播形状标注) -> rknn-toolkit 1.x int8(实拍 calib) -> .rknn
box 解码(sigmoid/grid/anchor)+NMS 在设备端 CPU numpy（src/detector/decode_yolo.py）。

用法（主机 conda py3.6 环境，见 docs/MODEL_PROVENANCE.md 钉死版本）：
  python convert_yolov5n_rknn.py all      # onnx + rknn + verify
  python convert_yolov5n_rknn.py onnx
  python convert_yolov5n_rknn.py rknn
  python convert_yolov5n_rknn.py verify

参数（默认值 = 本次 P2 转换的工作目录布局）：
  --weights   yolov5n.pt 路径
  --yolov5    ultralytics/yolov5 v7.0 源码树（提供 models.Detect / forward 语义）
  --out-dir   输出目录（onnx / sim.onnx / rknn 落此处）
  --calib     校准帧路径清单 txt（每行一个相对 --calib-dir 的 jpg；200 张实拍）
  --calib-dir 校准帧根目录
  --w --h     输入尺寸（默认 640 480，4:3 对齐 1024x768，均 32 倍数）
"""
import argparse
import os
import sys

DEFAULT_W, DEFAULT_H = 640, 480


def load_fused_model(torch, weights):
    ckpt = torch.load(weights, map_location="cpu")
    m = ckpt["model"].float()
    m.eval()
    m.fuse()
    return m


def make_raw_wrapper(torch, m):
    """取 3 个 detect 卷积 raw 输出 (1,255,gy,gx)，旁路完整 Detect 解码。

    YOLOv5 v7.0 的 Detect 用 det.m（3 个 1x1 卷积），完整解码含动态 grid/anchor/
    Resize/Where/ConstantOfShape/Expand 算子，RKNN 1.x 无法导入。只跑卷积，解码外置。
    """
    det = m.model[-1]
    assert det.__class__.__name__ == "Detect", "model[-1] is %s" % det.__class__.__name__
    convs = list(det.m)
    assert all(c.out_channels == 255 for c in convs), \
        "detect m channels: %s" % [c.out_channels for c in convs]

    class Raw(torch.nn.Module):
        def __init__(self, model, convs):
            super(Raw, self).__init__()
            self.model = model
            self.convs = convs
            self.handles = []
            self.raw = [None] * len(convs)

        def _hook(self, i):
            def fn(mod, inp, out):
                self.raw[i] = out
            return fn

        def forward(self, x):
            self.raw = [None] * len(self.convs)
            self.handles = [self.convs[i].register_forward_hook(self._hook(i))
                            for i in range(len(self.convs))]
            try:
                self.model(x)
            finally:
                for h in self.handles:
                    h.remove()
            return self.raw[0], self.raw[1], self.raw[2]

    return Raw(m, convs)


def export_onnx(args):
    import torch
    sys.path.insert(0, args.yolov5)
    m = load_fused_model(torch, args.weights)
    wrapper = make_raw_wrapper(torch, m)
    dummy = torch.zeros(1, 3, args.h, args.w)
    with torch.no_grad():
        o0, o1, o2 = wrapper(dummy)
    print("raw outs:", tuple(o0.shape), tuple(o1.shape), tuple(o2.shape))
    onnx_path = os.path.join(args.out_dir, "yolov5n_%dx%d.onnx" % (args.w, args.h))
    sim_path = os.path.join(args.out_dir, "yolov5n_%dx%d_sim.onnx" % (args.w, args.h))
    torch.onnx.export(wrapper, dummy, onnx_path,
                      input_names=["img"], output_names=["d0", "d1", "d2"],
                      opset_version=11)
    import onnx
    onnx.checker.check_model(onnx_path)
    # torch 1.10 导出的 ONNX 缺中间形状标注，RKNN 1.7.5 importer shape-inference 会崩；
    # onnxsim 传播标注后正常。
    import onnxsim
    m2, ok = onnxsim.simplify(onnx.load(onnx_path))
    assert ok, "onnxsim failed"
    onnx.save(m2, sim_path)
    print("onnx ok:", onnx_path, "%.1f KB" % (os.path.getsize(onnx_path) / 1024.0))
    print("onnx sim ok:", sim_path, "%.1f KB" % (os.path.getsize(sim_path) / 1024.0))
    return sim_path


def build_rknn(args, sim_path):
    from rknn.api import RKNN
    rknn = RKNN(verbose=True)
    assert rknn.config(batch_size=1, mean_values=[[0, 0, 0]], std_values=[[255, 255, 255]],
                       reorder_channel="0 1 2", output_optimize=1,
                       target_platform="rk3399pro") == 0, "config"
    assert rknn.load_onnx(model=sim_path, input_size_list=[[1, 3, args.h, args.w]]) == 0, "load_onnx"
    print("--> build int8 (calib %s)" % args.calib)
    assert rknn.build(do_quantization=True, dataset=args.calib) == 0, "build"
    rknn_path = os.path.join(args.out_dir, "yolov5n_%dx%d.rknn" % (args.w, args.h))
    assert rknn.export_rknn(rknn_path) == 0, "export"
    rknn.release()
    print("rknn ok:", rknn_path, "%.1f MB" % (os.path.getsize(rknn_path) / 1e6))
    import hashlib
    with open(rknn_path, "rb") as f:
        print("rknn sha256:", hashlib.sha256(f.read()).hexdigest())
    return rknn_path


def verify(args, sim_path):
    """calib 前 4 帧 torch raw 输出 vs RKNN 输出逐尺度余弦相似度（量化质量第一道闸）。"""
    import numpy as np
    import cv2
    import torch
    sys.path.insert(0, args.yolov5)
    from rknn.api import RKNN
    m = load_fused_model(torch, args.weights)
    wrapper = make_raw_wrapper(torch, m)
    imgs = [l.strip() for l in open(args.calib) if l.strip()][:4]
    rknn = RKNN(verbose=False)
    assert rknn.init_runtime(target="rk3399pro") == 0, "init_runtime"
    for p in imgs:
        full = os.path.join(args.calib_dir, p)
        bgr = cv2.imread(full)
        if bgr is None:
            print("skip (unreadable):", p)
            continue
        rgb = cv2.cvtColor(bgr, cv2.COLOR_BGR2RGB)
        rgb = cv2.resize(rgb, (args.w, args.h))
        x = rgb.astype(np.float32)[None].transpose(0, 3, 1, 2) / 255.0
        with torch.no_grad():
            t0, t1, t2 = wrapper(torch.from_numpy(x))
        outs = rknn.inference(inputs=[x])
        cos = []
        for t_raw, r_raw in zip((t0, t1, t2), outs):
            a = t_raw.numpy().astype(np.float32).ravel()
            b = np.ascontiguousarray(r_raw).astype(np.float32).ravel()
            cos.append(float(np.dot(a, b) / (np.linalg.norm(a) * np.linalg.norm(b) + 1e-9)))
        print("%s cos=[%.4f, %.4f, %.4f]" % (os.path.basename(p), cos[0], cos[1], cos[2]))
    rknn.release()


def parse_args(argv):
    ap = argparse.ArgumentParser(description="yolov5n -> RKNN 640x480 (rk3399pro/RK1808)")
    ap.add_argument("cmd", nargs="?", default="all", choices=["all", "onnx", "rknn", "verify"])
    ap.add_argument("--weights", default="yolov5n.pt")
    ap.add_argument("--yolov5", default="yolov5", help="ultralytics/yolov5 v7.0 源码树")
    ap.add_argument("--out-dir", default=".")
    ap.add_argument("--calib", default="calib_all.txt")
    ap.add_argument("--calib-dir", default=".")
    ap.add_argument("--w", type=int, default=DEFAULT_W)
    ap.add_argument("--h", type=int, default=DEFAULT_H)
    return ap.parse_args(argv)


if __name__ == "__main__":
    args = parse_args(sys.argv[1:])
    os.makedirs(args.out_dir, exist_ok=True)
    if args.cmd in ("onnx", "all"):
        sim = export_onnx(args)
    else:
        sim = os.path.join(args.out_dir, "yolov5n_%dx%d_sim.onnx" % (args.w, args.h))
    if args.cmd in ("rknn", "all"):
        build_rknn(args, sim)
    if args.cmd in ("verify", "all"):
        verify(args, sim)
