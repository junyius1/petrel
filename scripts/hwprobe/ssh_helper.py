"""Petrel 硬件调查 SSH helper（仅调查/部署脚本使用，非业务代码）。

凭据从项目根 credentials.local.yaml 读取（该文件被 .gitignore 排除，绝不入库）。
密码不写进任何代码、日志或 git。
"""
import os
import sys

import paramiko

PROJECT_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
CRED_FILE = os.path.join(PROJECT_ROOT, "credentials.local.yaml")


def _load_creds():
    """极简 YAML 子集解析（只支持本项目 credentials 文件的 2 层结构）。"""
    data = {}
    stack = [(0, data)]
    with open(CRED_FILE, "r", encoding="utf-8") as f:
        for raw in f:
            line = raw.rstrip("\n")
            if not line or line.lstrip().startswith("#"):
                continue
            indent = len(line) - len(line.lstrip())
            key, _, val = line.strip().partition(":")
            val = val.strip().strip('"').strip("'")
            while stack and indent < stack[-1][0]:
                stack.pop()
            if val == "":
                new = {}
                stack[-1][1][key.strip()] = new
                stack.append((indent + 2, new))
            else:
                stack[-1][1][key.strip()] = val
    return data


class DeviceSSH:
    def __init__(self, ip, user, password, connect_timeout=10):
        self.client = paramiko.SSHClient()
        self.client.set_missing_host_key_policy(paramiko.AutoAddPolicy())
        self.client.connect(
            hostname=ip,
            username=user,
            password=password,
            timeout=connect_timeout,
            allow_agent=False,
            look_for_keys=False,
        )

    def run(self, cmd, timeout=60):
        """运行命令，返回 (exit_code, stdout, stderr)。密码/敏感词不会出现在输出里。"""
        stdin, stdout, stderr = self.client.exec_command(cmd, timeout=timeout)
        exit_code = stdout.channel.recv_exit_status()
        out = stdout.read().decode("utf-8", errors="replace")
        err = stderr.read().decode("utf-8", errors="replace")
        return exit_code, out, err

    def get(self, remote, local, use_exec=False):
        """下载文件。use_exec=True 时走 exec 通道（SFTP 命名空间异常时用）。"""
        if not use_exec:
            sftp = self.client.open_sftp()
            try:
                sftp.get(remote, local)
                return
            finally:
                sftp.close()
        # exec 通道读原始二进制
        stdin, stdout, stderr = self.client.exec_command(f"cat {remote}", timeout=120)
        with open(local, "wb") as f:
            while True:
                chunk = stdout.channel.recv(65536)
                if not chunk:
                    break
                f.write(chunk)

    def put(self, local, remote, mode=None):
        """SFTP 上传。"""
        sftp = self.client.open_sftp()
        try:
            sftp.put(local, remote)
            if mode is not None:
                sftp.chmod(remote, mode)
        finally:
            sftp.close()

    def close(self):
        self.client.close()


def get_device():
    creds = _load_creds()["rk3399pro"]
    return DeviceSSH(creds["ip"], creds["ssh_user"], creds["ssh_password"])


if __name__ == "__main__":
    d = get_device()
    code, out, err = d.run("echo HW_PROBE_OK && uname -a")
    print(code, out.strip(), err.strip())
    d.close()
