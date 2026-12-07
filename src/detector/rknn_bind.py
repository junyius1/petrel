# -*- coding: utf-8 -*-
"""RKNN 1.x C API 纯 ctypes 绑定（设备端，零第三方依赖）。

加载 librknn_api.so（rknnlite wheel 自带 /usr/lib 均可），封装
init/query/inputs_set/run/outputs_get/outputs_release/destroy。
输出默认 want_float=0 → 量化 uint8，需 (u8 - zp) * scale 反量化（调用方做）。
"""
import ctypes
import ctypes.util
import os

# ---- 常量（与 rknn_api.h 1.7.5 对齐）----
RKNN_SUCC = 0
RKNN_ERR_TIMEOUT = -2
RKNN_ERR_DEVICE_UNAVAILABLE = -3
RKNN_ERR_PARAM_INVALID = -5
RKNN_ERR_MODEL_INVALID = -6
RKNN_ERR_CTX_INVALID = -7
RKNN_ERR_INPUT_INVALID = -8
RKNN_ERR_OUTPUT_INVALID = -9

RKNN_QUERY_IN_OUT_NUM = 0
RKNN_QUERY_INPUT_ATTR = 1
RKNN_QUERY_OUTPUT_ATTR = 2
RKNN_QUERY_PERF_RUN = 4
RKNN_QUERY_SDK_VERSION = 5

RKNN_TENSOR_FLOAT32 = 0
RKNN_TENSOR_UINT8 = 3
RKNN_TENSOR_NCHW = 0
RKNN_TENSOR_NHWC = 1

RKNN_MAX_DIMS = 16
RKNN_MAX_NAME_LEN = 256
RKNN_MAX_DEVS = 256
RKNN_MAX_DEV_LEN = 64


class RKNNError(Exception):
    pass


class rknn_input_output_num(ctypes.Structure):
    _fields_ = [("n_input", ctypes.c_uint32),
                ("n_output", ctypes.c_uint32)]


class rknn_tensor_attr(ctypes.Structure):
    _fields_ = [("index", ctypes.c_uint32),
                ("n_dims", ctypes.c_uint32),
                ("dims", ctypes.c_uint32 * RKNN_MAX_DIMS),
                ("name", ctypes.c_char * RKNN_MAX_NAME_LEN),
                ("n_elems", ctypes.c_uint32),
                ("size", ctypes.c_uint32),
                ("fmt", ctypes.c_int),
                ("type", ctypes.c_int),
                ("qnt_type", ctypes.c_int),
                ("fl", ctypes.c_int8),
                ("zp", ctypes.c_uint32),
                ("scale", ctypes.c_float)]


class rknn_input(ctypes.Structure):
    _fields_ = [("index", ctypes.c_uint32),
                ("buf", ctypes.c_void_p),
                ("size", ctypes.c_uint32),
                ("pass_through", ctypes.c_uint8),
                ("type", ctypes.c_int),
                ("fmt", ctypes.c_int)]


class rknn_output(ctypes.Structure):
    _fields_ = [("want_float", ctypes.c_uint8),
                ("is_prealloc", ctypes.c_uint8),
                ("index", ctypes.c_uint32),
                ("buf", ctypes.c_void_p),
                ("size", ctypes.c_uint32)]


class rknn_perf_run(ctypes.Structure):
    _fields_ = [("run_duration", ctypes.c_int64)]


class rknn_sdk_version(ctypes.Structure):
    _fields_ = [("api_version", ctypes.c_char * 256),
                ("drv_version", ctypes.c_char * 256)]


class rknn_devices_id(ctypes.Structure):
    _fields_ = [("n_devices", ctypes.c_uint32),
                ("types", ctypes.c_char * RKNN_MAX_DEVS * RKNN_MAX_DEV_LEN),
                ("ids", ctypes.c_char * RKNN_MAX_DEVS * RKNN_MAX_DEV_LEN)]


