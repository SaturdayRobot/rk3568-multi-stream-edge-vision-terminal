# FrameHub、马赛克合成与输出学习文档

> 模块范围：六路帧汇聚、同步选择、2x3 马赛克合成、编码、RTSP 推流和事件录像入口。  
> 主要源码：`include/video/core/frame_hub.h`、`src/video/core/frame_hub.cpp`、`include/video/composition/mosaic_stream_pipeline.h`、`src/video/composition/mosaic_stream_pipeline.cpp`、`include/video/output/encoded_media_service.h`、`src/video/output/encoded_media_service.cpp`、`include/video/codec/mpp_encoder.h`。  
> 主要配置：`config/sensors.ini` 中 `mosaic_stream`、`stream_output`、`sync`、`record`。

## 第一部分：实现与数据流

### 1. 模块定位

输入链路负责把 RTSP 和 IMX415 变成独立 DMA 帧；推理链路负责异步产生检测结果；本模块负责把这些信息合成一个稳定的输出视频：

- 六路视频进入 `FrameHub`。
- `MosaicStreamPipeline` 按 2x3 布局选择每路最近帧。
- RGA 直接基于 DMA-BUF 合成 NV12 输出帧。
- `EncodedMediaService` 用 MPP 编码 H.264。
- 编码包进入 RTSP writer 和事件录像模块。

这个模块是“视频主链”的核心，不能被推理、网络推流或磁盘录像长时间阻塞。

### 2. 配置入口

典型配置：

```ini
[mosaic_stream]
enabled=true
width=1920
height=1080
fps=30
bitrate=12000000
input_mode=grid_2x3
stream_queue_size=4
stream_consume_latest_only=true
draw_overlay=true
rtsp_packet_queue_size=8

[sync]
enable=true
threshold_ms=25
queue_depth=4
source_stale_ms=500
```

关键点：

- 输出固定为 1920x1080@30fps。
- `layout=grid_2x3` 与六路源一一对应。
- `stream_queue_size`、`rtsp_packet_queue_size` 都是有界队列。
- `consume_latest_only=true` 表示编码侧过载时优先消费最新帧。
- `source_stale_ms=500` 表示某路超过 500ms 没有新帧时，该格子按离线/空画面处理。

### 3. 总体数据流

```text
RTSP pipelines + V4L2 pipeline
  -> FrameHub::updateDma(source, DmaFrame, Overlay)
  -> 每路 latest slot + bounded sync_queue
  -> MosaicStreamPipeline::loop()
      -> takeSynchronizedGroup(threshold)
      -> fallback snapshot()
      -> invalidate stale sources
      -> build RgaDmaComposeTask per tile
      -> build overlay plan
  -> EncodedMediaService::submitFrame(ComposedFrame)
      -> RGA composeDmaToFdNv12
      -> draw luma OSD on Y plane
      -> MPP H.264 encode
      -> EventRecorder
      -> RTSP packet queue
      -> FFmpeg RTSP writer
```

### 4. FrameHub：六路最新帧与同步队列

`FrameHub` 是输入链路和合成链路之间的共享中心。它定义固定的六路来源：

```text
ExternalRtsp1
ExternalRtsp2
ExternalRtsp3
ExternalRtsp4
ExternalRtsp5
Imx415
```

每一路都有一个 latest slot。slot 中保存：

- `FrameHub::DmaFrame`：DMA-BUF 帧。
- `FrameOverlay`：检测框、FPS、计数、延迟时间戳等。
- 递增 sequence。
- 最近更新时间。

`DmaFrame` 关键字段：

- `fd`、`buffer_size`：底层 DMA-BUF。
- `width`、`height`、`hor_stride`、`ver_stride`：真实几何。
- `pixel_format`：NV12/NV21/NV16。
- `color_space`：BT.601/BT.709 范围信息。
- `rotation`：逻辑方向。
- `lease`：保持底层 buffer 生命周期。

### 5. `updateDma`：写入与资源释放

输入管线调用 `FrameHub::updateDma()` 更新某一路。核心动作：

1. 校验来源和 DMA 帧有效性。
2. 锁定该路 slot。
3. 替换 latest frame 与 overlay。
4. 推入该路有界 `sync_queue`。
5. 超出深度时丢弃旧项。
6. 在锁外释放被替换帧的 lease。

