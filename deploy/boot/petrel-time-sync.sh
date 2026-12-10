#!/bin/sh
# ============================================================================
# Petrel boot 校时（P9.2，2026-12-10）
#
# 背景：本设备 RTC = PMIC 内置 rk808-rtc，无电池、从未校准（2026-12-10 实测
# 日期停在 2017，且每次 boot 后走针极快漂移），kernel boot 时从 RTC 读时
# => 系统时钟错到 2017/2021。systemd-timesyncd 在 bionic systemd 235 上
# 因 DynamicUser+StateDirectory 冲突启动即失败（status 238，出厂即坏，
# 与 Petrel 无关）。
#
# 本脚本：system 时钟不可信（年份 < 2024）时用 ntpdate 网络校时，成功后
# hwclock 回写 RTC（热重启/短暂断电窗口内保时间）。时钟可信则秒退。
# 失败不阻塞 boot（petrel 服务继续起，录像时间戳可能错——但 NPU hang
# 判定窗口用的是 time.time() 单调一致，boot grace 用 /proc/uptime，
# 两者都不受时钟错乱影响）。
# ============================================================================
MIN_YEAR=2024
Y=$(date +%Y)
NOW=$(date '+%Y-%m-%d %H:%M:%S %Z')
if [ "$Y" -ge "$MIN_YEAR" ]; then
  echo "petrel-time-sync: clock OK ($NOW), skip"
  exit 0
fi
echo "petrel-time-sync: clock distrust ($NOW, year=$Y < $MIN_YEAR), NTP sync"
for src in ntp.aliyun.com pool.ntp.org ntp.tencent.com; do
  if timeout 15 ntpdate -u "$src" >/dev/null 2>&1; then
    echo "petrel-time-sync: NTP OK via $src -> $(date '+%Y-%m-%d %H:%M:%S %Z')"
    hwclock --systohc 2>/dev/null && echo "petrel-time-sync: RTC written" || \
      echo "petrel-time-sync: hwclock write failed (ignored)"
    exit 0
  fi
  echo "petrel-time-sync: $src failed"
done
# 备选：HTTPS Date 头（设备常走 LAN，若 NTP 全不可达但 HTTPS 可达）
TS=$(timeout 15 curl -sI --max-time 12 https://www.aliyun.com 2>/dev/null | grep -i '^date:' | head -1)
if [ -n "$TS" ]; then
  V=$(echo "$TS" | awk '{print $2" "$3" "$4" "$5}')
  if sudo -n date -s "$V" >/dev/null 2>&1; then
    echo "petrel-time-sync: HTTP date OK ($TS) -> $(date '+%Y-%m-%d %H:%M:%S %Z')"
    hwclock --systohc 2>/dev/null
    exit 0
  fi
fi
echo "petrel-time-sync: ALL SOURCES FAILED, clock left as-is ($NOW)"
exit 0
