# INSTALL — Petrel NVR V1 设备部署

**目标设备**：Firefly RK3399Pro AIO（aarch64, Ubuntu 18.04.5, 内核 4.4.194），
可选 RK1808 NPU（PCIe，`backend: rknn` 加速路径）。**推理默认 ONNX Runtime
CPU**（2026-12-18 起）。部署路径约定 `/opt/petrel`（systemd 服务引用此路径）。

> 本部署已在设备 `/tmp/petrel-build` 全流程验证（P1–P6 验收均在此目录跑通）；
> 生产布局把同一套文件落到 `/opt/petrel`。两路 USB 摄像头 + RK1808 NPU 就绪。

## 0. 依赖（设备自带 / apt 原生，无需第三方 pip 包）

| 组件 | 用途 | 来源/版本 |
|---|---|---|
| Python 3.6 + numpy 1.13 | detector / ctrl | 系统自带 |
| PyYAML | 配置解析 | 系统自带（`python3 -c "import yaml"`） |
| sqlite3 / hashlib / urllib | ctrl 队列/校验/ntfy | 标准库 |
| smbclient 4.7.6 | NAS SMB 上传 | apt `smbclient`（**无 Python SMB 库**，用子进程） |
| ffmpeg | recorder 流式 mux（frag MP4） | 系统自带 |
| MPP 1.4.0 / librga 2.0.0 | 硬解硬编 / 画框 | `/usr/lib/aarch64-linux-gnu` + `/usr/include/{rockchip,rga}` |
| onnxruntime 1.10.0 (aarch64 cp36) | **默认推理后端**（CPU） | firefly user site 安装（2026-12-11 已装；1.11+ 无 cp36 aarch64 构建） |
| numpy (源码编译, 不链 OpenBLAS) | 推理前处理 / 解码 | firefly user site（预编译轮子内嵌 OpenBLAS 含 A53 非法指令 dotprod，import 即 SIGILL） |
| RKNN 1.7.5 / RK1808 驱动 1.7.3 | NPU（**可选**，`backend: rknn`） | `firefly-3399pronpu-driver` 1.7.3（版本钉死，见 `docs/NPU_RECOVERY.md`） |
| cmake + gcc | 构建 petrel-pipe | 系统自带 |

**不引入** requests / cv2 / PIL / pysmb / 任何第三方 pip 包（许可证+维护风险）。
ntfy 用标准库 urllib，SMB 用 smbclient 子进程。

## 1. 前置：NPU 驱动（一次性，**可选**——默认 ONNX CPU 后端不需要 NPU）

仅当使用 `backend: rknn`（NPU 加速）时需要。确认 NPU 在线：

```bash
/usr/bin/npu_transfer_proxy_pcie devices   # 应列出 PCIe NPU（RKNN 1.7.5/drv 1.7.3）
```

若 NPU 不枚举/无响应，按 `docs/NPU_RECOVERY.md` 重刷 1.7.3 固件（唯一不可逆项：
首次刷 1.7.3 会永久覆盖 RK1808 出厂存储，已知悉并接受）。

默认 `backend: onnx` 无需 NPU，本节可跳过。

## 2. 文件布局

```
/opt/petrel/
  bin/petrel-pipe                 # §3 构建产物
  src/pipe/        (C 源码, 也可只留 bin)
  src/detector/    live.py main.py onnx_bind.py rknn_bind.py decode_yolo.py
  src/ctrl/        main.py smb_sync.py
  common/          proto.py cred.py ntfy_client.py pipe_client.py
  config/          config.local.yaml   (由 config.example.yaml 改)
  credentials.local.yaml           # 600, 不入 git
  models/          yolov5n_640x480_sim.onnx  # 默认后端，见 §4
               yolov5n_640x480.rknn    # 可选（backend: rknn）
  data/recordings/ data/state/ data/logs/
```

```bash
sudo mkdir -p /opt/petrel/{bin,models,data/{recordings,state,logs}}
sudo mkdir -p /run/petrel && sudo chown firefly:firefly /run/petrel   # UDS+认证文件(tmpfs, 每次启动确保)
```

把仓库 `src/ common/ config/` 拷到 `/opt/petrel/` 对应位置（去掉 `.pyc`/`__pycache__`）。

## 3. 构建 petrel-pipe（C）

```bash
cd /opt/petrel/src/pipe
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
sudo cp build/petrel-pipe /opt/petrel/bin/
```

链接 `rockchip_mpp` `rga`（路径见 `CMakeLists.txt`，Firefly bionic 实测）。

## 4. 模型（不入库，单独放置）

两个模型同源（yolov5n.pt，640×480，3 个 raw detect conv 输出），来源/转换链路/
钉死版本/SHA256 见 `docs/MODEL_PROVENANCE.md`：

| 模型 | 后端 | SHA256 |
|---|---|---|
| `yolov5n_640x480_sim.onnx`（**默认**） | ONNX Runtime CPU | `7c84a61cebefde687939e12dcabdc923716a23f347d403f87a6af31e409f580e` |
| `yolov5n_640x480.rknn`（可选） | RK1808 NPU | `6d6f280007808e917e187ab2536cd2bf22c9ff403193fd1853aa87ffb6c27bae` |

