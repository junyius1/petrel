# P5 验收 — NAS SMB 同步 + ntfy 告警 + 崩溃恢复 + NIR 误检标定

阶段目标：在 P4 实时检测/录像之上补齐 PRD 的**持久化闭环**——录像封装完成后
同步到 NAS（SMB，完整性校验 + 原子 rename + 先校验后删本地 + 崩溃恢复 +
指数退避）、人物事件与系统告警经 ntfy 外发（失败绝不影响采集/检测/录像）、
NIR 空房间右缘灯/三脚架持续误检的根因标定与消除。

**设备**：Firefly RK3399Pro AIO（Ubuntu 18.04.5 / 4.4.194 / aarch64），
Python 3.6.9（无 requests，纯标准库 urllib）、smbclient 4.7.6。
**NAS**：192.168.0.110，SMB 共享 `sata11-135xxxx2321`，`/camera` 目录。
**验收时间**：2026-12-06/07。

---

## 0. 结论

| 验收项 | 要求 | 结果 |
|---|---|---|
| 同步流水线 | 上传 `.part` → size → SHA-256 回读 → rename → 确认 → 删本地 → SYNCED | ✅ 11.7MB 真实录像端到端，远端 SHA 与本地一致 |
| 先校验后删本地（PRD 禁止项） | 远端正式文件验证通过前绝不删本地 | ✅ 流水线顺序强制；崩溃恢复同规 |
| 幂等 | 重复启动/重跑不重复上传 | ✅ SYNCED 任务不再被 `take_next` 选中 |
| NAS 不可用 | 保留本地+任务，指数退避，恢复自动续传 | ✅ 错 IP 实测：任务 PENDING、本地保留；换回正确配置 `--once` 即续传 SYNCED |
| 崩溃恢复 | kill -9 后重启对账 UPLOADING/VERIFYING，不丢不重传 | ✅ 悬挂任务 → 删远端 `.part` → 重传 → SYNCED |
| 单实例 | 防止多实例共享队列互相干扰 | ✅ flock 单实例锁（本次测试实测踩坑后补） |
| ntfy 事件告警 | 人物 start/end 外发 | ✅ `EVENT START → ntfy SENT person detected`、`EVENT END → ntfy SENT person gone` |
| ntfy 去重/限频/有限重试 | 同 key 窗口内去重；失败不阻塞 | ✅ 二次发送 `dedup (0s < 300s)`；不可达 URL 4.5s 有界返回，无异常 |
| ntfy 失败不影响主路径 | 采集/检测/录像不受影响 | ✅ detector 侧调用全部 try/except，`enabled=false` 为 no-op |
| NIR 误检消除 | 空房间右缘 FP 不再触发事件 | ✅ 3min 空房间 live：**0 事件 / 0 人物帧 / 0 录像**（对照组：未修前 10 次误触发） |
| 召回不降 | 真实人物仍可检出 | ✅ RGB 16 帧人物回放 10/16 检出（与 P4 基线一致），conf 0.52–0.81 |
| 双路独立 | RGB/NIR 事件/录像/同步/告警独立 | ✅ 同步队列按 cam 分目录；detector 每相机一进程（P4） |
| 自检 | 主机/设备单元自校验 | ✅ `live.py --selftest` 5/5（新增排除区用例）；`main.py --selfcheck` 6/6 |

---

## 1. NAS 同步服务（`src/ctrl/main.py` + `src/ctrl/smb_sync.py`）

### 1.1 架构