在锁外释放很重要。底层 lease 析构可能触发 MPP/V4L2 buffer 归还，不应该在 FrameHub 锁内执行复杂释放动作。

### 6. 同步选择：`takeSynchronizedGroup`

合成线程每个输出周期都要选择一组六路帧。同步打开时，会调用：

```text
takeSynchronizedGroup(threshold_ms)
```

逻辑可以理解为：

1. 查看每一路 bounded sync_queue。
2. 找到各路接近同一时间窗口的候选帧。
3. 以最新公共时间附近为目标。
4. 如果六路时间跨度小于 `threshold_ms`，返回同步组。
5. 丢弃已经不可能参与后续同步的旧帧。

如果无法得到同步组，`MosaicStreamPipeline` 会 fallback 到 `snapshot()`，也就是直接取每路 latest slot。这样即使某一路慢或断流，整体输出也不会停。

### 7. stale 源处理

`source_stale_ms` 用来避免离线流长时间显示旧画面：

- 如果某路最新帧超过阈值，就把该路 frame 清空。
- 其他正常流继续参与合成。
- overlay 中可以显示离线或状态信息。

这体现了多路系统的独立性：一路失败不应拖垮整屏输出。

### 8. 马赛克布局与 RGA DMA 合成

当前布局是固定 2x3：

```text
+-----------+-----------+-----------+
| camera1   | camera2   | camera3   |
+-----------+-----------+-----------+
| camera4   | camera5   | IMX415    |
+-----------+-----------+-----------+
```

`MosaicStreamPipeline::composeDirectFrame()` 为每个 tile 创建 RGA DMA compose task：

- 根据 tile 尺寸和源画面宽高计算 cover/contain 裁剪。
- 根据 `rotation` 处理逻辑宽高和 raw ROI 映射。
- NV12 ROI 按偶数对齐，避免 chroma 平面错位。
- 设置源 fd、目标 rect、源 rect、像素格式、颜色空间、rotation 和 lease。

合成目标不是先创建大 BGR Mat，而是使用 RGA 直接把多个 DMA-BUF 合成到编码器输入 NV12 buffer。这样减少 CPU 拷贝和大内存临时分配。

### 9. overlay 叠加

overlay 信息来自输入管线和监控模块，包括：

- 每路 label。
- Person/PPE 检测框。
- 每路 FPS、检测数量。
- 系统状态行：CPU/NPU/RGA/DDR、丢帧、延迟等。

当前输出服务会在 RGA 合成后对 NV12 的 Y 平面绘制 luma OSD。这样相比完整 BGR 绘制更轻量，但也意味着 overlay 风格以亮度线条和文字为主。

### 10. 编码服务：`EncodedMediaService`

`EncodedMediaService` 接收 `ComposedFrame`，负责 RGA 合成、OSD、H.264 编码和输出分发。

主要组件：

- `BoundedQueue<ComposedFrame>`：合成帧队列。
- `BoundedQueue<EncodedPacket>`：RTSP packet 队列。
- `RgaPreprocessor`：DMA layer 到编码输入 NV12。
- `MppH264Encoder`：MPP H.264 编码。
- RTSP writer thread：通过 FFmpeg 输出到 RTSP URL。
- EventRecorder：消费编码包进行事件录像。

队列策略：

- frame queue 容量限制在 1 到 16。
- RTSP packet queue 容量限制在 2 到 256。
- 队列满时丢弃旧数据，保持实时性。
- `consume_latest_only` 打开时，编码线程优先取最新 composed frame。

### 11. 固定 FPS 与 PTS

编码 PTS 按配置 FPS 固定推进，而不是完全依赖输入帧到达频率：

```text
pts += 1 / output_fps
```

这样输出流对下游播放器更稳定。若某一路缺帧，则对应 tile stale，而不是让整路输出变成不规则时间轴。

### 12. RTSP 输出策略

RTSP writer 使用 FFmpeg libavformat 输出 H.264：

- format：`rtsp`
- transport：TCP
- time base：`1/90000`
- codecpar：H.264，带 SPS/PPS extradata。
- 低延迟选项：`muxdelay=0`、`flush_packets=1`、`avioflags=direct`、`tcp_nodelay`。
- 超时：`stimeout` / `rw_timeout`。

