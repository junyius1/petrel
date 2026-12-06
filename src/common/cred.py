# -*- coding: utf-8 -*-
"""petrel 凭据加载（生产侧）。

独立 600 权限凭据文件（PRD §6.1/§14.13：SMB 密码、ntfy token 不硬编码、不入库）。
文件格式为 2 层 YAML 子集（与 scripts/hwprobe/ssh_helper._load_creds 同构，
但本文件为生产代码、不依赖 probe 工具）。

示例 credentials.yaml (chmod 600)：
    nas:
      smb_username: petrel
      smb_password: <secret>
    ntfy:
      token: <token>

读取失败/缺文件不抛异常（返回 {} 或 None），由调用方决定降级语义
（NAS 不可用不得影响录像，PRD §10）。
"""
from __future__ import print_function
import os


def load_credentials(path):
    """读 2 层 YAML 子集 -> dict。缺文件/坏格式返回 {}。"""
    if not path or not os.path.exists(path):
        return {}
    data = {}
    stack = [(0, data)]
    try:
        f = open(path, "r")
    except Exception:
        return {}
    with f:
        for raw in f:
            line = raw.rstrip("\n")
            if not line or line.lstrip().startswith("#"):
                continue
            indent = len(line) - len(line.lstrip())
            k, _, v = line.strip().partition(":")
            v = v.strip().strip('"').strip("'")
            while stack and indent < stack[-1][0]:
                stack.pop()
            k = k.strip()
            if not k:
                continue
            if v == "":
                child = {}
                stack[-1][1][k] = child
                stack.append((indent + 2, child))
            else:
                stack[-1][1][k] = v
    return data


def get_cred(creds, section, key):
    """creds[section][key]，任一层缺失返回 None。"""
    if not creds:
        return None
    sec = creds.get(section)
    if not isinstance(sec, dict):
        return None
    v = sec.get(key)
    return v if v else None
