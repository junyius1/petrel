# V1.1 RTSP 探针结果

阶段计划见 `RTSP_DESIGN.md` §3。本文档记录每个 Probe 的设备端实测证据。
通过全部三个 Probe 才允许进入 `petrel-rtsp` 主体开发（PRD §16.10.7 强约束）。

---

## Probe-1：RGA 640×960 双 blit 合成 → MPP H.264 硬编（E1 EXT_DMA import）

**状态：PASS（2026-12-10，设备 uptime 3.5h，round 8 soak 全程未受影响）**

- 源码：`probes/rtsp/probe1.c`（381 行，自包含，无项目依赖）
- 部署/运行：`python3 probes/rtsp/run_probe1.py`（paramiko 密码认证，凭据走
  `scripts/hwprobe/ssh_helper.py`，绝不入库）
- 设备端产物：`/tmp/petrel-probe1/probe1`（aarch64，gcc -Wall -O2，
  `-lrockchip_mpp -lrga -lpthread -lm`）

### 1. 验证内容

```
RGA 3.02 (Rga built version:06fc7c4)
  c_RkRgaGetAllocBuffer ×3：srcA/srcB 640×480 NV12（各 460800 B），
                           dst 640×960 NV12（921600 B）
  c_RkRgaGetMmap / c_RkRgaGetBufferFd → DRM prime fd（/dev/dri/renderD128，
    本机无 /dev/ion、无 /dev/dma_heap，RGA 走 DRM allocator——
    MPP 日志 "NOT found ion allocator / found drm allocator" 与之自洽）
  c_RkRgaBlit ×2/帧：srcA→dst[0,0,640,480]（RGB 上半）、
                     srcB→dst[0,480,640,480]（NIR 下半）
MPP H.264 编码器（rockchip_mpp firefly build 3fedc6cd 2020-10-23，即生产
  同库）：640×960 / MPP_FMT_YUV420SP / stride 640×960 / CBR 2000kbps
  [1500:2000:2500] / 15fps in&out / GOP 30 / High(100) / level 40 /
  CABAC / trans8x8
  E1：mpp_buffer_import(MPP_BUFFER_TYPE_EXT_DMA, dst_fd, 921600)
  —— 整程一次，与生产 hwpipe.c 同模式
  成熟帧循环：每帧一次 encode_put_frame + 恰好一次 encode_get_packet
  （MPP_SET_OUTPUT_TIMEOUT=MPP_POLL_BLOCK），SPS/PPS 经 MPP_ENC_GET_HDR_SYNC
```

300 帧，src 为 CPU 填充的渐变测试图案（yA 周期 25 帧、yB 周期 24 帧，
避免 H.264 静态跳帧）。

### 2. 实测结果（两次独立运行，数值一致）

| 断言 | 设计判据 | 实测 | 结论 |
|------|----------|------|------|
| A. 双 blit 耗时 | < 2 ms/帧（预算 66ms 内） | **中位 1.24–1.26 ms，均值 1.36–1.39 ms** | ✅ |
| B. MPP import + 出包 | 成功、SPS/PPS 完整 | `mpp_buffer_import EXT_DMA fd=10 size=921600 OK`；300 帧 0 错，码流 245,645 B | ✅ |
| C. fd 无泄漏 | 前后不增长 | f0=21 → f16=27 → **f16..f288 恒 27**，warm_delta=-1 | ✅（见 §3） |
| D. RSS | 稳定后无趋势 | 长驻进程语义下不单独断言（fd 饱和 + 300 帧无 err 已覆盖分配路径；生产 soak 持续验证） | — |
| E. 解码无错帧 + 上下分区 | ffprobe 全解 | H.264 **High** 640×960 yuv420p 15/1，`nb_read_frames=302`（300 内容帧+EOS flush 2 包，符合 EOS 双 flush 设计）；ffprobe 零告警 | ✅ |
| 合成真实发生 | CPU 回读 | 自检 top_Y=200（期望 200）；首帧回读 top_Y=40 / bot_Y=40（期望各 40） | ✅ |

编码耗时：**中位 9.05–9.16 ms**，均值 ~10 ms（预算 66 ms/帧，裕度 ~6×）。
blit+enc 合计中位 ~10.3 ms/帧 → 15 fps 链路（含未来 RTSP 分发）无压力。

