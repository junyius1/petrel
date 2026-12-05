# -*- coding: utf-8 -*-
"""
petrel-detector — RKNN / RK1808 NPU 人员检测（YOLOv5n）

架构：
  petrel-pipe (每路) --UDS--> 本进程（单进程，两路轮询，自节流拉帧 2–5fps）
  帧：640x480 NV12（pipe 侧 RGA 降采样，无 letterbox）
  推理：librknn_api.so（RKNN 1.x C API，ctypes 绑定）-> RK1808 NPU（PCIe）
  输出：person 框，坐标线性映射回 1024x768 录像分辨率，推给 pipe(set_boxes) + 上抛 ctrl

模型链（主机侧离线完成，P2）：
  YOLOv5n .pt -> ONNX(640x480 静态输入) -> rknn-toolkit 1.x(target_platform=rk3399pro)
  -> models/yolov5n_640x480.rknn

本文件当前为 P0 骨架：依赖自检 + 参数解析 + 就绪横幅。
真实 RKNN 推理在 P2 由 rknn_bind.py + rknn_yolo.py 填充。
"""
from __future__ import print_function
import argparse
import os
import sys


def load_config(path):
    """读取 config 的 detector 段（P0 仅验证可读）。"""
    if not path or not os.path.exists(path):
        return {}
    import yaml  # python3-yaml (设备)
    with open(path) as f:
        cfg = yaml.safe_load(f) or {}
    return cfg.get("detector", {})


def selfcheck(cfg, verbose=True):
    """P0 运行时自检：
      - numpy / yaml / requests 可导入
      - librknn_api.so 可被 ctypes 加载（RKNN 1.x）
      - model 路径存在（若配置）
    返回 (ok:bool, lines:[str])
    """
    lines = []
    ok = True

    try:
        import numpy as _np
        lines.append("numpy %s" % _np.__version__)
    except Exception as e:
        ok = False
        lines.append("numpy MISSING: %s" % e)

    try:
        import ctypes
        cand = cfg.get("npu", {}).get("rpath", "/usr/lib")
        lib = ctypes.CDLL("librknn_api.so")
        if hasattr(lib, "rknn_find_devices"):
            lines.append("librknn_api.so loaded (rknn_find_devices present)")
        else:
            ok = False
            lines.append("librknn_api.so: rknn_find_devices missing")
    except OSError as e:
        ok = False
        lines.append("librknn_api.so NOT loadable: %s (LD_LIBRARY_PATH=%s)" % (e, cand))

    model = cfg.get("model")
    if model:
        if os.path.exists(model):
            lines.append("model present: %s" % model)
        else:
            # P0 阶段模型尚未转换，不算致命，但标记
            lines.append("model MISSING (P2 生成): %s" % model)

    return ok, lines


def main(argv=None):
    ap = argparse.ArgumentParser(description="petrel-detector (RKNN/NPU person detector)")
    ap.add_argument("--config", default=None, help="config.local.yaml 路径")
    ap.add_argument("--selfcheck", action="store_true", help="仅做依赖/运行时自检后退出")
    args = ap.parse_args(argv)

    cfg = load_config(args.config)

    print("petrel-detector: ready (P0 skeleton)")
    print("  backend : RKNN 1.x on RK1808 NPU (PCIe) via librknn_api.so")
    print("  model   : %s" % cfg.get("model", "(unset)"))
    print("  input   : %sx%s NV12 no-letterbox -> map x1.6,x1.6 -> 1024x768" %
          (cfg.get("input_width", 640), cfg.get("input_height", 480)))

    ok, lines = selfcheck(cfg)
    for l in lines:
        print("  selfcheck: %s" % l)

    if args.selfcheck:
        print("SELFCHK_OK" if ok else "SELFCHK_DEGRADED")
        return 0 if ok else 1

    # P2：在此建立两路 PipeClient 轮询 + rknn_yolo 推理 + set_boxes + 上抛 ctrl
    print("petrel-detector: P0 skeleton — no inference loop (P2 pending).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
