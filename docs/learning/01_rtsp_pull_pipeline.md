# RTSP 拉流管线学习文档

> 模块范围：外部 `camera1` 到 `camera5` 的 RTSP 输入链路。  
> 主要源码：`include/video/input/stream_loader.h`、`src/video/input/stream_loader.cpp`、`include/video/input/visible_rtsp_pipeline.h`、`src/video/input/visible_rtsp_pipeline.cpp`。  
> 主要配置：`config/sensors.ini` 中 `video_source_external`、`video_source_external_2` 到 `video_source_external_5`。

## 第一部分：实现与数据流

### 1. 模块定位

RTSP 拉流管线负责把 Windows/MediaMTX 侧输出的五路 RTSP 视频接入板端，经过 FFmpeg 解复用、MPP 硬件解码后，向两个方向分发：

1. 视频主链：以 DMA-BUF 帧的形式交给 `FrameHub`，后续参与 2x3 马赛克合成、编码和 RTSP 输出。
2. 推理链：按配置周期把当前帧封装成 `InferenceJob`，分别提交 Person/COCO 和 PPE 推理任务。

它不在视频主链上等待推理结果。检测框来自 `ResultStore` 中对应流、对应模型版本的最近结果，结果太旧则不叠加。

### 2. 配置入口

每一路外部 RTSP 在 `config/sensors.ini` 中有独立 section，例如：

```ini
[video_source_external]
id=1
enabled=true
input=rtsp://192.168.137.1:8555/camera1
inference_interval_ms=150
loader_rtsp_transport=tcp
loader_max_ready_depth=8
loader_target_ready_depth=0
loader_pts_pacing_enable=false
loader_rtbufsize_bytes=1048576
loader_stimeout_us=2000000
loader_max_delay_us=100000
```

关键点：

- `id` 决定流身份，最终映射为 `StreamId::Camera1` 到 `StreamId::Camera5`。
- `input` 是实际 RTSP URL。
- `inference_interval_ms` 控制推理采样周期，不控制视频输出 FPS。
- `loader_max_ready_depth` 限制解码后待处理帧描述符队列深度。
- `loader_target_ready_depth=0` 表示积压时只消费最新可用帧，降低预览排队延迟。
- `loader_pts_pacing_enable=false` 表示预览链路不按 RTSP PTS sleep 平滑发布，由马赛克输出固定 30fps 节奏。
- `loader_rtsp_transport=tcp` 当前默认偏向稳定性，牺牲一部分极限低延迟。

### 3. 总体数据流

```text
MediaMTX/RTSP
  -> StreamLoader::operator()
  -> FFmpeg avformat_open_input / av_read_frame
  -> H264/H265 packet
  -> MPP 硬件解码
  -> mpp_decoder_frame_callback
  -> DecodedHwFrameDesc 固定池 + ready queue
  -> VisibleRtspPipeline::processingLoop
  -> FrameHub::DmaFrame
      -> FrameHub::updateDma
      -> MosaicStreamPipeline
  -> InferenceJob(Person)
      -> InferenceScheduler
  -> InferenceJob(PPE)
      -> InferenceScheduler
  -> ResultStore::latest(...)
      -> overlay 检测框
```

### 4. `StreamLoader`：拉流与硬解码

`StreamLoader` 是每一路 RTSP 的底层拉流器，负责网络输入、码流解析、硬件解码和解码帧缓存。

#### 4.1 FFmpeg 低延迟拉流方案

`StreamLoader` 初始化 FFmpeg 输入时会设置一组偏低延迟的选项：

- `rtsp_transport`：来自配置，当前通常是 `tcp`。
- `rtbufsize`：限制 FFmpeg 接收缓存。
- `reorder_queue_size=0`：减少重排序缓存。
- `stimeout` / `rw_timeout`：设置读写超时，避免网络异常无限阻塞。
- `max_delay`：限制解复用层最大延迟。
- `probesize=32768`、`analyzeduration=100000`、`fpsprobesize=2`：缩短探测时间。
- `fflags=nobuffer`、`flags=low_delay`、`flush_packets=1`：降低缓冲倾向。
- reconnect 相关选项：断线后允许自动恢复。

