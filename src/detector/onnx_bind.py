# -*- coding: utf-8 -*-
"""onnx_bind.py — ONNX Runtime CPU 推理后端（NPU 故障降级路线）

背景（2026-12-11）：RK1808 NPU 硬件故障（USB 枚举 error -71，连番固件重刷
无效），detector 切回 ONNX Runtime CPU 推理。本模块与 rknn_bind.py 并列，
由 main.py 按模型扩展名选择（.onnx -> 本模块，.rknn -> rknn_bind）。

接口约定（与 RKNN 路径的输出契约一致，decode_yolo 零改动）：
  - 输入：(H, W, 3) uint8 NHWC（与 rknn_bind.infer 相同入参）
  - 前处理：RGB -> NCHW float32 -> /255（金标准验证：与 yolov5 pytorch
    参考 raw 卷积输出 max|diff| < 2e-5，输入尺度 0-1 为 yolov5 训练口径）
  - 输出：3 个 float32 raw 张量 (1, 255, gy, gx)（d0/d1/d2，顺序任意，
    decode_yolo._match_stride 按 stride 自匹配）+ run_us（墙钟微秒）

设备依赖（firefly user site，不污染系统）：
  - onnxruntime 1.10.0（aarch64 cp36 轮子；1.11+ 无 cp36 aarch64 构建）
  - numpy >= 1.19.5（源码编译，不链 OpenBLAS——预编译轮子内嵌 OpenBLAS
    含 A53 非法指令 dotprod，import 即 SIGILL；本板 CPU=2xA72+4xA53 无
    dotprod，源码编译版实测无此问题）
线程策略：
  - intra_op=2（实测甜点：A72 双核 ~360ms/帧；>2 线程 ORT 并行开销反超）
  - inter_op=1
  不绑核：cpufreq/调度器动态调频，绑定反而可能落到慢核（实测 A53 单核
  1535ms vs 调度默认 A72 615ms）。
"""
import ctypes.util
import time


class OnnxError(Exception):
    pass


class ONNX(object):
    """yolov5n ONNX 推理封装。生命周期：__init__ 加载会话，infer 逐帧，
    release 释放。infer 线程不安全（单 detector 进程单线程调用，同 rknn）。"""

    def __init__(self, model, intra_op_threads=2, inter_op_threads=1):
        try:
            import onnxruntime as ort
        except ImportError as e:
            raise OnnxError("onnxruntime import failed: %r" % (e,))
        self.ort = ort
        self._sess = None
        o = ort.SessionOptions()
        # ORT 1.10 cp36: 属性赋值（无 set_* setter）
        o.intra_op_num_threads = intra_op_threads
        o.inter_op_num_threads = inter_op_threads
        t0 = time.time()
        try:
            self._sess = ort.InferenceSession(
                model, sess_options=o, providers=["CPUExecutionProvider"])
        except Exception as e:
            raise OnnxError("InferenceSession load failed: %r" % (e,))
        self._load_ms = (time.time() - t0) * 1000.0
        # 输入名/形状
        inp = self._sess.get_inputs()[0]
        self.in_name = inp.name
        dims = inp.shape  # [1, 3, H, W]
        self.in_w = int(dims[3])
        self.in_h = int(dims[2])
        outs = self._sess.get_outputs()
        self._out_names = [o.name for o in outs]
        # 变体判定（决定后处理走 v5 还是 v8 解码）：
        #   v5 = 3 个 raw 卷积张量 (1,255,gy,gx)
        #   v8 = 单张量 (1, 4+nc, n)  anchor-free，框/置信度已解码
        # 以"输出个数"判别最稳（v5 恒 3 个，v8 恒 1 个）。
        self.variant = "v8" if len(outs) == 1 else "v5"
        import numpy as np
        self._np = np

    def version(self):
        return ("onnxruntime", self.ort.__version__)

    def infer(self, img_nhwc_uint8):
        """img_nhwc_uint8: (H,W,3) uint8 NHWC。
        返回 (3 个 float32 array (1,255,gy,gx), run_us)。顺序 = 模型输出序
        （decode_yolo 按 stride 自匹配，无需排序）。"""
        np = self._np
        t0 = time.time()
        x = img_nhwc_uint8
        if x.ndim == 3:
            # (H,W,3) NHWC -> (1,3,H,W) NCHW（selfcheck / 单帧调用）
            x = x.transpose(2, 0, 1)[None]
        else:
            # (N,H,W,3) -> (N,3,H,W)
            x = x.transpose(0, 3, 1, 2)
        x = x.astype(np.float32)
        x /= 255.0  # yolov5 训练口径 0-1
        out = self._sess.run(self._out_names, {self.in_name: x})
        run_us = int((time.time() - t0) * 1e6)
        return list(out), run_us

    def release(self):
        self._sess = None

    __del__ = release