def _errname(rc):
    return {RKNN_ERR_TIMEOUT: "TIMEOUT", RKNN_ERR_DEVICE_UNAVAILABLE: "DEVICE_UNAVAILABLE",
            RKNN_ERR_PARAM_INVALID: "PARAM_INVALID", RKNN_ERR_MODEL_INVALID: "MODEL_INVALID",
            RKNN_ERR_CTX_INVALID: "CTX_INVALID", RKNN_ERR_INPUT_INVALID: "INPUT_INVALID",
            RKNN_ERR_OUTPUT_INVALID: "OUTPUT_INVALID"}.get(rc, "rc=%d" % rc)


def _candidate_paths(rpath):
    cands = []
    if rpath:
        cands.append(os.path.join(rpath, "librknn_api.so"))
    home = os.path.expanduser("~")
    cands.append(os.path.join(home, ".local/lib/python3.6/site-packages",
                              "rknnlite/api/lib/hardware/LION_PUMA/linux-aarch64/librknn_api.so"))
    cands.append("/usr/lib/librknn_api.so")
    cands.append("/usr/local/lib/librknn_api.so")
    return cands


def load_lib(rpath=None):
    """加载 librknn_api.so。先试显式路径，再试 CDLL 搜索（LD_LIBRARY_PATH）。"""
    last = None
    for p in _candidate_paths(rpath):
        if os.path.exists(p):
            try:
                return ctypes.CDLL(p), p
            except OSError as e:
                last = e
    # 回退：依赖动态链接器搜索
    for name in ("librknn_api.so",):
        try:
            return ctypes.CDLL(name), name
        except OSError as e:
            last = e
    raise RKNNError("cannot load librknn_api.so: %s" % last)