这些配置的目标是“尽早拿到可解码 packet”，而不是追求完整缓存。由于视频主链要求低延迟，过期帧没有补算价值。

#### 4.2 H264/H265 码流处理

拉流成功后，`StreamLoader` 查找视频流并识别 codec：

- H.264：如输入不是 Annex-B 格式，会使用 `h264_mp4toannexb` bitstream filter 转换。
- H.265：按 HEVC packet 送入 MPP。

MPP 解码器通常期望 Annex-B 风格的起始码码流。若 H.264 不转换，可能出现解码器无法正确识别 SPS/PPS、首帧出不来或断续花屏。

#### 4.3 MPP 硬件解码回调

MPP 解码出帧后通过 `mpp_decoder_frame_callback` 回到 `StreamLoader`。回调中会做严格校验：

- 只接受有效 DMA-BUF fd。
- 只接受线性 NV12 或 NV16。
- 拒绝压缩、tile、10-bit 或参数不完整的格式。
- 检查宽、高、stride、buffer size 等几何信息。

通过校验后，回调创建 `DecodedHwFrameDesc`，字段包括：

- `dma_fd`：解码输出 DMA-BUF。
- `width`、`height`、`hor_stride`、`ver_stride`：图像几何。
- `format`：NV12 或 NV16。
- `buffer_size`：DMA buffer 大小。
- `pts_us`：码流时间戳。
- `ready_mono_ns`：板端准备好时间。
- `frame_hold`：MPP buffer 的生命周期持有对象。

`frame_hold` 很关键：只要后续 FrameHub、RGA 或推理还在使用这块 DMA-BUF，就不能让底层 MPP buffer 被提前归还。

#### 4.4 固定池与 ready queue

`StreamLoader` 使用固定容量的解码描述符池，当前容量为 16。解码回调不在堆上无界创建对象，而是从池里取空闲 descriptor。ready queue 也有最大深度：

- ready queue 满了会按策略丢弃旧帧。
- `target_ready_depth=1` 时，队列倾向只保留最新可用帧。
- 丢弃会计入统计，便于监控延迟与过载。

这符合项目约束：实时视频链路宁愿丢过期帧，也不补算历史帧。

### 5. `VisibleRtspPipeline`：线程模型与业务分发

每一路 RTSP 对应一个 `VisibleRtspPipeline`，上层负责将 `StreamLoader` 的解码帧接入业务系统。

#### 5.1 线程模型

典型线程：

- loader thread：运行 `StreamLoader::operator()`，负责拉流、读 packet、送 MPP 解码。
- processing thread：运行 `VisibleRtspPipeline::processingLoop()`，从 `StreamLoader` 取解码帧并分发。

线程会通过 `utils::applyThreadRuntime()` 设置运行时属性，方便在板端定位和调度。

#### 5.2 生命周期

启动时：

1. 校验 URL、stream id 和配置。
2. 如启用推理，检查 `InferenceService`、`NpuInferenceWorker` 和模型是否可用。
3. 创建并配置 `StreamLoader`。
4. 启动 loader thread 和 processing thread。

停止时：

1. 设置停止标志。
2. 唤醒等待中的队列。
3. 等待线程退出。
4. 释放 loader、帧描述符和回调资源。

#### 5.3 时间戳处理

RTSP 解码可能出现 MPP burst：短时间吐出多帧。`processingLoop` 支持两种时间戳模式：

- `loader_pts_pacing_enable=true` 时，会用 PTS 建立到 monotonic clock 的映射；若映射后的帧时间略领先当前时间，会短暂 sleep 做平滑。
- `loader_pts_pacing_enable=false` 时，预览链路跳过 PTS sleep，优先发布最新解码帧，适合低延迟看板。
- PTS 偏差超过窗口时会重置时间锚点。
- `capture_mono_ns` 用于后续延迟统计和推理结果新旧判断。