如果 RTSP packet queue 溢出，writer 会等待下一个 IDR 做 resync，避免从 P 帧中间恢复导致下游解码错误。

### 13. 事件录像入口

`record` 配置中包含：

- 预录秒数。
- 后录秒数。
- 最小事件间隔。
- 输出目录和磁盘限制。

`EncodedMediaService` 在编码后拿到 H.264 packet，可同时提供给 RTSP 和录像模块。这样录像保存的是编码后数据，不需要再走一遍完整图像处理。

### 14. 延迟统计

FrameHub 会记录多段延迟：

- T0：采集/输入时间。
- T1/T2：进入中间处理阶段。
- T3：FrameHub 被合成选择的时间。
- T4：编码提交或输出相关时间。

统计会计算：

- 输入到选择。
- 选择到编码。
- 端到端。
- p50/p95/p99 或最大值由监控模块进一步汇总。

### 15. 常见问题定位

| 现象 | 优先检查 |
|---|---|
| 合成画面缺一路 | 对应 FrameHub slot 是否 stale、输入 pipeline 是否 online、source id 是否匹配 |
| 某路画面拉伸 | tile cover/contain 策略、logical width/height、rotation 映射 |
| 颜色异常 | NV12/NV21/NV16 格式、BT.601/BT.709、limited/full range |
| 输出卡顿 | frame queue 深度、RGA 耗时、MPP 编码耗时、RTSP packet queue |
| RTSP 播放器断开 | writer 连接状态、IDR resync、网络、MediaMTX/服务端状态 |
| OSD 错位 | overlay 坐标转换、tile rect、rotation、裁剪 ROI |

### 16. 源码走读路线

建议按下面顺序读：

1. `include/video/core/frame_hub.h`  
   先看 `DmaFrame`、`FrameOverlay`、source 枚举、snapshot 和 synchronized group 接口。

2. `src/video/core/frame_hub.cpp`  
   重点看 `updateDma()`、`snapshot()`、`takeSynchronizedGroup()` 和 latency sample。

3. `include/video/composition/mosaic_stream_pipeline.h`  
   看 mosaic 配置、telemetry、回调和生命周期。

4. `src/video/composition/mosaic_stream_pipeline.cpp`  
   重点读主循环、同步选择、tile 几何、RGA task 生成、stale 处理和 overlay plan。

5. `include/video/output/encoded_media_service.h`  
   看 `ComposedFrame`、frame queue、packet queue、编码服务配置。

6. `src/video/output/encoded_media_service.cpp`  
   重点看 encoder loop、RGA direct compose、OSD、MPP encode、RTSP writer 和 recorder 分发。

### 17. FrameHub 锁与 lease 设计

FrameHub 是多生产者、单/少数消费者模型：

- 五路 RTSP processing thread 会调用 `updateDma()`。
- 一路 V4L2 processing thread 会调用 `updateDma()`。
- Mosaic worker 周期性读取 snapshot 或 synchronized group。

因此设计上要避免：

- 一个全局大锁长期持有。
- 在锁里析构复杂 lease。
- 下游慢导致输入线程卡死。

正确理解是：

```text
updateDma:
  lock source slot
  swap latest frame
  push bounded sync queue
  unlock
  release old frame lease outside lock
```

如果把 release 放在锁内，V4L2 的 `VIDIOC_QBUF` 或 MPP buffer 归还可能在锁内发生，增加锁等待和不可预测延迟。

### 18. 同步算法举例

假设六路最新时间戳如下，单位 ms：

```text
camera1 1000
camera2 1007
camera3 1015
camera4 1003
camera5 1009
IMX415  1012
```

如果 `threshold_ms=25`，最大跨度是 15ms，可以组成同步组。

如果变成：

```text
camera1 1000
camera2 1007
camera3 1015
camera4 1003
camera5 1009
IMX415  1080
```

跨度是 80ms，同步组失败。Mosaic 会 fallback 到 snapshot，同时 stale 规则会判断 IMX415 是否已经太旧或太新。这样设计保证输出不断流。

### 19. tile 几何与坐标转换

2x3 输出 1920x1080 时，每个 tile 理论大小约：

```text
tile_width  = 1920 / 3 = 640
tile_height = 1080 / 2 = 540
```

但源画面可能是 1920x1080、旋转后的 1080x1920，或其他比例。因此要处理：

