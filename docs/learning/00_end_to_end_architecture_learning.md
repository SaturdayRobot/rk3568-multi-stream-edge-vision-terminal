# 端到端总体架构学习文档

> 模块范围：从六路输入到推理、合成、编码、监控、Qt 展示和远程运维的全链路总览。  
> 主要依据：`config/sensors.ini`、`include/video/`、`src/video/`、`include/inference/`、`src/inference/`、`include/monitoring/`、`src/monitoring/`、`qt_monitor/`、`include/remote/`、`src/remote/`。  
> 文档目标：读完后能够解释“一帧图像”和“一条检测结果”在系统里完整走过哪些模块，以及每个模块的边界。

## 第一部分：实现与数据流

### 1. 项目要解决的问题

这个项目不是简单的视频播放器，也不是单模型推理 demo。它是一个 RK3568 板端六路视频 AI 终端，需要同时完成：

- 5 路外部 RTSP 输入。
- 1 路本地 IMX415 V4L2 输入。
- 六路独立 Person/COCO 推理。
- 六路独立 PPE 推理。
- 六路结果隔离和可追踪。
- 2x3 马赛克合成。
- 1080p H.264 编码和 RTSP 输出。
- 事件录像。
- 板端监控、Qt 本地屏展示。
- 远程命令、配置 OTA、模型 OTA 和诊断包。

因此学习时不能只盯一个函数，要围绕四条主线看：

```text
视频帧主线：输入 -> FrameHub -> 马赛克 -> 编码 -> RTSP/录像
推理结果主线：输入帧 -> InferenceJob -> NPU -> ResultStore -> overlay
运行监控主线：各模块统计 -> RuntimeMonitor -> metrics JSON -> Qt/远程
远程运维主线：云端命令 -> MQTT -> CommandHandler -> OTA/诊断 -> 回执
```

### 2. 六路身份表

六路身份是贯穿全项目的基础。任何串路、复用、统计错位，通常都能追到身份映射错误。

| 逻辑源 | `StreamId` | FrameHub source | 配置 section | 马赛克位置 | 固定推理 |
|---|---:|---|---|---|---|
| camera1 | 1 | ExternalRtsp1 | `video_source_external` | 第一行第 1 格 | COCO/Person + PPE |
| camera2 | 2 | ExternalRtsp2 | `video_source_external_2` | 第一行第 2 格 | COCO/Person + PPE |
| camera3 | 3 | ExternalRtsp3 | `video_source_external_3` | 第一行第 3 格 | COCO/Person + PPE |
| camera4 | 4 | ExternalRtsp4 | `video_source_external_4` | 第二行第 1 格 | COCO/Person + PPE |
| camera5 | 5 | ExternalRtsp5 | `video_source_external_5` | 第二行第 2 格 | COCO/Person + PPE |
| IMX415 | 6 | Imx415 | `video_source_imx415` | 第二行第 3 格 | COCO/Person + PPE |

关键记忆点：

- `camera1` 到 `camera5` 都是 RTSP，但不能因此共用检测结果。
- IMX415 不是“第六个 RTSP”，它是 V4L2 管线。
- ResultStore 查询必须携带流身份、任务类型和模型 generation。
- Qt、监控、日志也要按六路输出，不能只输出“RTSP 总体”。

### 3. 一帧 RTSP 图像的完整路径

以 camera1 为例：

```text
MediaMTX camera1
  -> rtsp://192.168.137.1:8555/camera1
  -> StreamLoader
      -> FFmpeg 打开 RTSP
      -> av_read_frame 读 H264/H265 packet
      -> H264 Annex-B 适配
      -> MPP decoder
      -> 解码得到 NV12/NV16 DMA-BUF
      -> DecodedHwFrameDesc 固定池
  -> VisibleRtspPipeline::processingLoop
      -> waitAndGetDecodedFrame
      -> 构造 FrameHub::DmaFrame
      -> 提交到 FrameHub
      -> 按 interval 提交 Person job
      -> 按 interval 提交 PPE job
      -> 查询 ResultStore 最近结果
  -> FrameHub slot ExternalRtsp1
  -> MosaicStreamPipeline
  -> EncodedMediaService
  -> H.264 RTSP 输出和录像
```

这一路有两个重要“异步分叉”：

- 视频帧进入 FrameHub 后继续合成输出。
- 同一帧的 DMA fd 被封装成推理任务，进入 NPU 调度。

视频输出不等推理完成。推理结果晚一点回来后，会被后续画面按年龄窗口叠加。

### 4. 一帧 IMX415 图像的完整路径