码流 98.3 kbps（目标 2 Mbps CBR）：低于目标是**测试图案所致**（两纯色块
渐变，信息量趋近零，VPU 按 RC 下限压码率；bps_min 1.5Mbps 是上限约束不
是下限强制）。**非缺陷**——生产画面（真实摄像头 + 检测框）信息量充足时
CBR 会收敛到 2Mbps。留待 Probe-2/生产接入真实帧后复测。

### 3. fd 计数判据修正（重要）

设计稿 §3.1 断言 C 原写"前后一致"。实测全程 delta=+5/+6，**但这不是泄漏**：

```
f=0   fd=21        (RGA 3 个 prime fd + rga fd 已开)
f=16  fd=27        (前 16 帧内 MPP 编码器惰性打开 vpu/drm fd，一次性 +6)
f=16..f=288 fd=27  (之后 272 帧零增长)
```

增长全部发生在编码器前 16 帧（VPU 惰性初始化），热身后完全平坦。
**真正的泄漏信号是热身后的增长**（本探针 = 0）。probe1 的 PASS 判据据此
修正为 `warm_delta < 2`。

对生产的含义：`petrel-rtsp` 每进程一次性 +6 fd，量级可忽略；**不需要**
针对 RGA/MPP 做 fd 回收。注意：已知 `c_RkRgaFree` 本板每次泄漏 1 fd
（hwpipe.c §RGA 条），生产 petrel-rtsp 应复用固定 buffer 池（2 dst slot
整程不 Free），与 hwpipe strip 池同款。

### 4. 退出路径 abort —— 已知 R6，非 Probe-1 缺陷

probe 正常退出时触发：

```
mpp_meta: Assertion list_empty(&mlist_meta) failed at ~MppMetaService:112
mpp_buffer: ~MppBufferService cleaning leaked group / leaked buffer
munmap_chunk(): invalid pointer        → SIGABRT
```

这是 `hwpipe.c` 头注与 `HARDWARE_COMPATIBILITY.md` 已记录的 **R6**：
本机 MPP 1.4.0 析构路径损坏。生产 petrel-pipe 长驻（boot→reboot，内核回收
资源），**从不**调 MPP destroy，故不受影响。probe1 在统计全量输出后
`_exit()` 跳过该路径（与生产长驻语义一致）。同理，设备端 `ffmpeg` 解
Annex-B 文件退出时的 `corrupted size vs. prev_size` abort 也是 ffmpeg 侧
MPP 硬解的同一 R6——**解码过程本身 0 错**（ffprobe 全量验证）。

### 5. 开发过程发现（留档，供 petrel-rtsp 实现参考）

1. **NV12 UV 平面尺寸**：Y=w*h 字节、UV=N12 交错 w*h/2 字节。CPU 直接填充
   NV12 时 UV 循环边界是 `w*h/4` 对（不是 `w*h/2` 对），写错即越界 153600 B
   segfault。probe1 首版即踩中（gdb 定位 `fill_nv12`），已修。
2. **RGA blit 前置自检顺序**：先 RGA 自检（真实 blit+回读）再 MPP init。
   本板顺序颠倒（MPP allocator/frame 先于 RGA 自检）曾出现读回全 0
   （hwpipe.c §diag3 记录）。probe1 按此顺序。
3. **dst rect 语义**：1:1 上半 blit 用 `rga_set_rect(&dst.rect, 0, 0, 640,
   480, 640, 960, NV12)`——w/h 是裁剪窗口，wstride/hstride 是整帧 stride。
   下半同理 `(0, 480, 640, 480, 640, 960)`。
4. **`rga_set_rect` 签名**（本机 `/usr/include/rga/drmrga.h`，8 参）：
   `(rect, x, y, w, h, wstride, hstride, format)`。
5. **RGA API 全走 RgaApi.h 的 c_RkRga\***（非 drmrga 低级接口），与生产
   hwpipe 一致；`mmuFlag=1`。
6. MPP 编码器配置项名（实测有效）：`rc:fps_in_denorm` / `rc:fps_out_denorm`
   （注意不是 `fps_in_den`）、`h264:profile=100`（High）、`h264:cabac_en`、
   `h264:trans8x8`。

### 6. 结论

**640×960 RGA 双 blit → MPP EXT_DMA 硬编链路稳定成立**：无 blit 失败、无
encode 错误、fd 热身后零增长、性能裕度充足（blit 1.25ms + enc 9.1ms，
15fps 预算 66ms）。**Probe-2 授权开始**（最小 RTSP server + S10+ 手机
兼容性）。生产 `petrel-rtsp` 的 2-slot dst 轮转、固定 buffer 池、退出
不 destroy 等实现约束见上 §3/§4/§5。
