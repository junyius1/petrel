#!/bin/sh
# ============================================================================
# Petrel NTP 校时（2026-12-12 修订，用户要求降低校时频率）
#
# 触发：petrel-time-sync.timer —— 开机后 30s 一次 + 之后每 1h 一次。
# 本脚本内部 24h 门控（状态文件记上次成功 epoch）：
#   - 上次成功距今 < 24h 且时钟可信(年份>=2024)  -> 直接跳过（不密集）
#   - 否则尝试 NTP（ntp.aliyun.com/pool.ntp.org/ntp.tencent.com），
#     失败再走 HTTPS Date 兜底
#       成功 -> step 系统时钟 + hwclock --systohc 回写 RTC + 记 last_success
#       失败 -> 不动（等下一个 1h timer 自然重试 => 失败 1h 后重试）
#   - 时钟明显错（年份<2024，如无电池/POR 漂回 2021）-> 无视 24h 门控强制校时
#
# 效果：boot 校一次；成功后 24h 内不再碰时钟；失败则 1h 内重试。
# RTC 每次成功都回写，保证下次 boot 时钟正确（配合 RTC 电池）。
#
# 失败不阻塞 boot（petrel 服务继续起；NPU hang 判定用 /proc/uptime，
# 录像时间戳短暂可能错，1h 内自愈）。
# ============================================================================
STATE_DIR=/opt/petrel/state
STATE="$STATE_DIR/time_sync_epoch"
MIN_YEAR=2024

mkdir -p "$STATE_DIR" 2>/dev/null
NOW=$(date +%s)
Y=$(date +%Y)

# 读上次成功 epoch（无文件/损坏 => 0）
LAST=0
[ -f "$STATE" ] && LAST=$(tr -dc '0-9' < "$STATE" 2>/dev/null)
case "$LAST" in ''|*[!0-9]*) LAST=0;; esac

# 24h 门控：时钟可信且距上次成功 <24h => 跳过
FORCE=0
[ "$Y" -lt "$MIN_YEAR" ] && FORCE=1
if [ "$FORCE" -eq 0 ] && [ $((NOW - LAST)) -lt 86400 ]; then
  echo "petrel-time-sync: recent success ($(((NOW - LAST) / 3600))h ago < 24h), skip"
  exit 0
fi

sync_ok=0
for src in ntp.aliyun.com pool.ntp.org ntp.tencent.com; do
  if timeout 15 ntpdate -u "$src" >/dev/null 2>&1; then
    sync_ok=1; break
  fi
done
if [ "$sync_ok" = "0" ]; then
  # 备选：HTTPS Date 头（NTP 全不可达但 HTTPS 可达时）
  TS=$(timeout 15 curl -sI --max-time 12 https://www.aliyun.com 2>/dev/null | grep -i '^date:' | head -1)
  if [ -n "$TS" ]; then
    V=$(echo "$TS" | awk '{print $2" "$3" "$4" "$5}')
    if date -s "$V" >/dev/null 2>&1; then sync_ok=1; fi
  fi
fi

if [ "$sync_ok" = "1" ]; then
  hwclock --systohc 2>/dev/null
  date +%s > "$STATE" 2>/dev/null
  echo "petrel-time-sync: NTP OK (year=$Y) -> $(date '+%Y-%m-%d %H:%M:%S %Z'); RTC written; next check in 24h"
else
  echo "petrel-time-sync: NTP FAILED (year=$Y); will retry within 1h"
fi
exit 0