低延迟模式仍保留有界队列和丢旧策略，不降低分辨率、输出 FPS、码率或模型规格。

### 6. 推理任务提交

当达到 `inference_interval_ms`，pipeline 会基于当前 DMA 帧提交两个固定任务：

```text
当前 DMA 帧
  -> InferenceJob(Person/COCO)
  -> InferenceJob(PPE)
```

任务中包含：

- `stream_id`：Camera1 到 Camera5 之一。
- `frame_id`：本流递增帧号。
- `capture_mono_ns`：采集/解码对应的单调时间。
- `model_handle`、`model_generation`：当前模型身份和版本。
- `task_class`：Person 或 Ppe。
- `deadline`、`expire`：调度截止时间和过期时间。
- `estimated_cost_us`：调度估计耗时。
- `InferenceFrameRef`：DMA fd、宽高、stride、像素格式、rotation 和 lease。

提交给 `NpuInferenceWorker` 后，具体是否接收、替换或丢弃由 `InferenceScheduler` 决定。

### 7. 检测结果回填

RTSP pipeline 不同步等待当前帧推理完成，而是查询 `ResultStore`：

```text
ResultStore::latest(stream_id, task_class, model_handle, generation)
```

只有完全匹配当前流、任务、模型 handle 和 generation 的结果才会被使用。结果还要满足最大年龄限制，当前逻辑中检测框复用窗口约为 700ms。

这有两个好处：

- 视频输出不被 NPU 阻塞。
- 结果不会从 camera1 串到 camera2，也不会跨模型版本复用。

### 8. 异常与恢复策略

RTSP 链路常见异常包括网络断开、服务端重启、packet 读取超时、解码失败。`StreamLoader` 会：

- 使用 FFmpeg interrupt callback 响应停止信号。
- 读失败后退出当前连接并重连。
- 使用指数退避，RTSP 侧大约从 1s 增长到 30s。
- 停止时唤醒所有等待者，避免 processing thread 卡住。

离线期间，FrameHub/Mosaic 会根据 stale 规则清空该路画面，不阻塞其他五路。

### 9. 常见问题定位

| 现象 | 优先检查 |
|---|---|
| 某路无画面 | URL、MediaMTX 是否在线、FFmpeg open 日志、codec 是否支持 |
| 延迟越来越大 | ready queue 深度、`target_ready_depth`、是否消费最新帧、RTSP TCP 缓冲 |
| 花屏或首帧出不来 | H.264 Annex-B 转换、SPS/PPS、MPP 格式支持 |
| 检测框串路 | `stream_id`、`ResultStore::latest` 参数、配置中是否禁用跨路复用 |
| 推理不更新 | 模型 ready 状态、scheduler reject 统计、`inference_interval_ms`、NPU worker 状态 |
| 频繁重连 | 网络质量、MediaMTX 日志、`stimeout`/`rw_timeout`、系统负载 |

### 10. 源码走读路线

建议按“接口先于实现、生命周期先于细节”的顺序读：

1. `include/video/input/stream_loader.h`  
   先看 `StreamLoader` 对外暴露哪些方法，重点找配置结构、启动入口、取帧接口、释放接口和统计接口。

2. `src/video/input/stream_loader.cpp`  
   再看 FFmpeg open、packet loop、MPP decoder 创建、解码回调、ready queue 管理和重连循环。

3. `include/video/input/visible_rtsp_pipeline.h`  
   看上层 pipeline 如何接入 FrameHub、InferenceScheduler、ResultStore 和统计回调。

4. `src/video/input/visible_rtsp_pipeline.cpp`  
   重点读 `start()`、`stop()`、`processingLoop()`。不要一开始陷入日志细节，先抓住“取 DMA 帧、提交视频、提交推理、查询结果”四个动作。

5. `include/inference/scheduling/inference_job.h`  
   对照 RTSP pipeline 构造 job 的字段，确认每个 job 是否带完整身份。

