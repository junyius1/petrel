# -*- coding: utf-8 -*-
"""resolve_model 分支单测（主机可跑，无设备依赖）。"""
import os, sys
sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "src", "detector"))
import main

RKNN = "/opt/petrel/models/yolov5n_640x480.rknn"
ONNX = "/opt/petrel/models/yolov5n_640x480_sim.onnx"

cases = [
    # (desc, dsec, expect_model, expect_error)
    ("auto 缺省 -> 直接用 model 键(.onnx)",
     {"model": ONNX}, ONNX, False),
    ("auto 缺省 -> 直接用 model 键(.rknn)",
     {"model": RKNN}, RKNN, False),
    ("backend=rknn + models 段 -> 取 models.rknn",
     {"model": ONNX, "backend": "rknn", "models": {"rknn": RKNN, "onnx": ONNX}}, RKNN, False),
    ("backend=onnx + models 段 -> 取 models.onnx",
     {"model": RKNN, "backend": "onnx", "models": {"rknn": RKNN, "onnx": ONNX}}, ONNX, False),
    ("backend=rknn 无 models 段 -> 回退 model 键(扩展名一致)",
     {"model": RKNN, "backend": "rknn"}, RKNN, False),
    ("backend=rknn 但 model 是 .onnx -> 报错防误配",
     {"model": ONNX, "backend": "rknn"}, None, True),
    ("backend=onnx 但 model 是 .rknn -> 报错防误配",
     {"model": RKNN, "backend": "onnx"}, None, True),
    ("backend=rknn 且 model/models 全空 -> 报错",
     {"backend": "rknn"}, None, True),
    ("backend 非法值 -> 报错",
     {"model": RKNN, "backend": "cuda"}, None, True),
    ("backend 大小写/空白容忍 'RKNN ' -> rknn",
     {"model": RKNN, "backend": " RKNN "}, RKNN, False),
    ("backend=auto 显式 -> 用 model 键",
     {"model": ONNX, "backend": "auto"}, ONNX, False),
]

fails = 0
for desc, dsec, expect, expect_err in cases:
    try:
        got = main.resolve_model(dsec.get("model"), dsec)
        if expect_err:
            print("FAIL  %s -> 期望 ValueError, 实得 %r" % (desc, got)); fails += 1
        elif got != expect:
            print("FAIL  %s -> 期望 %s, 实得 %r" % (desc, expect, got)); fails += 1
        else:
            print("ok    %s -> %s" % (desc, got))
    except ValueError as e:
        if not expect_err:
            print("FAIL  %s -> 意外 ValueError: %s" % (desc, e)); fails += 1
        else:
            print("ok    %s -> ValueError: %s" % (desc, e))

# detector_cfg 集成：解析后 model 被替换，下游按扩展名选后端
cfgd = main.detector_cfg({"model": ONNX, "backend": "rknn",
                          "models": {"rknn": RKNN, "onnx": ONNX}})
assert cfgd["model"] == RKNN, cfgd["model"]
print("ok    detector_cfg 集成: backend=rknn -> model=%s (下游选 RKNN 后端)" % cfgd["model"])

print("\n%s" % ("ALL PASS (%d)" % len(cases) if fails == 0 else "FAILURES=%d" % fails))
sys.exit(1 if fails else 0)
