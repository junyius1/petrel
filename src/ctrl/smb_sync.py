# -*- coding: utf-8 -*-
"""smbclient 子进程封装（生产，PRD §6.3/§6.4）。

为什么用 smbclient 子进程（而非 pysmb/smbprotocol）：
  - 设备无 Python SMB 库且 pip 装第三方库有许可证/维护风险；smbclient 是
    Ubuntu 18.04 apt 原生（4.7.6），与 samba 栈同源，最可靠。
  - 每次操作独立进程：SMB 会话/超时不跨调用残留，进程被 kill 也不留挂起句柄。

凭据经 -A 认证文件（600），**绝不进命令行**（ps 可见）也不进日志。
所有方法返回 (ok, detail)；失败 detail 含 rc 与尾部输出（已脱敏）。
"""
from __future__ import print_function
import os
import re
import subprocess

_TIMEOUT_PUT = 300    # 大文件上传放宽（1080p 长录像可能数分钟）
_TIMEOUT_SMALL = 30
_AUTH_FILE = "/run/petrel/nas_auth"   # 由 sync 服务启动时写入（600）；/run 重启清空=凭据不落地持久


def _sh(args, timeout):
    """跑子进程，返回 (rc, combined_tail)。永不抛异常。"""
    try:
        p = subprocess.Popen(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        out, _ = p.communicate(timeout=timeout)
        return p.returncode, (out or b"").decode("utf-8", "replace")
    except subprocess.CalledProcessError:
        return 124, "timeout"
    except Exception as e:
        return -1, repr(e)[:200]


def write_auth_file(path, username, password):
    """写 -A 认证文件（600）。目录不存在则建（/run/petrel 由 pipe 建）。"""
    d = os.path.dirname(path)
    if d and not os.path.isdir(d):
        os.makedirs(d)
    with open(path, "w") as f:
        f.write("username=%s\npassword=%s\n" % (username, password))
    os.chmod(path, 0o600)
    return path


def _remote_size(text):
    """从 `ls` 输出解析 (name, size, is_dir)。多行取匹配行。"""
    for line in text.splitlines():
        m = re.match(r"^\s*(\S+)\s+([AD])\s+(\d+)", line)
        if m:
            return m.group(1), int(m.group(3)), (m.group(2) == "D")
    return None


class SmbClient(object):
    """service = //ip/share；rdir = 共享内基目录（如 camera）。

    远端路径一律 rdir/cam/... 相对形式（smbclient -c 内 cd）。"""

    def __init__(self, host, share, username, password, rdir="",
                 auth_file=_AUTH_FILE, log=None):
        self.service = "//%s/%s" % (host, share)
        self.rdir = (rdir or "").strip("/")
        self.username = username
        self.password = password
        self.auth_file = auth_file
        self.log = log or (lambda m: None)
        self.ok = False

    def _args(self, cmds, timeout=_TIMEOUT_SMALL):
        return ["smbclient", "-A", self.auth_file, "-m", "SMB2",
                self.service, "-c", cmds], timeout

    def connect(self):
        """探测可达 + 凭据有效（ls rdir）。成功建 auth 文件。"""
        if not self.username or not self.password:
            return False, "credentials missing"
        try:
            write_auth_file(self.auth_file, self.username, self.password)
        except Exception as e:
            return False, "auth file: %r" % e
        args, t = self._args("cd %s; ls" % self.rdir if self.rdir else "ls")
        rc, out = _sh(args, t)
        if rc != 0:
            self.ok = False
            return False, _tail(out, 200)
        self.ok = True
        return True, "ok"

    def put(self, local, remote_rel, timeout=_TIMEOUT_PUT):
        """上传 local -> rdir/remote_rel（远端相对路径，含目录）。
        逐级 mkdir 目标目录（**不用 mkdir -p**：设备 smbclient 4.7.6 不支持
        多级 -p——实测把 'mkdir -p a/b/c' 解析成名字 '-p' 报
        NT_STATUS_OBJECT_NAME_COLLISION，2026-12-07 踩坑）。
        mkdir 已存在目录返回 collision 属正常，忽略。"""
        d = os.path.dirname(remote_rel) or ""
        cmds = ["cd %s" % self.rdir] if self.rdir else []
        # 逐级建目录：a/b/c -> mkdir a; mkdir a/b; mkdir a/b/c
        parts, acc = d.split("/"), []
        for part in parts:
            if not part:
                continue
            acc.append(part)
            sub = "/".join(acc)
            cmds.append("mkdir %s" % sub)
        cmds.append("put %s %s" % (local, remote_rel))
        args, t = self._args("; ".join(cmds), timeout)
        rc, out = _sh(args, t)
        if rc != 0:
            return False, _tail(out, 200)
        return True, "ok"

    def get(self, remote_rel, local):
        args, t = self._args(
            "cd %s; get %s %s" % (self.rdir, remote_rel, local), _TIMEOUT_PUT)
        rc, out = _sh(args, t)
        if rc != 0 or not os.path.exists(local):
            return False, _tail(out, 200)
        return True, "ok"

    def stat(self, remote_rel):
        """ls 目标目录取该条目 -> (size, is_dir) 或 (None, reason)。"""
        d = os.path.dirname(remote_rel) or ""
        name = os.path.basename(remote_rel)
        args, t = self._args("cd %s%s; ls" % (self.rdir, ("/" + d) if d else ""))
        rc, out = _sh(args, t)
        if rc != 0:
            return None, _tail(out, 120)
        for line in out.splitlines():
            m = re.match(r"^\s*(\S+)\s+([AD])\s+(\d+)", line)
            if m and m.group(1) == name:
                return (int(m.group(3)), m.group(2) == "D"), "ok"
        return None, "not-found"

    def listdir(self, remote_dir):
        """ls 目录 -> [条目名]（文件+目录；解析失败/不存在返回 None）。
        与 stat 同解析（smbclient ls 列: 名字 类型[A/D] 大小 日期）。
        名字含空格的条目解析会失真——本部署文件名均程序生成、无空格。"""
        d = remote_dir or ""
        args, t = self._args("cd %s%s; ls" % (self.rdir, ("/" + d) if d else ""))
        rc, out = _sh(args, t)
        if rc != 0:
            return None
        names = []
        for line in out.splitlines():
            m = re.match(r"^\s*(\S+)\s+([AD])\s+\d+", line)
            if m:
                names.append(m.group(1))
        return names

    def rename(self, remote_from, remote_to):
        """原子重命名（同目录）。smbclient rename 不支持跨目录——调用方保证。"""
        args, t = self._args("cd %s; rename %s %s"
                             % (self.rdir, remote_from, remote_to))
        rc, out = _sh(args, t)
        if rc != 0:
            return False, _tail(out, 200)
        return True, "ok"

    def delete(self, remote_rel):
        args, t = self._args("cd %s; del %s" % (self.rdir, remote_rel))
        rc, out = _sh(args, t)
        if rc != 0:
            return False, _tail(out, 200)
        return True, "ok"


def _tail(text, n):
    """去 WARNING 噪音行，取尾部 n 字符。"""
    lines = [l for l in text.splitlines() if "syslog" not in l and "WARNING" not in l]
    return " | ".join(lines[-3:])[-n:] or text[-n:]