class RKNN(object):
    def __init__(self, model_path, rpath=None):
        self.lib, self.libpath = load_lib(rpath)
        L = self.lib
        L.rknn_find_devices.restype = ctypes.c_int
        L.rknn_init.restype = ctypes.c_int
        L.rknn_destroy.restype = ctypes.c_int
        L.rknn_query.restype = ctypes.c_int
        L.rknn_inputs_set.restype = ctypes.c_int
        L.rknn_run.restype = ctypes.c_int
        L.rknn_outputs_get.restype = ctypes.c_int
        L.rknn_outputs_release.restype = ctypes.c_int
        self.libpath_model = model_path
        with open(model_path, "rb") as f:
            self.model = f.read()
        self.model_size = len(self.model)
        self.ctx = ctypes.c_uint64(0)
        rc = L.rknn_init(ctypes.byref(self.ctx), self.model,
                         ctypes.c_uint32(self.model_size), ctypes.c_uint32(0))
        if rc != RKNN_SUCC:
            raise RKNNError("rknn_init failed: %s" % _errname(rc))
        self.io = rknn_input_output_num()
        rc = L.rknn_query(self.ctx, RKNN_QUERY_IN_OUT_NUM,
                          ctypes.byref(self.io), ctypes.c_uint32(ctypes.sizeof(self.io)))
        if rc != RKNN_SUCC:
            raise RKNNError("rknn_query IN_OUT_NUM failed: %s" % _errname(rc))
        self.n_in, self.n_out = self.io.n_input, self.io.n_output
        self.in_attr = self._query_attr(RKNN_QUERY_INPUT_ATTR, 0)
        self.out_attrs = [self._query_attr(RKNN_QUERY_OUTPUT_ATTR, i) for i in range(self.n_out)]
        # P8: 输入/输出 buffer 预分配并跨 infer 复用。
        # 长稳实证：每次 infer 新建输入 buffer 时 RSS 按 ~0.88MB/次（恰为
        # 640x480x3 输入尺寸）线性上涨，~200 次后驱动内部池才回收一次
        # （锯齿状内存）。复用同一 buffer 后驱动滞留封顶一份，消除锯齿。
        import numpy as np
        self._in_buf = (ctypes.c_uint8 * int(self.in_attr.n_elems))()
        self._out_np = []
        for i in range(self.n_out):
            a = self.out_attrs[i]
            dt = np.uint8 if a.type == RKNN_TENSOR_UINT8 else np.float32
            self._out_np.append(np.zeros(int(a.n_elems), dtype=dt))

    def _query_attr(self, cmd, idx):
        a = rknn_tensor_attr()
        a.index = idx
        rc = self.lib.rknn_query(self.ctx, cmd, ctypes.byref(a),
                                 ctypes.c_uint32(ctypes.sizeof(a)))
        if rc != RKNN_SUCC:
            raise RKNNError("rknn_query attr failed: %s" % _errname(rc))
        return a

    def sdk_version(self):
        v = rknn_sdk_version()
        rc = self.lib.rknn_query(self.ctx, RKNN_QUERY_SDK_VERSION,
                                 ctypes.byref(v), ctypes.c_uint32(ctypes.sizeof(v)))
        if rc != RKNN_SUCC:
            return ("?", "?")
        return (v.api_version.decode(errors="replace").strip("\x00"),
                v.drv_version.decode(errors="replace").strip("\x00"))

    def list_devices(self):
        d = rknn_devices_id()
        rc = self.lib.rknn_find_devices(ctypes.byref(d))
        if rc != RKNN_SUCC:
            return []
        res = []
        types = bytes(bytearray(d.types))
        ids = bytes(bytearray(d.ids))
        for i in range(d.n_devices):
            t = types[i * RKNN_MAX_DEV_LEN:(i + 1) * RKNN_MAX_DEV_LEN].split(b"\x00")[0].decode()
            idv = ids[i * RKNN_MAX_DEV_LEN:(i + 1) * RKNN_MAX_DEV_LEN].split(b"\x00")[0].decode()
            res.append((t, idv))
        return res

    def infer(self, img_nhwc_uint8):
        """img_nhwc_uint8: (H, W, 3) uint8 NHWC。返回 (n_out 个 float32 array (n_elems,)) + run_us。
        反量化：(u8 - zp) * scale；want_float=0。
        输入/输出 buffer 复用 __init__ 预分配（见 P8 注释）。"""
        import numpy as np
        arr = img_nhwc_uint8.reshape(-1)
        # 拷入预分配输入 buffer（不再每帧新建 ~0.88MB ctypes 数组）
        self._in_buf[:] = arr
        inp = rknn_input()
        inp.index = 0
        inp.buf = ctypes.cast(self._in_buf, ctypes.c_void_p)
        inp.size = ctypes.c_uint32(arr.nbytes)
        inp.pass_through = 0
        inp.type = RKNN_TENSOR_UINT8
        inp.fmt = RKNN_TENSOR_NHWC
        ins = (rknn_input * 1)(inp)
        rc = self.lib.rknn_inputs_set(self.ctx, 1, ins)
        if rc != RKNN_SUCC:
            raise RKNNError("rknn_inputs_set: %s" % _errname(rc))
        rc = self.lib.rknn_run(self.ctx, None)
        if rc != RKNN_SUCC:
            raise RKNNError("rknn_run: %s" % _errname(rc))
        outs = (rknn_output * self.n_out)()
        for i in range(self.n_out):
            bufarr = self._out_np[i]
            outs[i].want_float = 0
            outs[i].is_prealloc = 1
            outs[i].index = i
            outs[i].buf = ctypes.c_void_p(bufarr.ctypes.data)
            outs[i].size = ctypes.c_uint32(bufarr.nbytes)
        rc = self.lib.rknn_outputs_get(self.ctx, self.n_out, outs, None)
        if rc != RKNN_SUCC:
            raise RKNNError("rknn_outputs_get: %s" % _errname(rc))
        res = []
        for i in range(self.n_out):
            a = self.out_attrs[i]
            raw = self._out_np[i].copy()
            if a.qnt_type == 2 and a.type == RKNN_TENSOR_UINT8:  # AFFINE_UINT8
                res.append((raw.astype(np.float32) - float(a.zp)) * float(a.scale))
            else:
                res.append(raw.astype(np.float32))
        # perf
        pr = rknn_perf_run()
        self.lib.rknn_query(self.ctx, RKNN_QUERY_PERF_RUN, ctypes.byref(pr),
                            ctypes.c_uint32(ctypes.sizeof(pr)))
        run_us = pr.run_duration
        rc = self.lib.rknn_outputs_release(self.ctx, self.n_out, outs)
        return res, run_us

    def release(self):
        if self.ctx:
            self.lib.rknn_destroy(self.ctx)
            self.ctx = ctypes.c_uint64(0)
        self.lib = None
    __del__ = release