6. `include/video/core/frame_hub.h`  
   对照 RTSP pipeline 构造的 `DmaFrame`，理解 FrameHub 需要哪些几何、格式、lease 字段。

### 11. RTSP pipeline 状态机

可以把每一路 RTSP 理解为下面的状态机：

```text
Created
  -> Starting
  -> OpeningInput
  -> Running
      -> ReadPacket
      -> DecodePacket
      -> FrameReady
      -> ProcessFrame
  -> Reconnecting
      -> Backoff
      -> OpeningInput
  -> Stopping
  -> Stopped
```

状态解释：

- `OpeningInput`：FFmpeg 正在连接 RTSP URL，受超时和 interrupt callback 控制。
- `Running`：packet loop 和 processingLoop 都在工作。
- `FrameReady`：MPP callback 已经把 DMA frame 放入 ready queue。
- `ProcessFrame`：上层 pipeline 消费 descriptor，转成 FrameHub 帧和推理 job。
- `Reconnecting`：读包失败、超时或源端断开后进入退避重连。
- `Stopping`：设置 stop flag，唤醒等待者，退出线程。

排障时先判断当前卡在哪个状态。例如“无日志但线程还在”可能是 `OpeningInput` 超时没返回；“有 packet 没画面”可能是 `DecodePacket` 到 `FrameReady` 之间格式不支持；“有 ready 但无输出”可能是 processing thread 或 FrameHub 回调问题。

### 12. 关键配置字段深入解释

| 字段 | 所在 section | 作用 | 调大影响 | 调小影响 |
|---|---|---|---|---|
| `loader_rtsp_transport` | `video_source_external*` | RTSP 传输协议 | TCP 更稳，UDP 需另行验证 | UDP 可能低延迟但丢包风险高 |
| `pull_interval_ms` | `video_source_external*` | 拉流循环节奏参考 | 源读取压力更低 | 过小可能增加 CPU 和日志压力 |
| `inference_interval_ms` | `video_source_external*` | 本路推理采样周期 | NPU 压力降低，检测更新慢 | NPU 压力升高，可能过期/拒绝 |
| `loader_max_ready_depth` | `video_source_external*` | 解码 ready queue 上限 | 更能吸收突发，但延迟风险更大 | 更低延迟，但更容易丢帧 |
| `loader_target_ready_depth` | `video_source_external*` | 消费后保留目标深度 | 保留更多前瞻，延迟可能升 | 更激进追新 |
| `loader_pts_pacing_enable` | `video_source_external*` | 是否按 RTSP PTS sleep 平滑发布 | 输出节奏更贴近源 PTS，但可能增加等待 | 跳过 PTS 等待，预览更低延迟 |
| `loader_rtbufsize_bytes` | `video_source_external*` | FFmpeg 接收缓冲 | 抗网络突发更强 | 网络 jitter 下更易断续 |
| `loader_stimeout_us` | `video_source_external*` | 连接/读超时 | 弱网下不易误断 | 故障发现更慢 |
| `loader_max_delay_us` | `video_source_external*` | 解复用延迟上限 | 容忍乱序/抖动 | 更低延迟但更易丢包 |

这些字段必须结合实测调。不能只看“延迟更低”就盲目调小，因为 RTSP 网络抖动可能造成重连、花屏或有效 FPS 下降。

### 13. 一帧 RTSP 帧的资源生命周期

更细地看，一帧 RTSP 帧会经历：

```text
packet buffer
  -> FFmpeg AVPacket 生命周期
  -> MPP 输入 packet
  -> MPP 输出 frame buffer
  -> DMA-BUF fd
  -> DecodedHwFrameDesc
  -> FrameHub::DmaFrame
  -> RGA compose task / InferenceFrameRef
  -> 下游释放 lease
  -> MPP frame_hold 释放
```

这里有三类资源容易出问题：

- FFmpeg 资源：format context、packet、bitstream filter context。
- MPP 资源：decoder context、frame buffer、DMA fd。
- 业务资源：descriptor pool、ready queue、FrameHub slot、job lease。

