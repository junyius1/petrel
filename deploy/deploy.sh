#!/bin/sh
# ============================================================================
# Petrel NVR V1 — RK3399Pro 部署脚本（PRD §15 交付物）
#
# 用法:
#   ./deploy.sh --host firefly@192.168.31.208          # 远程部署（开发机执行）
#   ./deploy.sh --local                                 # 在设备上就地部署当前源码树
#   ./deploy.sh --host ... --model /path/x.onnx        # 指定 .onnx（默认后端）
#   ./deploy.sh --host ... --creds /path/credentials.local.yaml
#   ./deploy.sh --local --stop                          # 停止并禁用全部服务（保留数据）
#
# 目标布局 /opt/petrel:
#   bin/petrel-pipe   编译产物（C；用仓库内已构建二进制，或设备端 cmake 构建）
#   src/{common,detector,ctrl}/  common/  源码
#   config/config.local.yaml     运行配置（首启从 example 生成，不覆盖现场调参）
#   credentials.local.yaml       秘密（600；--creds 提供或设备已有）
#   models/yolov5n_640x480_sim.onnx（默认，CPU 后端）+ yolov5n_640x480.rknn（可选，NPU 后端）
#   data/{recordings,state,logs}
#
# 幂等可重复；systemd 单元 Restart=always；不删除数据目录。
# 注意：本脚本以 tar 流传输源码（规避 scp 目录嵌套坑），单文件传输模型/凭据。
# ============================================================================
set -eu

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
HOST=""
LOCAL=0
MODEL=""
CREDS=""
ACTION="deploy"
INSTALL=/opt/petrel
TARBALL=/tmp/petrel-src-$$

while [ $# -gt 0 ]; do
  case "$1" in
    --host) HOST="$2"; shift 2 ;;
    --local) LOCAL=1; shift ;;
    --model) MODEL="$2"; shift 2 ;;
    --creds) CREDS="$2"; shift 2 ;;
    --stop) ACTION="stop"; shift ;;
    *) echo "unknown arg: $1"; exit 2 ;;
  esac
done

# 在设备上执行命令
run() {
  if [ "$LOCAL" -eq 1 ]; then sh -c "$1"; else ssh "$HOST" "$1"; fi
}
# 传输单个本地文件到设备绝对路径
put_file() {
  if [ "$LOCAL" -eq 1 ]; then mkdir -p "$(dirname "$2")"; cp "$1" "$2";
  else scp "$1" "$HOST":"$2"; fi
}
# sudo 感知（P9，2026-12-10）：firefly 账户 NOPASSWD sudo 时用 `sudo -n`，
# 否则要求 root 会话。chown/systemctl/useradd 等提权命令统一走 $SUDO。
if run "sudo -n true 2>/dev/null"; then
  SUDO="sudo -n"
elif run "[ \$(id -u) = 0 ] 2>/dev/null"; then
  SUDO=""
else
  echo '错误: 设备无 NOPASSWD sudo 且非 root，无法提权'; exit 1
fi
# 提权执行（无 sudo 需求时原样跑）
srun() {
  if [ -n "$SUDO" ]; then run "$SUDO $1"; else run "$1"; fi
}

# ---------------------------------------------------------------- 停止/卸载
if [ "$ACTION" = "stop" ]; then
  for u in petrel-ctrl petrel-detector-nir petrel-detector-rgb petrel-pipe-nir petrel-pipe-rgb petrel-ntfy petrel-rtsp; do
    run "systemctl disable --now $u 2>/dev/null || true"
  done
  echo "已停止并禁用全部 petrel 服务（数据保留在 $INSTALL/data）"
  exit 0
fi
[ -n "$HOST" ] || [ "$LOCAL" -eq 1 ] || { echo "需要 --host 或 --local"; exit 2; }