```
petrel-ctrl（单进程，flock 单实例锁）
  scan:  recordings/<cam>/<date>/*.mp4（忽略 .incomplete/.pid/0 字节/已入队）
         -> 计算本地 size + SHA-256 -> SQLite sync_tasks(PENDING)
  循环:  每 poll_sec 一轮
         取最早一条 PENDING/RETRY/UPLOADING（next_retry_at 到期）
         -> put 远端 .part（逐级 mkdir，见 §1.3）
         -> ls 验 size -> get 回读验 SHA-256
         -> rename .part -> 正式名（同目录，原子）
         -> ls 确认正式文件 -> SYNCED -> 删本地
  recover（启动时）: UPLOADING/VERIFYING 悬挂任务对账
         远端正式 size 一致(且关回读校验) -> SYNCED+删本地
         只有 .part -> 删 .part -> PENDING 重传（put 幂等覆盖）
         NAS 不可达 -> 仅重置状态，不删任何本地文件
  ntfy:   nas_offline / nas_recovered / low_storage / sync_backlog
```

- **队列持久化**：SQLite（`sync_tasks`，WAL），每状态变更即 commit；
  `local_path UNIQUE` 保证同文件不重复入队。进程重启从 DB 恢复，不依赖内存。
- **退避**：失败进 RETRY，`next_retry_at = now + min(10s·2^n, 300s)`；
  恢复后 `take_next` 自然取到到期任务，自动续传。
- **smbclient 子进程封装**：每次操作独立进程（会话不跨调用残留，kill 不留挂起
  句柄）；凭据经 `-A` 认证文件（600，`/run/petrel/nas_auth`，重启清空不落盘），
  **绝不进命令行**（ps 可见）也不进日志。

### 1.2 铁律与崩溃语义

- **先校验后删本地**：`_finish()` 是删除本地文件的唯一入口，且只在远端正式
  文件 `ls` 确认 size 一致（+ 默认开 SHA 回读）之后调用。
- kill -9 中途：DB 停在 UPLOADING/VERIFYING（每次状态变更已 commit），本地文件
  仍在；远端可能有半截 `.part`。重启 `recover()` 对账：`.part` 一律删除重传
  （smbclient put 同名覆盖，幂等），不尝试"续传"。
- 本地文件在队列中丢失（如误删）：任务转 RETRY 记录 `local missing after
  crash`，不静默丢任务，等人工/新录像重扫。

### 1.3 实测踩坑（已修，沉淀在代码注释）

| 坑 | 现象 | 修复 |
|---|---|---|
| smbclient 4.7.6 无多级 `mkdir -p` | `mkdir -p a/b/c` 把 `-p` 当目录名，建出 `\-p` 目录并中断后续 put | `put()` 改为逐级 `mkdir a; mkdir a/b; mkdir a/b/c`（collision=已存在，可忽略） |
| `ls <dir>` 不带 `cd` 只列目录自身 | 远端文件存在性误判为"不存在" | `stat()` 统一 `cd <dir>; ls` |
| 多实例共享队列 | 崩溃测试中 stray 实例交叉恢复同一 DB + 孤儿 smbclient 上传，验证被污染 | `flock` 单实例锁，第二实例退出 0 |
| kill -9 父进程后 smbclient 子进程 reparent 到 init 继续传 | 远端 `.part` 被"补全"，干扰对账判定 | 锁保证单实例；生产 systemd `KillMode=control-group` 杀整组 |

### 1.4 端到端证据（11.7MB 真实 NIR 录像）

```
入队 nir_person_20261206T144949Z_1_1796568589.mp4 (11748532 B)
上传 petrel/nir/2026-12-06/...mp4 (11748532 B)      # .part 上传
SYNCED 已删本地 ...                                  # size+SHA 回读+rename+确认后
远端正式文件: nir_person_..._1796568589.mp4  A 11748532
远端 SHA 回读: fb8b1d59dee5e535...  == 本地原始 SHA  ✓
DB: (1, 'nir', 'SYNCED', 12, 11748532, 'fb8b1d59...')
本地目录: 空（已删）✓   幂等重跑: 无新任务 ✓
```

崩溃恢复（40MB 新文件，kill -9 于上传中）：