检查资源释放时要关注异常路径，例如打开失败、解码器初始化失败、回调格式不支持、stop 正在发生、ready queue 满载。

### 14. 手工排障实验

这些实验不要求改源码，适合学习和现场定位：

1. 单路断流实验  
   停掉 camera3 源，观察 camera1、camera2、camera4、camera5、IMX415 是否继续输出，FrameHub 是否把 camera3 stale。

2. ready queue 积压观察  
   在高负载场景观察 loader ready depth、drop count、processing FPS。如果 depth 持续高，说明处理侧跟不上。

3. 推理降频观察  
   只调大 `inference_interval_ms`，观察 NPU worker 负载、检测框更新速度和视频 FPS 是否保持。

4. TCP/UDP A/B  
   只改 `loader_rtsp_transport`，记录花屏、重连、p95/p99 延迟、FPS 和检测稳定性。

5. ResultStore 隔离验证  
   给 camera1 和 camera2 输入明显不同画面，确认检测类别、数量和 frame_id 不互串。

### 15. 模块验收检查表

- 五路 RTSP 都能独立上线、断流、重连。
- 任一路断流不影响其他路输出。
- ready queue 有上限，满载有丢弃计数。
- MPP 输出格式不支持时有明确日志，不进入错误链路。
- 每路提交 Person 和 PPE job 时都带正确 `StreamId`。
- overlay 查询 ResultStore 时携带 stream、task、model handle、generation。
- 视频主链不等待推理完成。
- stop 时 loader 和 processing 线程都能退出。
- 没有把 camera2 到 camera5 的结果复用 camera1。

## 第二部分：笔试与面试题

### 笔试题

1. RTSP 拉流管线从网络 packet 到 `FrameHub::DmaFrame` 经过哪些阶段？  
   参考要点：FFmpeg 打开输入、读 packet、H264/H265 处理、MPP 解码、回调生成 DMA descriptor、processingLoop 封装 DmaFrame。

2. 为什么 H.264 RTSP 输入可能需要 `h264_mp4toannexb`？  
   参考要点：MPP 解码常期望 Annex-B 起始码；缺少转换可能导致 SPS/PPS 识别失败或首帧异常。

3. `loader_target_ready_depth=0` 的工程意义是什么？  
   参考要点：积压时只消费最新帧、降低排队延迟、过载时丢弃旧帧。

4. 为什么解码回调只接受线性 NV12/NV16？  
   参考要点：后续 RGA、编码、推理链路期望可直接使用的 DMA-BUF 格式；tile/压缩/10-bit 路径需要额外处理。

5. `frame_hold` 或 lease 的作用是什么？  
   参考要点：延长底层 MPP buffer 生命周期，避免 DMA-BUF 被下游使用时提前释放。

6. RTSP 管线为什么不等待当前帧推理结果？  
   参考要点：视频主链必须低延迟；推理结果异步写入 ResultStore，画面只叠加最近有效结果。

7. `ResultStore::latest` 查询为什么要包含 `stream_id` 和 `model_generation`？  
   参考要点：防止跨路、跨任务、跨模型版本复用旧结果。

8. TCP RTSP 和 UDP RTSP 在低延迟视频系统中各有什么取舍？  
   参考要点：TCP 更稳但可能队头阻塞；UDP 延迟低但可能丢包、花屏、恢复复杂。

9. 当某一路 RTSP 断流时，系统应该如何保证其他路不受影响？  
   参考要点：每路独立线程和队列；FrameHub stale 清空该路；Mosaic 使用快照/同步策略继续输出。

10. `capture_mono_ns`、`ready_mono_ns` 和 `pts_us` 分别适合用于什么场景？  
    参考要点：PTS 表示码流时间；ready 表示解码完成时间；capture monotonic 便于跨模块延迟统计和结果新旧判断。

### 相关八股题

1. RTSP、RTP、RTCP 分别负责什么？  
   参考要点：RTSP 负责会话控制；RTP 传输媒体数据；RTCP 反馈传输质量和同步信息。