# ---------------------------------------------------------------- [1] 前置检查
echo "==> [1/6] 前置检查"
run "id firefly >/dev/null 2>&1 || { echo '缺 firefly 用户'; exit 1; }"
run "command -v cmake >/dev/null || { echo '缺 cmake（构建 petrel-pipe）'; exit 1; }"
run "command -v ffmpeg >/dev/null || { echo '缺 ffmpeg（录像 mux）'; exit 1; }"
run "command -v smbclient >/dev/null || { echo '缺 smbclient（NAS 同步）'; exit 1; }"
run "command -v python3 >/dev/null || { echo '缺 python3'; exit 1; }"
# librknn_api.so 软检查（P9，2026-12-10）：本设备它不在 /usr/lib 而在
# firefly 用户 rknnlite site-packages（rknn_bind 有 4 路硬编码候选含该路径，
# 实测可加载）；原硬检查会误杀部署，降为告警。
run "ls /usr/lib/librknn_api.so >/dev/null 2>&1 || $SUDO find / -name 'librknn_api.so' -not -path '/proc/*' 2>/dev/null | grep -q . || echo '警告: 未找到 librknn_api.so（detector 将尝试 rknnlite site-packages 候选路径）'"
# NPU 前置（2026-12-18 起 ONNX/CPU 为默认后端，NPU 可选）：npu-S11 未激活不再阻断
# 部署（仅 backend: rknn 才需要 NPU），降为告警；onnxruntime 软检查（默认后端依赖）。
run "systemctl is-active npu-S11 >/dev/null 2>&1 || echo '提示: npu-S11 未激活（RK1808 不可用；默认 onnx 后端不受影响，backend: rknn 需要 NPU）'"
run "$SUDO find / -name 'libonnxruntime*' -not -path '/proc/*' 2>/dev/null | grep -q . || echo '警告: 未找到 libonnxruntime（默认 onnx 后端不可用，detector 将 init 失败退出；需安装 onnxruntime aarch64 cp36）'"
run "ls /dev/v4l/by-id/usb-C-ASPIRE_EP17WD_RGB_*-video-index0 >/dev/null 2>&1 || { echo 'RGB by-id 缺失'; exit 1; }"
run "ls /dev/v4l/by-id/usb-C-ASPIRE_EP17LM_NIR_*-video-index0 >/dev/null 2>&1 || { echo 'NIR by-id 缺失'; exit 1; }"
echo "    前置 OK"

# ---------------------------------------------------------------- [2] 目录
echo "==> [2/6] 创建部署目录"
  run "mkdir -p $INSTALL/bin $INSTALL/src/common $INSTALL/src/detector $INSTALL/src/ctrl $INSTALL/src/npu \
       $INSTALL/common $INSTALL/config $INSTALL/models $INSTALL/lib \
       $INSTALL/data/recordings $INSTALL/data/state $INSTALL/data/logs"
run "chown -R firefly:firefly $INSTALL && chmod 755 $INSTALL"

# 时间同步统一由系统服务 systemd-timesyncd 承担（2026-12-28 定案）：
#   - 自写 petrel-time-sync.sh 已删（产生于 systemd 235 时代 timesyncd
#     出厂损坏的历史；现设备 systemd 245 timesyncd 正常）。存量设备上的
#     旧 unit 幂等清理。
#   - 钉死可信 NTP 源 + RootDistanceMaxSec=3（>3s 偏差样本直接丢弃，
#     防公共池坏样本单次 step 墙钟 24h —— 2026-12-26 事故根因）。
srun "systemctl disable --now petrel-time-sync.timer petrel-time-sync.service 2>/dev/null || true"
srun "rm -f /etc/systemd/system/petrel-time-sync.service /etc/systemd/system/petrel-time-sync.timer"
srun "sh -c '[ -f /etc/systemd/timesyncd.conf.factory ] || cp /etc/systemd/timesyncd.conf /etc/systemd/timesyncd.conf.factory'"
if [ "$LOCAL" -eq 1 ]; then
  run "cp $ROOT/deploy/timesyncd.conf /etc/systemd/timesyncd.conf"