IMX415 没有网络拉流和 MPP 解码：

```text
IMX415 sensor
  -> /dev/video0
  -> V4l2CameraPipeline::openDevice
      -> VIDIOC_QUERYCAP
      -> VIDIOC_S_FMT / VIDIOC_G_FMT
      -> VIDIOC_REQBUFS
      -> mmap
      -> VIDIOC_EXPBUF
      -> VIDIOC_QBUF
      -> VIDIOC_STREAMON
  -> captureLoop
      -> poll
      -> VIDIOC_DQBUF
      -> latest mailbox
  -> processingLoop
      -> 创建 V4l2BufferLease
      -> 构造 FrameHub::DmaFrame
      -> 提交 Person/PPE InferenceJob
  -> FrameHub slot Imx415
  -> MosaicStreamPipeline
  -> EncodedMediaService
```

它的关键风险不是网络，而是 V4L2 buffer 生命周期。只要 lease 还没释放，就不能 `VIDIOC_QBUF` 归还给驱动；否则下游还在读 DMA-BUF 时，驱动可能已经开始写下一帧。

### 5. 一条检测结果的完整路径

Person 或 PPE 结果不是直接从输入管线塞进 overlay，而是经过 ResultStore：

```text
输入管线当前帧
  -> InferenceJob
      stream_id
      frame_id
      task_class
      model_handle
      model_generation
      deadline / expire
      frame lease
  -> InferenceScheduler
      -> 校验
      -> 同 flow 替换旧 job
      -> 容量/利用率检查
      -> EDF + DRR 选择
  -> NpuInferenceWorker
      -> InferenceService::executeJob
      -> RGA 从 DMA-BUF 准备模型输入
      -> RKNN 执行
      -> 后处理 detections
  -> ResultStore::publish
      -> 校验身份
      -> 校验过期
      -> 拒绝旧 frame
      -> 固定容量缓存
  -> 输入管线或 overlay 查询 latest
```

ResultStore 的核心键可以简化记成：

```text
stream_id + task_class + model_handle + model_generation
```

如果只用 `stream_id` 查，会把 Person/PPE 混在一起；如果不带 generation，模型热更新后可能把旧模型结果叠到新模型画面上。

### 6. 合成输出闭环

合成输出链路以固定 FPS 运转：

```text
FrameHub
  -> takeSynchronizedGroup(threshold_ms)
  -> 如果同步失败，snapshot latest
  -> 清理 stale source
  -> 为每路构造 RGA layer
  -> RGA 合成到编码器输入 NV12 buffer
  -> 绘制 luma OSD
  -> MPP H.264 encode
  -> RTSP packet queue
  -> RTSP writer
  -> EventRecorder
```

关键点：

- 同步失败不等于输出失败。
- 一路 stale 不阻塞其他路。
- 编码队列和 RTSP packet 队列都有上限。
- 过载时丢旧帧、保最新帧。

### 7. 线程与进程地图

实际线程名称和数量会受配置影响，但按当前设计可按下面理解。

| 类型 | 数量 | 责任 | 不能做的事 |
|---|---:|---|---|
| RTSP loader | 最多 5 | FFmpeg 拉流、packet 送 MPP | 长时间业务处理 |
| RTSP processing | 最多 5 | 取硬解帧、提交 FrameHub/推理 | 等待推理结果 |
| V4L2 capture | 1 | poll + DQBUF，更新 latest | 无界保存历史帧 |
| V4L2 processing | 1 | 创建 lease、提交 FrameHub/推理 | 阻塞驱动 buffer 归还 |
| NPU worker | 1 | 从 scheduler 取 job 并执行 RKNN | 多线程抢同一 NPU |
| Mosaic worker | 1 | 固定节拍选帧、构造合成任务 | 阻塞网络或磁盘 |
| Encoder worker | 1 | RGA 合成、OSD、MPP 编码 | 积压旧帧 |
| RTSP writer | 1 | 发送编码 packet | 阻塞编码主循环 |
| Runtime monitor | 1 个循环 | 指标采集、健康监督、metrics 文件 | 阻塞视频主链 |
| MQTT worker/status | 远程开启时 | 命令、状态、回执 | 直接操作高危命令无审计 |
| Qt monitor 进程 | 可选 | 读取 metrics 并绘图 | 控制视频实时路径 |

### 8. 队列与背压地图

项目中每个缓冲点都应该问四个问题：容量多大、满了怎么办、帧最大年龄多少、统计在哪里。