2. H.264 Annex-B 和 AVCC 格式有什么区别？  
   参考要点：Annex-B 使用起始码分隔 NALU；AVCC 使用长度前缀并在 extradata 中保存 SPS/PPS。

3. SPS、PPS、IDR 帧分别有什么作用？  
   参考要点：SPS/PPS 描述解码参数；IDR 是可独立恢复的关键帧边界。

4. PTS 和 DTS 的区别是什么？  
   参考要点：PTS 是显示时间；DTS 是解码时间；存在 B 帧时二者可能不同。

5. TCP 和 UDP 用于实时视频时各有什么取舍？  
   参考要点：TCP 可靠但可能队头阻塞；UDP 延迟低但需要处理丢包、乱序和恢复。

6. FFmpeg 中 demux、decode、bitstream filter 分别做什么？  
   参考要点：demux 拆容器包；decode 解码图像；BSF 改写码流封装而不完整解码。

7. 为什么视频解码线程通常要和业务处理线程解耦？  
   参考要点：网络读包需要持续推进；业务阻塞会导致缓冲积压、重连和延迟扩大。

8. 什么是队头阻塞？  
   参考要点：前面的包/任务卡住导致后续即使就绪也不能处理，TCP 和 FIFO 队列中都常见。

9. 什么是 DMA-BUF？它解决了什么跨模块问题？  
   参考要点：Linux 跨设备共享 buffer 的 fd 机制，可让解码、RGA、编码、NPU 共享物理缓冲。

10. 为什么实时视频常采用 drop-oldest 而不是 drop-newest？  
    参考要点：最新帧最接近现场状态；保旧丢新会让端到端延迟持续增长。

### 面试题

1. 如果你发现五路 RTSP 中 camera3 延迟不断增加，你会按什么顺序排查？  
   参考要点：确认源端、网络、FFmpeg 缓冲、ready queue 深度、processing thread 是否阻塞、FrameHub 是否消费、CPU/NPU/RGA 是否过载。

2. 如何证明 camera2 没有复用 camera1 的检测结果？  
   参考要点：检查配置 `external_reuse_enable=false`，审查 `InferenceJob.stream_id`，审查 `ResultStore` key，构造不同输入验证结果隔离。

3. 如果 MPP 偶发吐出不支持的格式，你会如何处理？  
   参考要点：记录格式和源信息；拒绝进入主链；不要悄悄软件转换导致延迟失控；必要时增加受控转换路径和指标。

4. 为什么拉流线程和处理线程要拆开？  
   参考要点：网络读包/解码和业务分发解耦；处理慢时不直接阻塞 FFmpeg 读取；便于重连和退出控制。

5. 如何设计 RTSP 重连策略才能兼顾恢复速度和系统稳定性？  
   参考要点：超时中断、指数退避、保留最后状态、清理资源、统计重连次数，不阻塞主链。

6. 如果检测框明显滞后画面，你会检查哪些时间戳和阈值？  
   参考要点：推理 interval、ResultStore 结果年龄、capture time、scheduler waiting time、NPU latency、overlay 最大复用窗口。

7. 为什么实时系统中“丢旧帧”通常比“补算历史帧”更合理？  
   参考要点：用户关心当前画面；补算历史帧会放大延迟；NPU 资源有限；过期检测没有业务价值。

8. 如果用户要求把 RTSP 改成 UDP 来降低延迟，你会怎么做 A/B？  
   参考要点：一次只改传输变量；记录 p50/p95/p99、花屏、丢包、重连、FPS、码率和检测稳定性；失败立即回退。

9. `StreamLoader` 中固定 descriptor pool 相比按帧 new/delete 有什么好处？  
   参考要点：限制内存上界、减少堆碎片、稳定实时路径、便于统计占用和丢弃。

10. 你会如何给 RTSP 模块补充自动化测试？  
    参考要点：mock packet/decoder 回调、descriptor pool 满载、ready queue 丢弃、停止唤醒、ResultStore 查询参数、断流重连状态机。