else
  put_file "$ROOT/deploy/timesyncd.conf" "/etc/systemd/timesyncd.conf"
fi
run "systemctl daemon-reload"
srun "systemctl restart systemd-timesyncd"
run "timedatectl show 2>/dev/null | grep -E 'NTP=|NTPSynchronized=' || true"

# ---------------------------------------------------------------- [3] 源码（tar 流）
echo "==> [3/6] 安装源码与配置"
# 打包源码（相对 ROOT）：common/ src/detector/ src/ctrl/ config/ deploy/systemd/
# 以及已构建二进制（若存在）
TAR_ITEMS="common src/detector src/ctrl src/npu src/pipe src/rtsp config deploy/systemd"
[ -f "$ROOT/deploy/hwlib-guard.sh" ] && TAR_ITEMS="$TAR_ITEMS deploy/hwlib-guard.sh"
[ -f "$ROOT/deploy/cam-usb-reset.sh" ] && TAR_ITEMS="$TAR_ITEMS deploy/cam-usb-reset.sh"
[ -f "$ROOT/deploy/timesyncd.conf" ] && TAR_ITEMS="$TAR_ITEMS deploy/timesyncd.conf"
[ -f "$ROOT/src/rtsp/petrel-rtsp" ] && TAR_ITEMS="$TAR_ITEMS src/rtsp/petrel-rtsp"
[ -f "$ROOT/src/pipe/petrel-pipe" ] && TAR_ITEMS="$TAR_ITEMS src/pipe/petrel-pipe"
( cd "$ROOT" && tar czf "$TARBALL" $TAR_ITEMS )
if [ "$LOCAL" -eq 1 ]; then
  rm -rf /tmp/petrel-deploy-src && mkdir -p /tmp/petrel-deploy-src && tar xzf "$TARBALL" -C /tmp/petrel-deploy-src
else
  scp "$TARBALL" "$HOST:/tmp/petrel-deploy.tar.gz"
  run "rm -rf /tmp/petrel-deploy-src && mkdir -p /tmp/petrel-deploy-src && tar xzf /tmp/petrel-deploy.tar.gz -C /tmp/petrel-deploy-src"
fi
# 落到 /opt/petrel（common/ 与 src/ 分开摆放，匹配 CMake 与 Python 布局）
run "S=/tmp/petrel-deploy-src
    rm -rf $INSTALL/common $INSTALL/src/detector $INSTALL/src/ctrl
    cp -r $S/common      $INSTALL/common
    cp -r $S/src/detector $INSTALL/src/detector
    cp -r $S/src/ctrl     $INSTALL/src/ctrl
    [ -d $S/src/npu ] && cp -r $S/src/npu $INSTALL/src/npu
    cp -r $S/config/config.example.yaml $INSTALL/config/config.example.yaml
    [ -f $INSTALL/config/config.local.yaml ] || cp $S/config/config.example.yaml $INSTALL/config/config.local.yaml
    if [ -f $S/src/pipe/petrel-pipe ]; then cp $S/src/pipe/petrel-pipe $INSTALL/bin/petrel-pipe; chmod +x $INSTALL/bin/petrel-pipe; fi
    if [ -f $S/src/rtsp/petrel-rtsp ]; then cp $S/src/rtsp/petrel-rtsp $INSTALL/bin/petrel-rtsp; chmod +x $INSTALL/bin/petrel-rtsp; fi
    find $INSTALL -name '__pycache__' -type d -exec rm -rf {} + 2>/dev/null || true"
echo "    源码已安装（config.local.yaml 首启生成，已存在则保留）"

# ---------------------------------------------------------------- [4] 模型
# 2026-12-18：默认后端 onnx(CPU)，.onnx 为主模型；.rknn 可选（backend: rknn 加速路径）。
echo "==> [4/6] 安装模型"
ONNX_NAME=$(basename "$MODEL" 2>/dev/null)
case "$ONNX_NAME" in
  *.onnx) ;;
  *.rknn) ONNX_NAME=""; RKNN_ONLY=1 ;;
  *) ONNX_NAME=""; RKNN_ONLY=1 ;;
