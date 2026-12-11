# -*- coding: utf-8 -*-
"""NPU 高占空比烤机（2026-12-11，散热改进后"RKNN 跑 YOLO 会不会死"复测）。

在设备上运行（cwd=/opt/petrel/src/detector）：
    LD_LIBRARY_PATH=/usr/lib NPU_BURN_N=30000 python3 npu_burn.py

与生产 rknn_bind.infer 完全相同的每帧 API 序列（每帧新建 input/output 结构体；
驱动契约：inputs_set 必须与 run 每帧配对，跨帧复用结构体会卡死在
outputs_get——2026-12-11 实测）。唯一优化：常量输入只 memmove 一次，
绕过生产路径 ~463ms 的 Python 逐元素拷贝，把 e2e 从 657ms（NPU 占空比 2%）
提到 ~44ms（~22fps、占空比 ~30%）——真实热压。
日志写 /userdata/nputest/burn.log（掉电/重启不丢）；SUMMARY DONE_OK = 通过，
3 次累计 API 错误 = FATAL exit 3。
2026-12-11 结果：30000 帧 0 错误，NPU 13.3ms 恒定，soc 42–48°C，DONE_OK。
"""
import os, sys, time, ctypes as C, threading
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
os.chdir(HERE)
import rknn_bind
MODEL = "/opt/petrel/models/yolov5n_640x480.rknn"
N = int(os.environ.get("NPU_BURN_N", "30000"))
LOG = "/userdata/nputest/burn.log"
PHASE = ["init"]
WD_TIMEOUT = 30
def temps():
    o = {}
    for z in ("/sys/class/thermal/thermal_zone0", "/sys/class/thermal/thermal_zone1"):
        try:
            t = open(z + "/type").read().strip()
            o[t] = int(open(z + "/temp").read().strip()) // 1000
        except Exception:
            pass
    return o
def logline(s):
    with open(LOG, "a") as f:
        f.write(s + "\n"); f.flush()
def wd_loop(stop, t0, st):
    last_frame = -1
    while not stop.is_set():
        time.sleep(WD_TIMEOUT)
        if stop.is_set():
            break
        # 真卡死判据：WD_TIMEOUT 秒内帧数零前进（主循环阻塞）
        if st["frame"] == last_frame:
            logline("WATCHDOG: stuck in phase=%s for >%ds (t=%.1fs temp=%s)"
                    % (PHASE[0], WD_TIMEOUT, time.time() - t0, temps()))
        last_frame = st["frame"]
def main():
    t0 = time.time()
    rk = rknn_bind.RKNN(MODEL, rpath="/usr/lib")
    L, ctx = rk.lib, rk.ctx
    api, drv = rk.sdk_version()
    devs = rk.list_devices()
    n = int(rk.in_attr.n_elems)
    logline("START t=%s api=%s drv=%s devs=%s N=%d" % (time.strftime("%H:%M:%S"), api, drv, devs, N))
    # 常量输入：memmove 一次（绕过生产路径 463ms 的 Python 逐元素拷贝）
    rng = __import__("numpy").random.RandomState(9)
    img = rng.randint(0, 256, size=(480, 640, 3), dtype=__import__("numpy").uint8)
    C.memmove(rk._in_buf, img.ctypes.data, n)
    pr = rknn_bind.rknn_perf_run()
    ok = bad = 0
    last = 0.0
    frame = 0
    stop = threading.Event()
    st = {"frame": 0}
    wd = threading.Thread(target=wd_loop, args=(stop, t0, st)); wd.daemon = True; wd.start()
    while frame < N:
        try:
            # 与 rknn_bind.infer 完全相同的每帧序列（每帧新建结构体）
            PHASE[0] = "inputs_set"
            inp = rknn_bind.rknn_input()
            inp.index = 0
            inp.buf = C.cast(rk._in_buf, C.c_void_p)
            inp.size = C.c_uint32(n)
            inp.pass_through = 0
            inp.type = rknn_bind.RKNN_TENSOR_UINT8
            inp.fmt = rknn_bind.RKNN_TENSOR_NHWC
            ins = (rknn_bind.rknn_input * 1)(inp)
            rc0 = L.rknn_inputs_set(ctx, 1, ins)
            PHASE[0] = "run"
            rc1 = L.rknn_run(ctx, None)
            PHASE[0] = "outputs_get"
            outs = (rknn_bind.rknn_output * rk.n_out)()
            for i in range(rk.n_out):
                outs[i].want_float = 0
                outs[i].is_prealloc = 1
                outs[i].index = i
                outs[i].buf = C.c_void_p(rk._out_np[i].ctypes.data)
                outs[i].size = C.c_uint32(rk._out_np[i].nbytes)
            rc2 = L.rknn_outputs_get(ctx, rk.n_out, outs, None)
            PHASE[0] = "outputs_release"
            rc3 = L.rknn_outputs_release(ctx, rk.n_out, outs)
            if rc0 or rc1 or rc2 or rc3:
                raise RuntimeError("rc set/run/get/release=%d/%d/%d/%d" % (rc0, rc1, rc2, rc3))
            ok += 1
            frame += 1
            st["frame"] = frame
        except Exception as e:
            bad += 1
            PHASE[0] = "error-handle"
            logline("t=%.1fs frame=%d ERROR %s: %s" % (time.time() - t0, frame, type(e).__name__, e))
            if bad >= 3:
                logline("FATAL 3 cumulative errors -> abort"); rk.release(); stop.set(); return 3
            try:
                rk.release(); time.sleep(5)
                rk = rknn_bind.RKNN(MODEL, rpath="/usr/lib")
                L, ctx = rk.lib, rk.ctx
                C.memmove(rk._in_buf, img.ctypes.data, int(rk.in_attr.n_elems))
                logline("t=%.1fs re-init ok, continuing" % (time.time() - t0))
            except Exception as e2:
                logline("t=%.1fs RE-INIT FAILED %s -> abort" % (time.time() - t0, e2))
                rk.release(); stop.set(); return 3
        now = time.time()
        if now - last >= 30:
            last = now
            PHASE[0] = "log"
            try:
                L.rknn_query(ctx, rknn_bind.RKNN_QUERY_PERF_RUN, C.byref(pr), C.c_uint32(C.sizeof(pr)))
                nr = pr.run_duration / 1000.0
            except Exception:
                nr = -1.0
            logline("t=%.1fs frame=%d ok=%d err=%d npu_run=%.1fms e2e_fps=%.1f temp=%s"
                    % (now - t0, frame, ok, bad, nr, ok / (now - t0), temps()))
    stop.set()
    L.rknn_query(ctx, rknn_bind.RKNN_QUERY_PERF_RUN, C.byref(pr), C.c_uint32(C.sizeof(pr)))
    wall = time.time() - t0
    logline("SUMMARY n=%d ok=%d err=%d wall=%.1fs e2e_fps=%.1f last_npu_run=%.1fms DONE_OK"
            % (N, ok, bad, wall, ok / wall, pr.run_duration / 1000.0))
    rk.release()
    return 0
if __name__ == "__main__":
    sys.exit(main())

