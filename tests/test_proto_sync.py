# -*- coding: utf-8 -*-
"""
P0 主机单测：UDS 协议常量两侧一致性（common/proto.h <-> common/proto.py）

proto.h 与 proto.py 是同一协议的 C/Py 两个绑定，必须保持一致，
否则 pipe(C) 与 detector/ctrl(Py) 会静默通信失败。本测试解析两侧常量并逐项比对。
"""
import os
import re
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "common"))

import proto as py_proto  # noqa: E402

PROTO_H = os.path.join(REPO, "common", "proto.h")


def parse_c_enum(path):
    txt = open(path, encoding="utf-8").read()
    m = re.search(r"enum\s*\{(.*?)\}", txt, re.S)
    assert m, "enum block not found in %s" % path
    consts = {}
    for name, val in re.findall(r"(PRT_[A-Z_]+)\s*=\s*(\d+)", m.group(1)):
        consts[name] = int(val)
    return consts


def test_message_type_constants_match():
    c = parse_c_enum(PROTO_H)
    expected = {
        "PRT_SET_BOXES": 1,
        "PRT_REQUEST_FRAME": 2,
        "PRT_START_REC": 3,
        "PRT_STOP_REC": 4,
        "PRT_STATS": 5,
        "PRT_PING": 6,
        "PRT_REQUEST_OVERLAY": 7,
    }
    assert c == expected, "C enum mismatch: %r" % c
    for k, v in expected.items():
        assert getattr(py_proto, k) == v, "proto.py %s != %d" % (k, v)


def test_socket_name_contract():
    # 两侧 socket 命名契约：/run/petrel/pipe-<cam>.sock
    txt = open(PROTO_H, encoding="utf-8").read()
    assert 'PRT_SOCKET_DIR   "/run/petrel"' in txt
    assert "/run/petrel" in py_proto.PRT_SOCKET_DIR, py_proto.PRT_SOCKET_DIR
    assert py_proto.socket_path("rgb").endswith("pipe-rgb.sock")
    assert py_proto.socket_path("nir").endswith("pipe-nir.sock")


if __name__ == "__main__":
    fails = 0
    for fn in (test_message_type_constants_match, test_socket_name_contract):
        try:
            fn()
            print("PASS %s" % fn.__name__)
        except AssertionError as e:
            fails += 1
            print("FAIL %s: %s" % (fn.__name__, e))
    sys.exit(1 if fails else 0)