- cover：填满 tile，可能裁剪源画面。
- contain：完整显示源画面，可能有黑边。
- rotation：逻辑坐标和 raw buffer 坐标不同。
- NV12 偶数对齐：裁剪区域 x/y/w/h 需要照顾 UV 平面。
- detection 坐标：源图检测框要映射到 tile 输出坐标。

最容易错的是“画面旋转了，检测框没跟着旋转”或者“裁剪后没有减掉 ROI offset”。

### 20. 编码输出线程细节

`EncodedMediaService` 可以看成三段：

```text
submitFrame
  -> frame_queue
  -> encoderLoop
      -> pop latest
      -> RGA compose to encoder input fd
      -> draw OSD
      -> MPP encode
      -> recorder
      -> rtsp_packet_queue
  -> rtspWriterLoop
      -> pop packet
      -> write packet to RTSP
```

关键隔离点：

- RTSP writer 慢时，不应直接阻塞 encoderLoop。
- encoderLoop 慢时，frame_queue 应丢旧帧保最新。
- recorder 写盘慢时，不能阻塞实时编码主路径。

### 21. IDR、SPS/PPS 与播放器恢复

H.264 输出里：

- SPS/PPS 告诉播放器码流参数。
- IDR 帧是随机访问点。
- P 帧依赖之前的参考帧。

如果 RTSP packet queue 溢出后直接从 P 帧恢复，下游播放器可能没有参考帧，出现花屏或卡住。所以 writer 需要在溢出后等待 IDR resync，并请求编码器尽快出一个 IDR。

### 22. 手工排障实验

1. 单路 stale 实验  
   停止 camera5，确认 2x3 中只有 camera5 tile stale，其他 tile 继续更新。

2. RTSP 输出阻塞实验  
   断开输出 RTSP 服务端，观察 encoder queue、packet queue、IDR resync 和视频主链是否继续。

3. overlay 坐标实验  
   使用固定测试图，检查检测框经过缩放、裁剪和旋转后是否落在目标物上。

4. RGA 压力实验  
   提高 overlay 或输入复杂度，观察 RGA load、compose latency 和 drop count。

5. 录像触发实验  
   构造事件，确认预录、后录、最大时长和磁盘上限生效。

### 23. 模块验收检查表

- 六路 source 顺序固定，tile 位置稳定。
- 每路 FrameHub slot 更新不会阻塞其他路。
- sync queue 有上限，stale 路不会拖垮输出。
- fallback snapshot 能保证输出连续。
- RGA 合成使用正确格式、stride、rotation 和 color space。
- overlay 坐标与 tile/crop/rotation 一致。
- frame queue 和 RTSP packet queue 满载有丢弃统计。
- RTSP writer 断线后能重连或清晰失败，并处理 IDR resync。
- 事件录像受容量、时间和磁盘上限约束。
- 未通过实机抓流前，不宣称实际码率、延迟和稳定性达标。

## 第二部分：笔试与面试题

### 笔试题

1. FrameHub 在系统中解决了什么问题？  
   参考要点：统一六路 latest frame、overlay、同步队列和生命周期；解耦输入与合成。

2. `FrameHub::DmaFrame` 为什么必须包含 lease？  
   参考要点：保证 DMA-BUF 底层 buffer 在 RGA/编码/推理使用完成前不被归还。

3. 同步组选择失败时为什么要 fallback 到 snapshot？  
   参考要点：不能因一路慢或缺帧阻塞整屏输出；实时输出优先。

4. `source_stale_ms` 的作用是什么？  
   参考要点：避免长时间显示旧画面；离线路清空，其他路继续输出。

5. 为什么 NV12 ROI 需要偶数对齐？  
   参考要点：NV12 chroma 子采样，奇数裁剪会导致 UV 平面错位。

6. 直接 RGA DMA 合成相比 BGR 大图合成有什么优势？  
   参考要点：减少 CPU 拷贝、减少内存带宽、避免大临时 Mat、适合实时视频。

7. `consume_latest_only` 适合解决什么问题？  
   参考要点：编码侧短时过载时跳过旧合成帧，控制端到端延迟。

8. RTSP packet queue 溢出后为什么要等待 IDR resync？  
   参考要点：P 帧依赖前序参考帧；从非 IDR 恢复可能导致解码错误。