| 模块 | 缓冲点 | 容量/策略 | 过载行为 |
|---|---|---|---|
| RTSP | decoded ready queue | `loader_max_ready_depth`，目标深度 `loader_target_ready_depth` | 丢旧帧、保最新 |
| V4L2 | latest mailbox | 只保留最新 buffer | 旧 latest 未消费则归还并计数 |
| FrameHub | per-source sync queue | `sync.queue_depth`，最大 clamp | 丢弃不可能同步的旧帧 |
| Scheduler | mailbox/candidate set | 六路 x 任务类固定上限 | 替换同 flow 旧 job、拒绝过载 job |
| EncodedMediaService | composed frame queue | `stream_queue_size` | drop oldest 或 consume latest |
| RTSP output | packet queue | `rtsp_packet_queue_size` | 溢出后等待 IDR resync |
| EventRecorder | ring/pending queue | `record.*capacity` | 合并、丢旧、硬上限 |
| Remote OTA | staging/progress | 文件和命令超时约束 | 失败回滚、发布 result |

### 9. DMA-BUF 生命周期地图

视频系统最难的问题之一是“谁拥有 buffer”。可以按来源记：

#### 9.1 RTSP/MPP 解码 buffer

```text
MPP decoder 输出 buffer
  -> StreamLoader callback 创建 frame_hold
  -> DecodedHwFrameDesc 持有 frame_hold
  -> VisibleRtspPipeline 构造 DmaFrame/InferenceFrameRef
  -> 下游 shared_ptr lease 持有
  -> FrameHub/RGA/推理释放
  -> frame_hold 析构
  -> MPP buffer 可复用
```

#### 9.2 V4L2 buffer

```text
VIDIOC_DQBUF
  -> V4l2BufferLease
  -> DmaFrame/InferenceFrameRef 持有 lease
  -> 下游释放
  -> lease 析构
  -> VIDIOC_QBUF
  -> 驱动重新采集
```

排查花屏、偶发崩溃、FPS 下降时，优先检查这些 lease 是否过早释放或长期不释放。

### 10. 延迟观测模型

当前代码和文档中能看到 T0 到 T4 一类的延迟记录。学习时可以按下表理解：

| 点位 | 含义 | 典型来源 |
|---|---|---|
| T0 | 采集/输入时间 | RTSP PTS 映射或 V4L2 timestamp |
| T1 | 解码/采集 ready | MPP callback 或 DQBUF 后处理 |
| T2 | 进入 FrameHub/处理阶段 | 输入 pipeline |
| T3 | 被马赛克选择 | FrameHub/Mosaic |
| T4 | 编码提交或输出相关 | EncodedMediaService |

如果后续要严格做端到端验收，可以继续扩展 T5/T6，例如 RTSP 发送完成、接收端显示时间。但没有实机测量时，不能把这些推断为真实显示延迟。

### 11. 配置到模块的对应关系

| 配置 section | 影响模块 | 代表字段 |
|---|---|---|
| `visible_inference` | InferenceService、Scheduler、输入管线任务提交 | `model_coco`、`model_ppe`、`external_models`、`external_reuse_enable` |
| `specific_task_*` | Specific 扩展任务 | `enable`、`model_path`、`target_fps`、`deadline_ms` |
| `video_source_external*` | RTSP StreamLoader | `url`、`loader_rtsp_transport`、`loader_max_ready_depth` |
| `video_source_imx415` | V4L2 pipeline | `device`、`width`、`height`、`pixel_format`、`rotation` |
| `mosaic_stream` | Mosaic/EncodedMediaService | `width`、`height`、`fps`、`bitrate`、`draw_overlay` |
| `sync` | FrameHub sync | `threshold_ms`、`queue_depth`、`source_stale_ms` |
| `record` | EventRecorder | `pre_seconds`、`post_seconds`、`ring_max_mb` |
| `watchdog` | RuntimeMonitor/systemd | `enable`、`timeout_sec` |
| `mqtt`/`device` | RemoteManager/MQTT | broker、TLS、device id |

### 12. 学代码的推荐顺序

如果从零开始读源码，建议不要从 `main.cpp` 一路跳到底，而是按下面路线：