放 `/opt/petrel/models/`（config `detector.backend` + `detector.models.*` 指向，
默认 `backend: onnx`）。主机侧重新转换：`conda activate rknn && python
scripts/convert_yolov5n_rknn.py all`（同时产出 .onnx 中间件与 .rknn）。

## 5. 凭据（不入库）

`/opt/petrel/credentials.local.yaml`（`chmod 600`，两层 YAML 子集）：

```yaml
nas:
  ip: 192.168.0.110
  smb_share: sata11-135xxxx2321
  smb_path: /camera
  target_dir: petrel
  smb_username: <user>
  smb_password: <secret>
ntfy:
  token: <token>
```

ctrl 启动时自动写 `/run/petrel/nas_auth`（600，供 smbclient `-A`，重启清空=
凭据不落地持久）。**密码/token 绝不进 config 或命令行**（PRD §14.13）。

## 6. 配置

`cp config.example.yaml config.local.yaml`，按需改（全字段见 `CONFIGURATION.md`）。
关键：`detector.model`、`recording.dir`、`nas.target_dir`、`ntfy.url/topic`。

## 7. 部署脚本（deploy.sh，PRD §15 交付物）

`deploy/deploy.sh` 一键部署：前置检查 → 建 `/opt/petrel` → tar 流装源码
→ 模型/凭据 → 二进制（仓库内已构建则直接用，否则设备端 cmake 构建）→
装 systemd 单元 → 重启。

```sh
./deploy.sh --host firefly@192.168.31.208 \
            --model /path/to/yolov5n_640x480_sim.onnx \
            --creds credentials.local.yaml
./deploy.sh --host firefly@192.168.31.208 --stop    # 停止并禁用（保留数据）
./deploy.sh --local                                 # 在设备上就地部署当前源码树
```

> 验证状态：脚本通过 `sh -n` 语法检查；**尚未真机执行**（开发阶段验证走
> `/tmp/petrel-build` 手动部署，见 TEST_REPORT §4）。首次真机执行若遇小
> 问题，按本文件第 1–6 节逐步手工执行即可（布局一致）。

---

## 8. systemd 安装

```bash
sudo cp deploy/systemd/petrel-*.service /etc/systemd/system/
sudo systemctl daemon-reload
# 启动顺序: pipe(rgb,nir) -> detector(rgb,nir) -> ctrl（Wants/After 已声明依赖）
sudo systemctl enable --now petrel-pipe-rgb petrel-pipe-nir
sudo systemctl enable --now petrel-detector-rgb petrel-detector-nir
sudo systemctl enable --now petrel-ctrl
```

启动顺序由 systemd 单元依赖保证；手动跑时同样 pipe 先于 detector。

## 9. 首次运行验证

```bash
# 自检（设备侧，不需 NPU/pipe）
cd /opt/petrel/src/detector && python3 live.py --selftest                 # SELFTEST OK (5/5)
cd /opt/petrel/src/ctrl   && python3 main.py --selfcheck --config /opt/petrel/config/config.local.yaml   # SELFRESULT: PASS
cd /opt/petrel/src/detector && PYTHONPATH=/opt/petrel/common:/opt/petrel/src python3 main.py --selfcheck # 推理自检（按 backend）

# 单元状态
systemctl status petrel-pipe-rgb petrel-detector-rgb petrel-ctrl
# 采集/检测/事件日志
journalctl -u petrel-pipe-rgb -f
journalctl -u petrel-detector-nir -f
# 同步队列
sqlite3 /opt/petrel/data/state/sync_queue.db \
  "SELECT id,cam,state,attempts,error FROM sync_tasks ORDER BY id DESC LIMIT 10"
# 录像
ls -R /opt/petrel/data/recordings
```

**通过判据**：pipe `capture OPEN 640x480@30`；detector `detector live starting`
且空房间无 `EVENT START`（NIR 排除区生效）；有人时 `EVENT START → recording
START`；录像出现在 `recordings/<cam>/<date>/`；ctrl 把它同步到 NAS 后本地删除、
DB `SYNCED`；ntfy 收到 event_start。完整验收见 `TEST_REPORT.md`。

## 10. 运维要点

- **重启后**：`/run/petrel` 重建（tmpfs）；pipe 启动清理 stale `.incomplete`；
  ctrl 启动对账队列 + 重建 `/run/petrel/nas_auth`。无需人工干预。
- **摄像头拔插**：pipe 自动重连（watchdog 5s + reconnect 2s），detector 不崩。
- **NAS 断电**：本地录像保留，任务 PENDING/RETRY 退避，恢复自动续传。
- **低空间**：ctrl 监控录像盘，低于 `storage_warn_gb`/`storage_used_pct` 发 ntfy。
- 故障排查与日志定位见 `ARCHITECTURE.md` §8 与 `TEST_REPORT.md`。