9. 固定输出 FPS 和输入帧率不完全一致时，系统应该如何处理？  
   参考要点：输出节拍固定；各 tile 使用最新可用帧；stale 路清空；不阻塞主链。

10. overlay 与检测结果为什么要在 tile 坐标系中转换？  
    参考要点：源图坐标经过裁剪、缩放、旋转后才能准确映射到马赛克输出。

### 相关八股题

1. 双缓冲和三缓冲分别解决什么问题？  
   参考要点：双缓冲减少读写冲突；三缓冲可进一步吸收生产/消费抖动。

2. 图像缩放中的 nearest、bilinear、area 插值有什么区别？  
   参考要点：最近邻最快但锯齿明显；双线性平滑；area 适合下采样抗混叠。

3. H.264 中 I 帧、P 帧、B 帧有什么区别？  
   参考要点：I 帧独立编码；P 帧参考过去；B 帧双向参考，可能带来 DTS/PTS 重排。

4. 为什么视频推流断线恢复通常要等 IDR？  
   参考要点：非关键帧依赖历史参考帧，从中间恢复可能无法正确解码。

5. 什么是色度子采样？4:2:0 和 4:2:2 有什么差别？  
   参考要点：降低色度分辨率节省带宽；4:2:0 垂直和水平均减半，4:2:2 只水平减半。

6. 画面合成中 cover 和 contain 两种适配策略有什么取舍？  
   参考要点：cover 填满但裁剪；contain 保留完整画面但可能留边。

7. 什么是时间基 time base？为什么 RTSP/H.264 常用 90kHz？  
   参考要点：时间戳单位；90kHz 是视频 RTP 常见时钟，便于表示多种帧率。

8. 为什么 UI/OSD 绘制可能成为实时视频瓶颈？  
   参考要点：文字渲染、内存写入、cache miss 和格式转换都会占用 CPU/带宽。

9. 有界队列满时常见策略有哪些？  
   参考要点：阻塞、丢最旧、丢最新、拒绝提交、替换同类任务，选择取决于业务实时性。

10. 为什么媒体 PTS 不应直接等于每路输入帧的采集时间？  
    参考要点：多路输入存在抖动和缺帧；输出流需要稳定时间轴给播放器解码。

### 面试题

1. 如果 2x3 合成画面整体延迟升高，你会如何定位瓶颈？  
   参考要点：输入时间戳、FrameHub 队列、同步等待、RGA 耗时、编码耗时、RTSP queue、CPU/RGA/NPU 负载。

2. 如何保证某一路断流不会拖慢其他五路？  
   参考要点：每路独立 slot；同步失败 fallback；stale 清空；输出线程固定节拍。

3. 如果 IMX415 tile 旋转正确但裁剪不对，你会检查哪些函数或数据？  
   参考要点：logicalWidth/Height、logicalToRawRect、tile rect、cover/contain、ROI 偶数对齐。

4. 设计一个 FrameHub 压测，你会关注哪些指标？  
   参考要点：update 频率、锁等待、sync queue 深度、丢帧数、lease 持有数、snapshot 延迟。

5. 为什么不建议在合成线程里做阻塞式磁盘写入？  
   参考要点：视频主链会被 I/O 阻塞；帧积压；端到端延迟不可控；录像应消费编码包或异步队列。

6. 如何处理 RTSP 输出网络抖动？  
   参考要点：有界 packet queue、超时、重连、IDR resync、丢旧包、监控 queue overflow。

7. 如果 OSD 文本绘制导致 CPU 占用过高，可以有哪些优化方向？  
   参考要点：减少绘制频率、缓存字形、只画 Y 平面、限制文本数量、硬件 overlay 或更轻量绘制。

8. 如何证明 RGA 合成没有隐藏降低分辨率？  
   参考要点：检查输出配置、RGA destination geometry、编码器输入尺寸、实际码流参数和板端截图/抓包。

9. `FrameHub` 为什么要固定六路 source 顺序？  
   参考要点：布局稳定、统计维度稳定、避免动态映射导致串路、便于 ResultStore 与 UI 对齐。

10. 事件录像为什么适合放在编码包之后？  
    参考要点：避免重复编码；保存 H.264 packet 更节省 CPU 和磁盘；预录缓存可按 packet 时间组织。