esac
# .onnx（默认后端；--model 显式给 .rknn 时跳过，设备需 backend: rknn）
if [ "${RKNN_ONLY:-0}" = "1" ]; then
  echo "    （--model 指定 .rknn：跳过 .onnx，设备 config 需 backend: rknn）"
elif [ -n "$ONNX_NAME" ] && [ -f "$MODEL" ]; then
  put_file "$MODEL" "$INSTALL/models/$ONNX_NAME"
elif [ -f "$ROOT/models/yolov5n_640x480_sim.onnx" ]; then
  put_file "$ROOT/models/yolov5n_640x480_sim.onnx" "$INSTALL/models/yolov5n_640x480_sim.onnx"
elif run "test -f $INSTALL/models/yolov5n_640x480_sim.onnx"; then
  echo "    使用设备已有 .onnx"
else
  echo "错误：找不到 .onnx（默认后端）—— --model 指定 / 放 models/yolov5n_640x480_sim.onnx / 设备已有"; exit 1
fi
# .rknn（可选，NPU 加速路径；缺失不阻断）
if [ "${RKNN_ONLY:-0}" != "1" ] && [ -f "$ROOT/models/yolov5n_640x480.rknn" ]; then
  put_file "$ROOT/models/yolov5n_640x480.rknn" "$INSTALL/models/yolov5n_640x480.rknn"
fi

# ---------------------------------------------------------------- [5] 凭据
echo "==> [5/6] 检查凭据"
if [ -n "$CREDS" ]; then
  put_file "$CREDS" "$INSTALL/credentials.local.yaml"
else
  run "test -f $INSTALL/credentials.local.yaml" \
    || { echo "错误：设备缺 $INSTALL/credentials.local.yaml（用 --creds 提供）"; exit 1; }
fi
run "chmod 600 $INSTALL/credentials.local.yaml"
srun "chown firefly:firefly $INSTALL/credentials.local.yaml"
run "grep -q 'smb_username:' $INSTALL/credentials.local.yaml && grep -q 'smb_password:' $INSTALL/credentials.local.yaml" \
  || { echo "错误：credentials 缺 nas.smb_username / smb_password"; exit 1; }

# ---------------------------------------------------------------- [6] 二进制 + 服务
echo "==> [6/6] 安装 petrel-pipe 并启用服务"
if ! run "test -x $INSTALL/bin/petrel-pipe"; then
  # 设备端 cmake 构建：tar 已含 src/pipe/*.c + common/（proto.h）
  run "rm -rf /tmp/petrel-cbuild && mkdir -p /tmp/petrel-cbuild
       cp -r /tmp/petrel-deploy-src/src/pipe /tmp/petrel-cbuild/pipe
       cp -r /tmp/petrel-deploy-src/src/rtsp /tmp/petrel-cbuild/rtsp
       cp -r /tmp/petrel-deploy-src/common /tmp/petrel-cbuild/common"
  run "test -n \"\$(ls /tmp/petrel-cbuild/pipe/*.c 2>/dev/null)\" || { echo 'C 源码缺失，无法构建 petrel-pipe'; exit 1; }"
  run "cd /tmp/petrel-cbuild && mkdir -p build && cd build && cmake ../pipe -DCMAKE_BUILD_TYPE=Release && make -j2 && cp petrel-pipe $INSTALL/bin/petrel-pipe && chmod +x $INSTALL/bin/petrel-pipe"
fi

# petrel-rtsp（P9.6：自实现 RTSP 推流；设备端 cmake 构建，与 pipe 同款硬件库路径）
if ! run "test -x $INSTALL/bin/petrel-rtsp"; then
  run "cd /tmp/petrel-cbuild && mkdir -p build-rtsp && cd build-rtsp && cmake ../rtsp -DCMAKE_BUILD_TYPE=Release && make -j2 && cp petrel-rtsp $INSTALL/bin/petrel-rtsp && chmod +x $INSTALL/bin/petrel-rtsp"
