#!/bin/sh
# ============================================================================
# cam-usb-reset — UVC 僵尸相机的 USB 层复位（petrel-pipe 看门狗经 sudo -n 调用）
#
# 背景（2026-12-28 RGB 黑屏事故）：EP17 UVC 相机可进入"僵尸态"——USB 仍枚举
# （lsusb 可见）、/dev/v4l/by-id 符号链接仍在，但驱动不再产帧。此态下 V4L2
# 软件重连（close/reopen + STREAMON）**无效**；必须 USB 层重枚举：
#   首选  drivers/usb 的 unbind/bind（本次事故实证恢复，dmesg "authorized to
#         connect" + uvcvideo 重新 Found）；
#   兜底  设备 sysdir 消失时直接 bind /sys/bus/usb/devices/<port>/authorized
#         0→1（事故恢复序列的另一实证路径）。
# 复位后等 video 节点重新出现再返回（pipe 的重连循环随即自动接帧）。
#
# 权限模型：petrel-pipe 以 firefly 运行，写 /sys/bus/usb 需 root。firefly 属
# %sudo 且本镜像 NOPASSWD（出厂事实），pipe 以 `sudo -n <本脚本>` 提权执行。
# 脚本自身是权限面收敛点：只接受 /sys/bus/usb/devices/<port> 形态入参，
# 只触碰该端口的 unbind/bind/authorized，无其他命令/全局 USB 操作。
#
# 用法: cam-usb-reset.sh <usb_sysfs_dir>
#   <usb_sysfs_dir> 形如 /sys/bus/usb/devices/4-1（pipe 由 by-id 路径解析）。
# 退出码: 0 = 复位成功（video 节点已回来）；1 = 失败/超时（调用方记日志并
#   继续原有 V4L2 重连循环，退避由 pipe 侧 cooldown 控制）。
# 幂等: 对健康设备执行 = 一次 unbind/bind 重枚举（~2-4s 断流），无副作用。
# ============================================================================
set -u

SYS="${1:-}"
case "$SYS" in
  /sys/bus/usb/devices/*) ;;
  *) echo "cam-usb-reset: bad usb sysdir arg: '$SYS'" >&2; exit 2 ;;
esac
NAME="${SYS#/sys/bus/usb/devices/}"
case "$NAME" in
  */* | '' | *' '*) echo "cam-usb-reset: bad port name '$NAME'" >&2; exit 2 ;;
esac

log() { printf 'cam-usb-reset: %s\n' "$*"; }
readf() { [ -r "$1" ] && { cat "$1" 2>/dev/null; return 0; }; return 1; }

# 有界等待：每 0.3s 检查一次 fn（$1=秒数, $2=函数名）
wait_ok() {
  local t="$1" fn="$2" i
  for i in $(seq 1 $((t * 10 / 3))); do
    if $fn; then return 0; fi
    sleep 0.3
  done
  return 1
}
dev_gone()   { [ ! -e "$SYS" ]; }
dev_back()   { [ -e "$SYS/authorized" ]; }
vnode_back() { ls /dev/v4l/by-id/ 2>/dev/null | grep -q '^usb-.*-video-index'; }

log "reset usb device $NAME begin"

# --- 1) 设备已消失（部分死态）：跳过 unbind，直接走 bind ---
if [ ! -e "$SYS" ]; then
  log "sysdir missing before unbind; attempting bind directly"
elif [ -w /sys/bus/usb/drivers/usb/unbind ] && echo "$NAME" > /sys/bus/usb/drivers/usb/unbind 2>/dev/null; then
  log "unbind issued"
  wait_ok 6 dev_gone || log "warn: sysdir still present after unbind wait"
else
  log "warn: unbind write failed; attempting bind"
fi

# --- 2) bind：驱动重新绑定设备 ---
if echo "$NAME" > /sys/bus/usb/drivers/usb/bind 2>/dev/null; then
  log "bind issued"
  wait_ok 12 dev_back || log "warn: sysdir not back after bind"
else
  log "warn: bind write failed"
fi

# --- 3) 兜底：authorized 0→1 强制重枚举（unbind/bind 均未奏效时）---
if ! dev_back; then
  log "fallback: authorized 0->1"
  echo 0 > "$SYS/authorized" 2>/dev/null
  sleep 1
  echo 1 > "$SYS/authorized" 2>/dev/null
  wait_ok 12 dev_back || log "warn: sysdir still missing after authorized toggle"
fi

# --- 4) 等 video 节点重新出现（pipe 经 by-id 路径重连，节点即恢复点）---
if wait_ok 20 vnode_back; then
  log "video node re-appeared; reset OK"
  exit 0
fi
log "video node not back after reset; leaving to pipe reconnect loop"
exit 1