1. `include/core/stream_identity.h`：先掌握六路身份。
2. `config/sensors.ini`：知道每个模块的运行参数。
3. `include/video/input/*pipeline.h`：看两个输入管线的共同输出是什么。
4. `include/video/core/frame_hub.h`：看 DmaFrame、Overlay、sync queue。
5. `include/inference/scheduling/inference_job.h`：看推理任务身份。
6. `include/inference/scheduling/inference_scheduler.h`：看调度器公开接口和统计。
7. `include/inference/results/result_store.h`：看结果发布和查询约束。
8. `include/video/composition/mosaic_stream_pipeline.h`：看合成服务边界。
9. `include/video/output/encoded_media_service.h`：看编码输出边界。
10. `src/app/runtime_monitor.cpp`：看运行中如何观测这一切。
11. `include/remote/remote_manager.h` 和 `docs/REMOTE_MANAGEMENT.md`：看远程闭环。

### 13. 初学者最容易混淆的点

| 容易混淆 | 正确理解 |
|---|---|
| 五路 RTSP 来自同一个 Windows 源就能复用结果 | 禁止。逻辑流必须独立推理和追踪 |
| 输出 FPS 降了就是优化延迟 | 禁止把降质当优化，FPS/分辨率/码率/模型输入不能暗降 |
| NPU 多线程就一定更快 | RK3568 默认单 NPU worker，重点是调度公平和过期丢弃 |
| RSS 不涨就没有泄漏 | DMA-BUF、CMA、MPP/V4L2 buffer 也要看 |
| Qt 上位机是主程序的一部分 | Qt 是独立观测层，通过 metrics 文件解耦 |
| 有 hot swap 接口就等于模型热更新可生产 | 需要板端自检、generation 切换、故障注入和回滚证据 |

### 14. 端到端排障示例

#### 14.1 画面有，但检测框不动

排查顺序：

1. 输入 pipeline 是否提交 job。
2. `InferenceScheduler` 是否 accepted 或被 reject。
3. `NpuInferenceWorker` 对应 stream/task completion 是否增长。
4. `InferenceService` 模型是否 ready。
5. `ResultStore::publish` 是否拒绝过期或旧结果。
6. overlay 查询是否传入正确 `stream_id/task_class/model_generation`。
7. 检测结果年龄是否超过最大复用窗口。

#### 14.2 某一路画面长期显示旧帧

排查顺序：

1. 输入源是否在线。
2. RTSP ready queue 或 V4L2 latest 是否有新帧。
3. FrameHub slot sequence 是否增长。
4. `source_stale_ms` 是否生效。
5. Mosaic 是否 fallback snapshot。
6. Qt/metrics 是否 stale，避免看旧指标误判。

#### 14.3 运行一段时间后内存或 buffer 占用增长

排查顺序：

1. RSS/PSS。
2. DMA-BUF 总数和大小。
3. CMA。
4. V4L2 DQBUF/QBUF 是否配对。
5. MPP decoded frame hold 是否释放。
6. FrameHub retired lease 是否释放。
7. EventRecorder ring/pending 是否触及上限。
8. Remote diagnostics/OTA 是否留下 staging 文件。

### 15. 学习验收清单

读完所有模块后，应该能独立回答：

- 六路身份如何从配置映射到 `StreamId`、FrameHub source、ResultStore key 和 Qt UI。
- RTSP 与 V4L2 输入链路在 buffer 生命周期上有什么不同。
- 为什么视频主链不能等待推理结果。
- Scheduler 为什么要同时做替换、过期清理、EDF 和 DRR。
- ResultStore 如何防止跨路、跨任务、跨模型版本串结果。
- FrameHub 为什么既有同步组也有 snapshot fallback。
- RGA/Mpp 编码链路为什么要使用 DMA-BUF。
- metrics JSON 由谁写、谁读、如何判断 stale。
- 远程 OTA 的最小安全闭环是什么。
- 哪些结论必须有板端实测证据才能说“完成”。

## 第二部分：笔试与面试题

### 笔试题

1. 请画出六路视频从输入到 RTSP 输出的总数据流。  
   参考要点：RTSP/V4L2 输入、FrameHub、Mosaic、RGA、MPP Encoder、RTSP writer。

2. 请说明一条 Person 检测结果从任务提交到 overlay 的路径。  
   参考要点：InferenceJob、Scheduler、NPU worker、InferenceService、ResultStore、latest 查询。

3. 为什么 `stream_id` 是整个系统的核心字段？  
   参考要点：输入、推理、结果、统计、UI、远程诊断都依赖它防止串路。

4. 项目中有哪些队列或缓冲点？它们的过载策略是什么？  
   参考要点：RTSP ready、V4L2 latest、FrameHub sync、Scheduler mailbox、编码队列、RTSP packet queue、录像 ring。

5. DMA-BUF lease 的共同思想是什么？  
   参考要点：底层 buffer 由驱动/MPP 管理，下游用 shared lease 延长生命周期，最后释放归还。

