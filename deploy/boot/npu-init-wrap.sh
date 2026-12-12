#!/bin/sh
# ============================================================================
# Petrel NPU init wrapper（2026-12-12，NPU 冷启动排查 第 1 步：纯观察）
#
# 背景：NPU (Aveo S11 / RK1808, USB Bus-Powered) 每次主设备 boot 都必须
# 重新下载固件到其 RAM（npu_upgrade: loader->uboot->trust->boot, ~25MB,
# 15-30s）——芯片无持久 flash、ROM 只支持 USB 下载引导，刷不掉。
# 冷断电后 NPU 常先以 MSC 恢复模式 (2207:180a) 枚举而非 ACM 工作模式
# (2207:1005)，vendor npu-image.sh 无视 npu_upgrade 退出码、无条件打印
# "update npu image ok"，服务永远 active => 失败不可见 => detector 60s
# 超时 => 整机 AUTO REBOOT 循环（12 分钟/轮，20-50 分钟才自愈）。
#
# 本 wrapper：
#   - 完整包在 vendor /usr/bin/npu-init 外（经 systemd drop-in 指过来）
#   - 每次 boot 记录：启动前 NPU USB 模式、vendor 流程真实耗时/退出码、
#     /tmp/npu.log 全量快照（/tmp 重启即清，必须持久化）、刷后 ACM 绑定
#     验证（轮询 60s，记录 ready 延迟或超时）
#   - 持久日志 /var/log/petrel-npu-init.log（滚动保留最近 400 行）
#   - 行为零改变：最后恒 exit 0（与原 npu-init 同语义），失败只记录不拦截；
#     --check 模式只做一次观察（不触发刷机），用于安全验证 wrapper 本身
# ============================================================================
LOG=/var/log/petrel-npu-init.log

log() { echo "[$(date '+%F %T')] boot=$(cut -d' ' -f1 /proc/sys/kernel/random/boot_id 2>/dev/null | cut -c1-8) $*" >> "$LOG"; }

usb_mode() {
  # NPU 芯片当前 USB 模式: ACM=2207:1005 正常工作 / MSC=2207:180a 恢复 / ABSENT
  a=0; m=0
  for v in /sys/bus/usb/devices/*/idVendor; do
    [ -f "$v" ] || continue
    id=$(cat "$v" 2>/dev/null)
    p=$(cat "$(dirname "$v")/idProduct" 2>/dev/null)
    case "$id:$p" in
      2207:1005) a=1;;
      2207:180a) m=1;;
    esac
  done
  if [ "$a" -eq 1 ]; then echo ACM; elif [ "$m" -eq 1 ]; then echo MSC; else echo ABSENT; fi
}

npu_acm_bound() {
  if ls /sys/bus/usb/drivers/npu_acm/ 2>/dev/null | grep -q ':'; then echo yes; else echo no; fi
}

rotate() {
  [ -f "$LOG" ] || return
  n=$(wc -l < "$LOG" 2>/dev/null)
  if [ "${n:-0}" -gt 800 ]; then tail -400 "$LOG" > "$LOG.tmp" && mv "$LOG.tmp" "$LOG"; fi
}

# ---------- --check：只观察一次（不刷机），供部署后安全自测 ----------
if [ "$1" = "--check" ]; then
  log "CHECK mode_at_check=$(usb_mode) acm_bound=$(npu_acm_bound) proxy=$(pgrep -f npu_transfer_proxy 2>/dev/null | wc -l)"
  rotate
  echo "check done: mode=$(usb_mode) acm_bound=$(npu_acm_bound)"
  exit 0
fi

# ---------- 完整模式：包裹 vendor 刷机流程 ----------
log "=== NPU-INIT START mode_at_start=$(usb_mode) ==="
t0=$(date +%s)
/usr/bin/npu-init
rc=$?
t1=$(date +%s)
log "vendor rc=$rc flash_ms=$(( (t1 - t0) * 1000 )) mode_after=$(usb_mode)"

# /tmp/npu.log 是 vendor 逐步日志（/tmp 重启即清，这里持久化）
if [ -f /tmp/npu.log ]; then
  {
    echo "----- /tmp/npu.log (boot snapshot) -----"
    cat /tmp/npu.log
    echo "-----------------------------------------"
  } >> "$LOG"
fi

# 刷后验证：等 ACM 绑定（= NPU 进入正常工作模式）。最多 60s。
ok=0; i=0
while [ $i -lt 30 ]; do
  if npu_acm_bound; then ok=1; break; fi
  sleep 2
  i=$((i + 1))
done
t2=$(date +%s)
if [ $ok -eq 1 ]; then
  log "VERDICT=OK acm_ready_ms=$(( (t2 - t1) * 1000 ))"
else
  log "VERDICT=FAIL acm_not_bound_60s npu_usb=$(lsusb 2>/dev/null | grep -a 2207 | tr '\n' '|')"
fi
rotate
exit 0   # 恒 0：不让验证失败 fail 服务（与原 npu-init 语义一致；失败只进日志）