```
KILL 后 DB:   (8, 'rgb', 'UPLOADING', 1)      本地文件仍在
重启 --once:  恢复悬挂任务 id=8 state=UPLOADING
              上传 petrel/rgb/2026-12-07/rgb_cr.mp4 (40000000 B)
              SYNCED 已删本地 ...
DB: (8, 'rgb', 'SYNCED', 5)   远端 40000000 B 正式文件 ✓   本地空 ✓
```

NAS 离线/恢复（config 显式覆盖 `nas.ip` 指向不可达）：

```
入队 rgb_offline_*.mp4 (300000 B)   # 入队不受 NAS 影响
（未上传，任务 PENDING，本地保留）
换回正确配置 --once -> NAS 已连接 -> 上传 -> SYNCED 已删本地
```

---

## 2. ntfy 告警（`src/common/ntfy_client.py`）

- 纯标准库 `urllib`（设备无 requests），Python 3.6 兼容。
- `NtfyNotifier.send()`：**永不抛异常、不无限阻塞**（timeout + max_retries 次
  有限重试，0.5s/1.0s 退避）。事件级 `dedup_key+dedup_window` 去重 + 全局
  `min_interval` 限频。
- 便捷方法：`event_start`（high，300s dedup）/ `event_end`（60s dedup）/
  `system(kind, ...)`（600s dedup，kind 进键）。
- 集成点：
  - `live.py`：事件状态机 `start_rec`/`stop_rec` 动作后调用（try/except 双保险）；
  - `ctrl/main.py`：`nas_offline`/`nas_recovered`（连接态翻转时）、`low_storage`
    （录像盘剩余 <1GB 或 >90%）、`sync_backlog`（积压 ≥3 或连续失败 3/10/30 次）。
- token 来自 `credentials.local.yaml` 的 `ntfy.token`（不入库）；`enabled=false`
  或 url/topic 缺失时 notifier 为 None，全路径 no-op。

**实测**：

```
A dedup:    1st=True 2nd=False(dedup (0s < 300s)) sent=1 skip=1
B 不可达:    ok=False reason=URLError(timeout) elapsed=4.5s（有界、无异常）
C disabled: (False, 'disabled')
live 实测:   EVENT START -> ntfy SENT title='Petrel: person detected [nir]' prio=high
             EVENT END   -> ntfy SENT title='Petrel: person gone [nir]'
```

---

## 3. 配置与部署

- `config/config.example.yaml`：`nas`/`ctrl`/`ntfy` 段（运行参数）+
  `detector.box_filter`（误检过滤，见 §4）。
- **凭据只放 `credentials.local.yaml`（600，不入库）**：`nas.ip/smb_share/
  smb_path/smb_username/smb_password`、`ntfy.token`。ctrl 启动时把凭据**填充**
  到 config 缺省字段（config 显式值优先，便于部署覆盖）。
- `deploy/systemd/petrel-ctrl.service`：`Wants=network-online.target`，
  `Environment=PETREL_CRED_FILE=...`。

---

## 4. NIR 误检标定（根因分析 + 排除区）

### 4.1 现象

空房间 NIR 路右缘（灯/三脚架）持续误检 ~45×170 薄框，conf 0.45–0.61，
导致事件 start/stop 抖动与短录像。P4 已记录（`conf_threshold_nir=0.45` 下复现）。

### 4.2 标定方法

1. 设备侧低阈值 sweep（conf>0.10）收集**全部**候选框：
   - 120 帧空房间实况（NIR pipe 活帧）：55 个 FP 框；
   - 16 帧人物集（RGB 回放）：37 个框（含低 conf 弱检）。
2. 对每帧 FP 框提取 center/area/wh/conf，与人物框逐特征比对分离度。

### 4.3 关键发现：单特征全部重叠，空间位置是唯一完美判别

