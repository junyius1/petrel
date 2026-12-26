#!/bin/sh
# ============================================================================
# Petrel NVR — 硬件库基线自检自愈（hwlib guard）
#
# 背景（docs/INCIDENT_MPP_150_APT_2026-12-18.md 第一次 + 2026-12-26 复发）：
#   apt 类操作会把 librockchip_mpp.so.1 / librockchip_vpu.so.1 符号链接重新
#   指向 MPP 1.5.0（.so.0.bak-15.0，MD5 ebd384...）。petrel-pipe / petrel-rtsp
#   按 1.4.0 编译，加载 1.5.0 → MPP 编码器 init SEGV 重启循环（RTSP/录像全灭，
#   重启设备无效）。
#
# 旧基线核对的盲区：只 md5sum .so.0（符号链接的"目标名"），链接被翻走照样
# 通过。本脚本核对**符号链接解析后的有效 MD5**（readlink -f 后取 MD5），
# 失配即自愈。
#
# 行为（root 执行；petrel-hwlib-guard.timer 每 5 分钟一次）：
#   1. 两库 .so.1 有效 MD5 与基线比对；
#   2. 失配但 .so.0 基线文件完好 -> ln -sf .so.0 .so.1 指回 1.4.0 并复核；
#   3. rockchip 包 dpkg hold 缺失 -> 补 hold；
#   4. 发生过修复 -> 重启 petrel-pipe-rgb/nir + petrel-rtsp 并报告状态；
#   5. .so.0 基线文件本身损坏/缺失 -> 不动任何东西，打 CRITICAL 并 exit 1
#      （需要人工：重放 1.4.0 库，参考 INCIDENT 文档）。
#   ntfy 二进制 MD5 只做 WARN（无来源可自愈）。
# ============================================================================
set -u

LIBDIR=/lib/aarch64-linux-gnu
MPP_MD5=1e32b296e4bbaf123c582246dd78adb4   # MPP 1.4.0 known-good (.so.0)
VPU_MD5=28c3ac72c7dde16b56ff5a655cf1b37d   # VPU 1.4.0 known-good (.so.0)
NTFY_MD5=67a9c8b5b0828e1dc91e0578eb649b5f  # /usr/local/bin/ntfy（仅告警）

changed=0
rc_final=0

# 符号链接解析后的有效 MD5（非链接/缺失输出空）
eff_md5() {
  f=$(readlink -f "$1" 2>/dev/null)
  [ -n "$f" ] && [ -f "$f" ] && md5sum "$f" 2>/dev/null | awk '{print $1}'
  return 0
}

check_one() {
  so1=$LIBDIR/$1.so.1
  so0=$LIBDIR/$1.so.0
  have0=$(md5sum "$so0" 2>/dev/null | awk '{print $1}')
  if [ "$have0" != "$2" ]; then
    echo "CRITICAL: $1.0 MD5=${have0:-MISSING} != baseline $2 —— known-good 库损坏，需人工重放 1.4.0 库（docs/INCIDENT_MPP_150_APT_2026-12-18.md）"
    rc_final=1
    return 0
  fi
  eff=$(eff_md5 "$so1")
  if [ "$eff" = "$2" ]; then
    echo "OK: $1.1 有效MD5=$eff = 基线（1.4.0）"
    return 0
  fi
  echo "FIX: $1.1 有效MD5=${eff:-MISSING} != 基线 $2（疑似 apt 翻到 1.5.0）-> 指回 $1.0"
  ln -sf "$so0" "$so1"
  eff=$(eff_md5 "$so1")
  if [ "$eff" != "$2" ]; then
    echo "CRITICAL: 修复后仍失配（$1.1 -> $(readlink "$so1" 2>/dev/null)）"
    rc_final=1
    return 0
  fi
  echo "OK: $1.1 修复已验证（-> $1.0, MD5=$eff）"
  changed=1
  return 0
}

echo "[hwlib-guard] $(date '+%F %T') start"
check_one librockchip_mpp "$MPP_MD5"
check_one librockchip_vpu "$VPU_MD5"

# dpkg hold（防后续 apt 再次触碰 rockchip 包）
missing_hold=""
for p in librockchip-mpp1 librockchip-mpp-dev librockchip-vpu0 rockchip-mpp-demos; do
  sel=$(dpkg --get-selections "$p" 2>/dev/null | awk '{print $2}')
  [ "$sel" = "hold" ] || missing_hold="$missing_hold $p"
done
if [ -n "$missing_hold" ]; then
  echo "FIX: dpkg hold 缺失:$missing_hold -> 补 hold"
  printf '%s hold\n' $missing_hold | dpkg --set-selections
  changed=1
fi

# ntfy 二进制（仅告警）
ntfy_have=$(md5sum /usr/local/bin/ntfy 2>/dev/null | awk '{print $1}')
if [ "$ntfy_have" != "$NTFY_MD5" ]; then
  echo "WARN: ntfy 二进制 MD5=${ntfy_have:-MISSING} != 基线 $NTFY_MD5（仅告警，不自动修复）"
fi

# 发生过修复 -> 重启受影响服务（库只影响 C 侧：pipe/rtsp）
if [ "$changed" -eq 1 ]; then
  echo "FIX: 已修复，重启 petrel-pipe-rgb petrel-pipe-nir petrel-rtsp"
  systemctl restart petrel-pipe-rgb petrel-pipe-nir petrel-rtsp 2>/dev/null || true
  sleep 3
  for u in petrel-pipe-rgb petrel-pipe-nir petrel-rtsp; do
    echo "  $u: $(systemctl is-active "$u" 2>/dev/null)"
  done
fi

echo "[hwlib-guard] $(date '+%F %T') done rc=$rc_final"
exit "$rc_final"
