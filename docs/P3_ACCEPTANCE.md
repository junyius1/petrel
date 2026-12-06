# P3 验收报告 — 全硬件视频管线 + 绿框 + 录像（Firefly RK3399Pro）

日期：2026-12-06
验证主机：192.168.31.208（Firefly RK3399Pro AIO, Ubuntu 18.04, kernel 4.4.194, aarch64）
MPP 1.4.0 v3fedc6cd / RGA 3.02 / ffmpeg 4.1.4-1firefly2

## 管线

```
V4L2 MJPG 1024x768
 → MPP MJPEG 硬解 → NV16 (MPP_FMT_YUV422SP, DRM)
 → RGA NV16→NV12 (csc, fd 直传)
 → RGA 降采样 640x480 NV12（request_frame 干净输入，画框前）
 → RGA 绿框 4 段 RGBA→NV12（0xFF2C9615，TTL 过期停止绘制）
 → MPP H.264 硬编（E1 零拷贝 import RGA fd，CBR 2Mbps gop30）
 → 管道流式 copy-mux frag MP4（ffmpeg -i pipe:0）
```

单线程 poll 主循环（无锁）：V4L2 DQBUF 间经 frame_sink 喂 hwpipe；
1 深流水线（先消费上一帧再解码本帧）；背压：hwpipe 忙则 V4L2 侧丢帧。

## 启动绿色自检

启动时 RGA 画 64x8 绿条 → `__clear_cache` → CPU 读回断言。
实测全部实例：**Y=150 U=44 V=21**（目标 Y≈150±12 / U≈44±16 / V≈21±16）。

## A08 — 绿框烧进录像 ✅

- UDS `set_boxes` 下发 `{x:200,y:150,w:400,h:300}`（1024x768 坐标），`start_rec` 录 8s。
- 宿主机 ffmpeg 抽帧 f30，RGB 像素统计（border 厚 6）：
  - **边框 4200/4200 像素 = 100% 纯绿 (0,255,0)**
  - 框内中心 (400,300) = (227,213,188) 正常画面
  - 框外 (100,100)/(700,500) 正常画面，0 绿色误染
- 录像文件：h264 1024x768，3.33s（8s 墙钟 ≈ 116 帧 @ 实测 ~14.5fps 采集上限，
  30fps 时间戳下 3.3s，符合 RGB 硬件 fps 限制，见 P1 A01）。

## A09 — 录像稳定/可恢复 ✅

**正常 stop**：stop_rec → 关管道写端 → ffmpeg EOF 自行 finalize frag →
rename 去 `.incomplete` → 删 `.pid`。ffprobe 正常，可完整解码。

**kill -9（异常退出）**：
- 内核关闭 daemon 的管道写端 → ffmpeg 收到 EOF **自行退出 finalize**，
  **无孤儿 ffmpeg**（管道架构核心收益；文件方案做不到）。
- 残留 `.incomplete`（647KB）**仍可播放**：ffprobe h264 1024x768 duration 2.53s，
  完整解码 **76 帧**（frag moov 在头，部分写入不毁文件）；抽帧 f30 绿框 4200/4200 纯绿。
- **重启清理**：daemon 启动扫描，`incomplete cleanup: cleaned=2`，
  残留 `.incomplete`/`.pid` 全部清除；若 `.pid` 指向活 ffmpeg 则先 SIGTERM。

## UDS 接口（/run/petrel/pipe-{rgb,nir}.sock）

协议：`[1B type][4B BE len][payload]`，与 `common/proto.h`/`proto.py` 同步
（`tests/test_proto_sync.py` PASS）。

| 端点 | 验证结果 |
|---|---|
| PING | `{"ok":true}` |
| STATS | cam/running/status/frames/dropped/fps/stage_ms/boxes_active/pipeline |
| SET_BOXES | 整体替换+TTL；`boxes_active` 报未过期数；空 boxes 立即清除 |
| REQUEST_FRAME | 640x480 NV12 裸 460800B，**未画框**（画框前降采样），内容非黑 |
| START_REC | 建 `<root>/<cam>/<day>/`，SPS/PPS 补写流头，fork ffmpeg |
| STOP_REC | 关管道→ffmpeg finalize→rename→清 .pid，返回 file/bytes/duration_ms |

## 性能基线（1024x768，实测）

