# Petrel NVR V1

RK3399Pro 边缘 NVR：双路 USB 摄像头（RGB + NIR）稳定采集，YOLOv5n 实时
人体检测（**默认 ONNX Runtime CPU 推理**，可选 RK1808 NPU/RKNN 加速），
自动产出**带检测框**的人物事件录像，事务式上传 NAS
（SMB，完整性校验后才删本地），ntfy 推送手机告警。

**项目成功标准（PRD §15）**：两路摄像头稳定采集，实时检测人体
（ONNX CPU 默认 / NPU 可选），自动生成带检测框的事件录像，可靠上传 NAS，并通过 ntfy 推送告警。
**V1 验收 A01–A15 全部通过**（见 `docs/P1_..P6_ACCEPTANCE.md` 与
`TEST_REPORT.md`）。

## 系统一览

```
RGB 摄像头 ─▶ petrel-pipe(rgb) ──UDS──▶ petrel-detector(rgb) ─▶ ntfy
             (V4L2→MPP硬解→RGA绿框→MPP硬编→frag MP4)   (ONNX CPU推理+事件状态机+自动录像)
NIR 摄像头 ─▶ petrel-pipe(nir) ──UDS──▶ petrel-detector(nir)
                                          │
recs/**.mp4 ◀────────────────────────────┘ (事件录像, 绿框已烧录)
        │
        ▼
petrel-ctrl ──SQLite 队列──▶ smbclient 事务上传 .part→校验→rename──▶ NAS
                              (size+SHA-256 回读验证通过才删本地; 离线退避; 崩溃恢复)
```

5 个自治进程（每相机 pipe+detector 各一 + ctrl 单实例），一路故障不影响
其他路；NAS/ntfy 故障不影响采集、检测、录像（PRD §10 故障隔离，P6 验证）。

## 文档地图

| 文档 | 内容 |
|---|---|
| `ARCHITECTURE.md` | 进程拓扑/数据通路/UDS 协议/同步事务/配置分层 |
| `INSTALL.md` | 设备部署（构建/文件布局/凭据/systemd/启动顺序） |
| `CONFIGURATION.md` | config 与 credentials 全字段说明 + 调参指引 |
| `TEST_PLAN.md` / `TEST_REPORT.md` | 测试方案 / A01–A15 实测报告汇总 |
| `SHINOBI_ANALYSIS.md` | 第一阶段：Shinobi 源码分析（设计参考，不复用代码） |
| `HARDWARE_COMPATIBILITY.md` | 第二阶段：RK3399Pro 硬件调查与四轮实测 |
| `docs/P1_..P6_ACCEPTANCE.md` | 各阶段验收记录（含全部踩坑与修正） |
| `docs/MODEL_PROVENANCE.md` | 模型来源、转换链路与 SHA256 |
| `docs/NPU_RECOVERY.md` | NPU 驱动装机门禁与故障恢复 |

## 目录结构

```
common/    proto.{h,py}(UDS 协议) / cred.py / ntfy_client.py / pipe_client.py
config/    config.example.yaml
deploy/    systemd/*.service (pipe×2, detector×2, ctrl)
src/pipe/  C 源码（V4L2 采集 / MPP+RGA 管线 / recorder / UDS 服务端, cmake）
src/detector/  live.py(事件状态机+推理) main.py(推理封装) onnx_bind.py(CPU) rknn_bind.py(NPU) decode_yolo.py
src/ctrl/  main.py(同步队列+监控) smb_sync.py(smbclient 封装)
scripts/   convert_yolov5n_rknn.py / hwprobe / hwtest（硬件探针, 仅开发用）
```

**不入库**（`.gitignore`）：`credentials.local.yaml`（NAS 密码）、
`*.rknn`/`*.onnx`/`*.npz`、`scripts/RK3399Pro_npu`、`scripts/rknn-toolkit`、
`scripts/rockchip-librga-demo`（vendor 大目录）、`/tmp` 工件与大媒体。

## 快速开始（设备已部署后）

```bash
sudo systemctl status petrel-pipe-rgb petrel-pipe-nir petrel-detector-rgb \
                      petrel-detector-nir petrel-ctrl
journalctl -u petrel-pipe-rgb -f          # 采集/编码日志
journalctl -u petrel-detector-nir -f      # 检测/事件日志
sqlite3 /opt/petrel/data/state/sync_queue.db 'SELECT id,cam,state,error FROM sync_tasks ORDER BY id DESC LIMIT 10'
```

完整部署流程见 `INSTALL.md`。
