#!/usr/bin/env python3
"""RGA 硬件画框 + MPP 硬件编码 POC（在 RK3399Pro 设备上编译并运行）。

验证两个关键问题:
  T1: RGA color fill 能否在 NV12 上画矩形（虚拟地址读回逐像素校验 + PPM 导出）
  T2: RGA 分配的 DMA fd 能否经 mpp_buffer_import(EXT_DMA) 零拷贝送入 MPP H.264 编码器

用法: python3 scripts/hwprobe/run_rga_poc.py [nframes]
产物: 设备 /tmp/_rga_box.{264,mp4,ppm,time.txt}; 本地 rga_poc/artifacts/ 留档
"""
import os
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ssh_helper import get_device  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
rga_poc = os.path.join(HERE, "rga_poc")
SRC = os.path.join(rga_poc, "rga_drawbox_poc.c")
RUNSH = os.path.join(rga_poc, "run.sh")
REMOTE_DIR = "/tmp/rga_poc"
ART = os.path.join(rga_poc, "artifacts")

ENV_CHECKS = [
    ("uname", "uname -m; cat /etc/os-release | head -2"),
    ("rga-dev", "ls -l /dev/rga* 2>&1"),
    ("rga-lib", "ls /usr/lib/aarch64-linux-gnu/librga* /usr/lib/aarch64-linux-gnu/librockchip_mpp* 2>&1"),
    ("rga-headers", "ls /usr/include/rga/ 2>&1"),
    ("mpp-headers", "ls /usr/include/rockchip/rk_mpi.h /usr/include/rockchip/rk_venc_cmd.h 2>&1"),
    ("ffmpeg", "ffmpeg -version 2>/dev/null | head -1"),
]


def main():
    nframes = sys.argv[1] if len(sys.argv) > 1 else "300"
    os.makedirs(ART, exist_ok=True)
    for name in os.listdir(ART):  # 清掉上次失败运行留下的旧产物，避免误判
        os.remove(os.path.join(ART, name))
    d = get_device()
    try:
        for tag, cmd in ENV_CHECKS:
            code, out, err = d.run(cmd, timeout=30)
            body = (out or err or "").strip()
            print(f"[{tag}] (exit={code})\n{body}\n" + "-" * 60)

        print("[upload] 上传源码与 run.sh")
        d.run(f"mkdir -p {REMOTE_DIR}", timeout=15)
        d.put(SRC, f"{REMOTE_DIR}/rga_drawbox_poc.c")
        d.put(RUNSH, f"{REMOTE_DIR}/run.sh")
        d.run(f"chmod +x {REMOTE_DIR}/run.sh", timeout=15)

        print(f"[run] 设备端编译+运行 (nframes={nframes})，CPU 采样用 /usr/bin/time -v")
        t0 = time.time()
        code, out, err = d.run(f"bash {REMOTE_DIR}/run.sh {nframes}", timeout=300)
        print(f"elapsed={time.time() - t0:.1f}s exit={code}")
        print(out)
        if err.strip():
            print("STDERR:", err[-1500:])

        print("[verify] ffmpeg 解 MP4 抽帧 + 像素级验证红框")
        vcode, vout, verr = d.run(
            "ffmpeg -y -loglevel error -i /tmp/_rga_box.mp4 -vframes 1 /tmp/_rga_box_first.png && "
            "ls -l /tmp/_rga_box.mp4 /tmp/_rga_box_first.png && "
            "python3 - <<'PYEOF'\n"
            "import struct\n"
            "d = open('/tmp/_rga_box_first.png','rb').read()\n"
            "w, h = struct.unpack('>II', d[16:24])\n"
            "print('first_frame', w, 'x', h)\n"
            "PYEOF",
            timeout=60)
        print(vout)
        if verr.strip():
            print("STDERR:", verr[-800:])

        print("[download] 拉回产物")
        for name in ("/tmp/_rga_box.264", "/tmp/_rga_box.mp4", "/tmp/_rga_box.ppm",
                     "/tmp/_rga_box.time.txt", "/tmp/_rga_box_first.png"):
            local = os.path.join(ART, os.path.basename(name))
            try:
                d.get(name, local)
                print(f"  saved {local} ({os.path.getsize(local)} bytes)")
            except Exception as e:
                print(f"  skip {name}: {e}")

        if os.path.exists(os.path.join(ART, "_rga_box_first.png")):
            check_frame_box(os.path.join(ART, "_rga_box_first.png"))
        print("\n=== POC 结束 ===")
    finally:
        d.close()


def check_frame_box(png_path):
    """纯 Python 无 PIL 解码 PNG: 确认 1024x768 且框区像素偏红、框心偏灰。"""
    import zlib

    data = open(png_path, "rb").read()
    if not data.startswith(b"\x89PNG\r\n\x1a\n"):
        print("[frame-check] 不是合法 PNG（编码可能失败），跳过")
        return
    w, h = struct.unpack(">II", data[16:24])
    bit_depth, color_type = data[24], data[25]
    print(f"[frame-check] {w}x{h} bit_depth={bit_depth} color_type={color_type}")
    if (bit_depth, color_type) != (8, 2):
        print("[frame-check] 非 8bit RGB, 跳过像素检查")
        return

    # 解析 IDAT, 还原扫描线
    pos, idat, ihdr_end = 8, b"", 33
    while pos < len(data):
        ln = struct.unpack(">I", data[pos:pos + 4])[0]
        typ = data[pos + 4:pos + 8]
        if typ == b"IDAT":
            idat += data[pos + 8:pos + 8 + ln]
        pos += 12 + ln
    raw = zlib.decompress(idat)
    stride = w * 3 + 1
    rows = [raw[i * stride:(i + 1) * stride] for i in range(h)]
    prev = bytearray(w * 3)
    px = []
    for r in range(h):
        line = bytearray(rows[r][1:])
        f = rows[r][0]
        if f == 1:  # Sub
            for i in range(3, len(line)):
                line[i] = (line[i] + line[i - 3]) & 255
        elif f == 2:  # Up
            for i in range(len(line)):
                line[i] = (line[i] + prev[i]) & 255
        elif f == 3:  # Average
            for i in range(len(line)):
                a = line[i - 3] if i >= 3 else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 255
        elif f == 4:  # Paeth
            for i in range(len(line)):
                a = line[i - 3] if i >= 3 else 0
                b = prev[i]
                c = prev[i - 3] if i >= 3 else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 255
        px.append(bytes(line))
        prev = line

    def at(x, y):
        return px[y][x * 3], px[y][x * 3 + 1], px[y][x * 3 + 2]

    # POC 框: x=200..599, y=150..449, t=6
    pts = {
        "top(400,153)": at(400, 153),
        "left(203,300)": at(203, 300),
        "center(399,299)": at(399, 299),
        "outside(50,40)": at(50, 40),
    }
    for k, v in pts.items():
        print(f"[frame-check] {k} = RGB{v}")
    top = pts["top(400,153)"]
    center = pts["center(399,299)"]
    box_ok = top[0] > 150 and top[0] > top[1] + 40 and top[0] > top[2] + 40
    center_ok = abs(center[0] - center[1]) < 30 and abs(center[1] - center[2]) < 30
    print(f"[frame-check] 结论: 红框={'通过' if box_ok else '未通过'}, 空心={'通过' if center_ok else '未通过'}")


if __name__ == "__main__":
    main()