fi

# ntfy 自托管通知服务器（P8.1：替代公共 ntfy.sh，无配额/不经公共云）
NTFY_VER="2.38.3"
if ! run "test -x /usr/local/bin/ntfy"; then
  echo "    下载 ntfy v$NTFY_VER (Linux arm64)..."
  run "cd /tmp && curl -sL --retry 2 --max-time 180 -o ntfy.tar.gz \
       https://github.com/binwiederhier/ntfy/releases/download/v$NTFY_VER/ntfy_${NTFY_VER}_linux_arm64.tar.gz \
       && tar xzf ntfy.tar.gz && $SUDO install -m 755 ntfy_${NTFY_VER}_linux_arm64/ntfy /usr/local/bin/ntfy \
       && rm -rf /tmp/ntfy.tar.gz /tmp/ntfy_${NTFY_VER}_linux_arm64"
  run "/usr/local/bin/ntfy --version | head -1"
fi
run "id ntfy >/dev/null 2>&1 || $SUDO useradd -r -s /usr/sbin/nologin -d /var/lib/ntfy -m ntfy"

# systemd 单元
for u in petrel-ntfy petrel-pipe-rgb petrel-pipe-nir petrel-detector-rgb petrel-detector-nir petrel-ctrl petrel-rtsp; do
  if [ "$LOCAL" -eq 1 ]; then
    cp "/tmp/petrel-deploy-src/deploy/systemd/$u.service" "/etc/systemd/system/$u.service"
  else
    scp "$ROOT/deploy/systemd/$u.service" "$HOST:/etc/systemd/system/$u.service"
  fi
done
# NPU 持久隔离（2026-12-20 起，生产固定 ONNX/CPU 后端，NPU 不加载）：
#   - mask vendor npu-S11：开机不刷 RK1808 固件、不拉起 npu_transfer_proxy
#   - 移除并 mask petrel-npu-watchdog：该 unit 会 re-flash/拉起 NPU 进程，与隔离目标冲突
# 幂等，可重复执行。恢复 NPU 支持见 deploy/systemd/petrel-npu-watchdog.service.masked 注释。
srun "systemctl mask npu-S11"
srun "systemctl disable --now petrel-npu-watchdog 2>/dev/null || true"
srun "rm -f /etc/systemd/system/petrel-npu-watchdog.service"
srun "systemctl mask petrel-npu-watchdog"
run "systemctl daemon-reload"
for u in petrel-ntfy petrel-pipe-rgb petrel-pipe-nir petrel-detector-rgb petrel-detector-nir petrel-ctrl petrel-rtsp; do
  run "systemctl enable $u"
done
# 硬件库基线自愈（docs/INCIDENT_MPP_150_APT_2026-12-18.md 第一次 + 2026-12-26 复发）：
#   apt 类操作会把 librockchip_{mpp,vpu}.so.1 符号链接翻到 MPP 1.5.0 → pipe/rtsp
#   SEGV 重启循环（重启设备无效）。guard 每 5 分钟核对"符号链接解析后的有效
#   MD5"，失配自动指回 1.4.0 并重启受影响服务；.so.0 基线文件损坏则 CRITICAL
#   不动手（需人工重放）。旧基线核对只查 .so.0 文件名 MD5，链接被翻照样通过。
run "mkdir -p $INSTALL/deploy"
if [ "$LOCAL" -eq 1 ]; then
  run "cp /tmp/petrel-deploy-src/deploy/hwlib-guard.sh $INSTALL/deploy/hwlib-guard.sh"
else
  put_file "$ROOT/deploy/hwlib-guard.sh" "$INSTALL/deploy/hwlib-guard.sh"