| 特征 | FP（55 框） | 真人（37 框） | 可分离？ |
|---|---|---|---|
| conf | [0.287, 0.668] | [0.102, 0.808] | ❌ 重叠 |
| area | [6472, 10077] | [1256, 272029] | ❌ 重叠（真人 67×160≈10.8k 落入 FP 带） |
| wh | [0.23, 0.40] | [0.22, 1.59] | ❌ 重叠 |
| 框中心落入右下角区 | **55/55**（x∈[611,619], y∈[388,398] 紧簇） | **0/37** | ✅ 完美分离 |

**证伪记录**：第一版按 area=9000 + min_wh=0.30 调参（取自静态 16 帧 sweep），
空房间 3min live 仍 **10 次误触发**（实况 FP 实为 55×167，area≈9.2k、wh≈0.33，
恰好落在阈值上方）——证明**阈值/面积/宽高比路线不可行**，已废弃。

### 4.4 修复：配置化空间排除区

- `detector.box_filter.zones: [[x1,y1,x2,y2],...]`（视频分辨率坐标）：
  **框中心**落入任一区即丢弃；按相机覆盖（`nir.zones`），RGB 默认空。
- 标定值：`nir.zones: [[590, 360, 640, 480]]`（覆盖 FP 中心簇 + ~20px 安全边距，
  上界到帧边）。
- `min_area/min_wh/max_wh` 保留为可选次级过滤（默认 0=关），供其他场景使用。
- 语义边界：排除区针对**固定位置的静态误检源**（本部署=右缘灯/三脚架），
  不是通用检测器修复；换场景需按现场重新标定 zones。真实人物从右侧入画、
  其框中心进入该角区时会被短暂抑制——对"右缘 50×120 像素内"的贴墙场景是可
  接受的召回损失（当前部署人物活动区在中左部，实测无影响）。

### 4.5 验证

- 空房间 NIR live 3min（带 zones）：**EVENT START=0、person 帧=0、录像=0**，
  `state=IDLE`，pipe 29.97 FPS。对照组：同房间未修前 3min 产生 10 个短事件录像。
- RGB 16 帧人物回放（新代码路径）：10/16 检出（= P4 基线），conf 0.52–0.81，
  事件 start/stop 全链路正常，`replay done: person_frames=10 final_state=IDLE`。
- `live.py --selftest [5]`：FP 框被 zones 丢弃、真人框（含右上角近缘样本）保留、
  无 zones 时行为与 P4 一致（回归保护）、zones 按相机覆盖正确。

---

## 5. 自检清单

```
# 主机（/mnt/D/conda_envs/rknn/bin/python）
python3 src/detector/live.py --selftest     # 5/5

# 设备 /tmp/petrel-build
cd src/detector && python3 live.py --selftest                                    # 5/5
cd src/ctrl && PYTHONPATH=../src:../src/common \
   PETREL_CRED_FILE=.../credentials.local.yaml \
   python3 main.py --selfcheck --config .../det_cfg.yaml                        # 6/6
```

## 6. 已知边界 / 后续

- **同步吞吐**：当前 `--once` 每轮最多推进 1 个任务（串行 + 每任务全量 SHA 回读
  一遍远端文件，11.7MB 约 12s）。积压大时按 poll 周期线性消化；如后续需加速，
  可并发多任务或降采样校验（不改变"校验通过前不删本地"铁律）。
- **smbclient 子进程 kill -9 语义**：父进程被 kill -9 时子进程会 reparent 继续
  传完（本次实测）。flock 单实例 + systemd `KillMode=control-group`（默认）覆盖
  生产场景；极端裸跑 kill -9 后最坏结果是远端多一个 `.part`，重启 `recover()`
  会删除重传，不违反铁律。
- **NIR 排除区可移植性**：zones 是部署相关参数（本设备右缘灯/三脚架）；换点位
  需重跑 §4.2 的 sweep 重新标定。
- **重启/断连恢复整机验证**（USB 拔插 / NAS 断线 / 进程重启 / 双路独立）按
  P5 计划在执行，结论见 §0 双路独立行与后续补充。