| 项 | RGB EP17WD | NIR EP17LM |
|---|---|---|
| 采集 fps（硬上限） | ~14.5 | ~17-30 |
| stage_ms decode/rga/encode | 38.6 / 1.2 / 10.3 | 同量级 |
| 编码吞吐 | ~25-30 fps（非瓶颈） | 同 |
| 内存（稳态，含双框长 TTL） | VmRSS ~24MB，VmSize 恒定 | 同 |

**长跑稳定性**：固定 MPP buffer 轮转 + 固定 RGA strip 池后，
带框连续运行 60s+ fd 恒定（37）、内存零增长（此前两处泄漏已修，见下）。

## 本阶段发现并修复的缺陷（按严重度）

1. **录像架构原理错误**：raw 文件 + ffmpeg `-f h264` 读文件——文件 demuxer 不
   tail 追加（读到当前 EOF 即退出，560KB raw 只产出 778B 空壳 mp4）。
   改**匿名管道** `-i pipe:0`（父进程写、ffmpeg 读、关写端=EOF）。
2. **MPP buffer 池长跑泄漏**：`mpp_buffer_get` 每帧新分配、归还后不复用
   （probe 80 帧即 VmSize 线性增长 ~1MB/帧，daemon ~33MB/s → 1-2min OOM）。
   改**固定 buffer**：解码 in×1 + out×2 轮转，编码包 ×3 轮转，热路径零池分配。
3. **RGA 画框 fd 泄漏**：`c_RkRgaFree` 每 strip 泄漏 1 fd（`rga_fdleak` 实测
   60 次 = +60 fd），画框长跑必 EMFILE（1024 上限）。改**固定 2048x8 / 8x2048
   RGBA 条池**，blit 时 src rect 裁尺寸（纯色缩放无损），零 alloc/free。
4. **MPP 解码 packet 成功路径未 deinit**：packet 持有 in_buf 引用，每帧漏还
   （RSS ~33MB/s 的主泄漏）。补 `mpp_packet_deinit`。
5. **SPS/PPS 丢失**：MPP 首帧即发 SPS/PPS，晚于它的 start_rec 导致 raw/流头
   无参数集（`non-existing PPS`）。hwpipe 缓存 37B SPS/PPS，start_rec 补写。
6. **cconfig 十六进制**：`strtol(v,10)` 把 `box_color_word: 0xff2c9615` 解析成
   **0**——绿框自检"全 0"的根因（硬件路径其实一直正确）。改 base 0 自动识别。
7. **JSON 应答两处非法**：`{"ok":true,}` 尾随逗号（PING 无 extra）；
   `"pipeline":on` 字符串值未加引号。
8. **`recorder_stop` off-by-one**：`.incomplete` 是 11 字符，按 12 剥导致
   rename 自引用 no-op，正式文件丢失。
9. **`recorder_start` 缺中间目录** `<root>/<cam>`。
10. **ffmpeg `-framerate 0`**：`r->fps` 在 fork 后才赋值，子进程继承 0。
11. **ffmpeg 输出格式**：`.incomplete` 扩展名猜格式失败，显式 `-f mp4`。
12. **parse_boxes 只解析第一框**：`},{` 分隔未处理；JSON 键值容空格。
13. **MPP 1.4.0 初始化顺序**：RGA 分配+绿色自检必须先于一切 MPP（MppFrame/
    allocator 先于自检破坏堆）；SIGTERM 收尾先停录像再 `_exit(0)`（R6）。

## 验收结论

- A08 绿框烧进录像：**PASS**（100% 纯绿，无错色）
- A09 录像稳定/可恢复：**PASS**（正常 stop 可播；kill -9 部分可播 76 帧；
  重启清理残留；无孤儿 ffmpeg）
- UDS 全端点：**PASS**（14/15，唯一"FAIL"为测试脚本时序假象：检查
  `.incomplete` 在 stop rename 之前，而正式 `.mp4` 存在且可播已单独验证）
- 双路同跑：**PASS**（独立 socket/录像目录/框状态，内存稳定）

## 已知限制

- RGB EP17WD 实测 ~14.5fps 硬上限（P1 A01 已记录）；录像按 30fps 时间戳封装，
  墙钟/时长换算按实际帧率。
- 单客户端串行 UDS（pipe 无状态会话，detector/ctrl 各自短连接，已验证够用）。
- `profile: baseline` 配置键当前未接线（编码器固定 High profile 100 + CABAC，
  与 P2 验证过的 MPP 配置一致；baseline 需求在 P4+ 评估）。
- 检测器 live 联动（request_frame → RKNN → set_boxes 闭环）为下一里程碑；
  P3 以固定框完成 A08/A09 硬件证据。