6. 为什么系统宁愿丢旧帧，也不补算历史帧？  
   参考要点：实时性优先，旧帧没有当前业务价值，补算会扩大延迟。

7. Qt 上位机和主程序为什么通过文件解耦？  
   参考要点：进程隔离、故障隔离、简单可观测接口。

8. 远程模型更新为什么不能只替换文件？  
   参考要点：需要校验、加载、warm-up、自检、generation 切换和回滚。

9. 未经实机测量时，哪些话不能说？  
   参考要点：不能宣称 p95 延迟、稳定性、温度、内存、NPU 性能已经达标。

10. `Specific` 任务为什么默认关闭？  
    参考要点：保留扩展，不影响 Person/PPE 固定任务；过载时优先降级。

### 相关八股题

1. 实时系统里 throughput、latency、jitter 分别是什么意思？  
   参考要点：吞吐量关注单位时间处理量；延迟关注单个请求耗时；抖动关注延迟波动。

2. `system_clock` 和 `steady_clock` 的区别是什么？  
   参考要点：system_clock 是墙上时间，可能被 NTP 调整；steady_clock 单调递增，适合超时和耗时计算。

3. 生产者-消费者模型为什么常配合有界队列使用？  
   参考要点：解耦速率、控制内存上限、暴露背压和丢弃策略。

4. 零拷贝的收益和风险分别是什么？  
   参考要点：减少 CPU copy 和内存带宽；风险是生命周期、cache sync、跨设备格式兼容更复杂。

5. 什么是 backpressure？实时视频系统为什么不能无限背压到输入端？  
   参考要点：下游慢导致上游受限；实时画面旧帧价值低，通常丢旧保新。

6. RAII 在 C++ 资源管理中解决什么问题？  
   参考要点：对象析构自动释放文件描述符、锁、buffer、设备句柄，减少异常路径泄漏。

7. 多线程系统里 mutex、condition_variable、atomic 各适合什么场景？  
   参考要点：mutex 保护复合状态；条件变量等待状态变化；atomic 适合简单计数和标志。

8. p50、p95、p99 为什么比平均值更适合评估实时体验？  
   参考要点：平均值会掩盖长尾；高分位能反映卡顿、排队和偶发阻塞。

9. 进程隔离和线程隔离的区别是什么？  
   参考要点：进程故障边界和权限边界更清晰；线程共享地址空间，通信轻但相互影响更大。

10. 配置热更新为什么需要 schema 校验和 dry-run？  
    参考要点：先发现格式、范围和语义错误，避免坏配置直接破坏运行态。

### 面试题

1. 你接手这个项目后，第一天会如何建立全局理解？  
   参考要点：读 stream identity、配置、输入 pipeline、FrameHub、InferenceJob、Scheduler、ResultStore、RuntimeMonitor。

2. 如何证明六路视频和六路推理没有串路？  
   参考要点：配置、代码 key、统计、不同画面实测、ResultStore 查询参数、日志中 stream_id/frame_id。

3. 如果系统输出卡顿，但输入 FPS 正常，你会怀疑哪些模块？  
   参考要点：FrameHub sync、RGA、编码、RTSP packet queue、网络输出、录像 I/O。

4. 如果 NPU worker 很忙但 ResultStore 更新慢，你会怎么查？  
   参考要点：任务过期、模型失败、后处理异常、publish 拒绝、generation 不匹配。

5. 如何设计一次安全的低延迟优化实验？  
   参考要点：一次只改一个变量，记录 p50/p95/p99、FPS、码率、花屏、精度、回滚点。

6. 如果远程 OTA 后设备异常，你希望系统留下哪些证据？  
   参考要点：cmd_id、包 hash、配置/模型版本、progress、result、日志、回滚状态、健康指标。

7. 为什么有界队列是这个项目的底层设计原则？  
   参考要点：实时性、内存上界、可观测丢弃、稳定性测试可证明。

8. 如果要新增第七路视频，哪些地方一定要改？  
   参考要点：StreamId、FrameHub source、配置、布局、scheduler 容量、metrics、Qt UI、ResultStore 测试。

9. 如果面试官问“这个项目最难的工程点是什么”，你会怎么答？  
   参考要点：多路实时视频、NPU 调度公平、DMA-BUF 生命周期、结果隔离、可观测和远程回滚闭环。

10. 如何区分“代码实现完成”和“板端验收完成”？  
    参考要点：代码/编译只是 L1/L2；板端功能、性能、稳定性、故障注入和回滚才是更高等级证据。