fi
run "chmod 755 $INSTALL/deploy/hwlib-guard.sh"
for f in petrel-hwlib-guard.service petrel-hwlib-guard.timer; do
  if [ "$LOCAL" -eq 1 ]; then
    cp "/tmp/petrel-deploy-src/deploy/systemd/$f" "/etc/systemd/system/$f"
  else
    scp "$ROOT/deploy/systemd/$f" "$HOST:/etc/systemd/system/$f"
  fi
done
run "systemctl daemon-reload"
srun "systemctl enable --now petrel-hwlib-guard.timer"
# 部署时立即跑一次基线自检/自愈（root；失败不阻断部署，仅报告）
srun "sh $INSTALL/deploy/hwlib-guard.sh" || echo "警告: hwlib-guard 报告异常，见 journalctl -u petrel-hwlib-guard"

# UVC 僵尸 USB 复位 helper（pipe 内 usb-watchdog 升级路径调用，2026-12-28）：
#   - EP17 UVC 僵尸（节点在但停帧、软件重连无效）需 USB 层重枚举（authorized 0→1）
#   - pipe 以 firefly 运行，写 sysfs 需提权：firefly 属 %sudo 且本镜像 NOPASSWD
#     （出厂事实），sudo -n 直接可用，无需新 sudoers；helper 自身只触碰入参端口
#     的 authorized/bound + udev settle，不做全局 USB 操作
#   - 缺失/提权失败时 pipe 启动日志显形并降级（只走重连循环），不阻断部署
if [ "$LOCAL" -eq 1 ]; then
  run "cp /tmp/petrel-deploy-src/deploy/cam-usb-reset.sh $INSTALL/bin/petrel-cam-usb-reset"
else
  put_file "$ROOT/deploy/cam-usb-reset.sh" "$INSTALL/bin/petrel-cam-usb-reset"
fi
run "chmod 755 $INSTALL/bin/petrel-cam-usb-reset && chown firefly:firefly $INSTALL/bin/petrel-cam-usb-reset"
run "command -v sudo >/dev/null 2>&1 && sudo -n true 2>/dev/null \
     && echo '    usb-reset 提权 OK（firefly NOPASSWD）' \
     || echo '警告: sudo -n 不可用，pipe usb-watchdog 将自动禁用'"
# /run/petrel（tmpfs）由 pipe main.c / ctrl smb_sync 以 firefly 身份自建（P9：
# 单位不带 RuntimeDirectory，避免 systemd 在 stop 时清目录殃及在跑的 socket）
run "mkdir -p /run/petrel 2>/dev/null || true"
for u in petrel-ntfy petrel-pipe-rgb petrel-pipe-nir petrel-detector-rgb petrel-detector-nir petrel-ctrl petrel-rtsp; do
  run "systemctl restart $u"
done
sleep 3
run "systemctl --no-pager --lines=0 status petrel-ntfy petrel-pipe-rgb petrel-pipe-nir petrel-detector-rgb petrel-detector-nir petrel-ctrl petrel-rtsp 2>/dev/null | grep -E 'Active:' || true"

# 清理
[ "$LOCAL" -eq 1 ] && rm -f "$TARBALL"
run "rm -rf /tmp/petrel-deploy-src /tmp/petrel-deploy.tar.gz /tmp/petrel-cbuild 2>/dev/null || true"

echo ""
echo "============================================================"
echo " 部署完成。"
echo "   日志:   journalctl -u petrel-pipe-rgb -f   (各单元同)"
echo "   录像:   $INSTALL/data/recordings/<cam>/<date>/"
echo "   队列:   $INSTALL/data/state/sync_queue.db"
echo "   配置:   $INSTALL/config/config.local.yaml"
echo "   通知:   自建 ntfy  http://<设备IP>:8080  topic=petrel（手机 app 订阅）"
echo "   推流:   rtsp://<设备IP>:8554/combined  (上 RGB / 下 NIR)"
echo "   验证:   见 TEST_REPORT.md（A01-A15 + P9.8 A16-A29）"
echo "============================================================"
