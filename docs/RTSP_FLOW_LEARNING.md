# RTSP 端到端流程学习文档

## 概述

本文档详细描述 RK3568 边缘计算终端从 **程序启动 → RTSP 拉流 → 解码 → NPU推理 → 合成 → 编码 → RTSP推流** 的完整数据流。

---

## 一、整体架构图

```
┌─────────────────────────────────────────────────────────────────────────────────┐
│                              主程序入口 main.cpp                                  │
│                         AppInitializer::initialize()                              │
└─────────────────────────────────┬───────────────────────────────────────────────┘
                                  │
                                  ▼
┌─────────────────────────────────────────────────────────────────────────────────┐
│                          VisibleRtspPipeline (×5路)                              │
│  ┌─────────────────────────────────────────────────────────────────────────────┐ │
│  │                          loader_thread_ (生产者)                             │ │
│  │  ┌──────────────┐    ┌──────────────┐    ┌──────────────┐    ┌───────────┐  │ │
│  │  │ FFmpeg       │───▶│ BSF 过滤器   │───▶│ MPP Decoder  │───▶│ 帧回调    │  │ │
│  │  │ av_read_frame│    │ (H.264转换)  │    │ (硬件解码)    │    │ onDecoded │  │ │
│  │  └──────────────┘    └──────────────┘    └──────────────┘    └─────┬─────┘  │ │
│  │                                                                    │        │ │
│  │                                         DMA-BUF FD ──────────────▶│        │ │
│  └────────────────────────────────────────────────────────────────────│────────┘ │
│  ┌─────────────────────────────────────────────────────────────────────────────┐ │
│  │                      processing_thread_ (消费者)                            │ │
│  │  ┌──────────────────┐    ┌──────────────┐    ┌──────────────────────────┐  │ │
│  │  │ waitAndGetFrame  │───▶│ RGA 转换     │───▶│ FrameHub::updateDma()    │  │ │
│  │  │ (阻塞取帧)        │    │ (NV12→BGR)  │    │ (写入帧枢纽)              │  │ │
│  │  └──────────────────┘    └──────────────┘    └──────────┬───────────────┘  │ │
│  │                                                           │                  │ │
│  │                      推理任务提交 ─────────────────────▶ InferenceScheduler │ │
│  └─────────────────────────────────────────────────────────────────────────────┘ │
└─────────────────────────────────┬───────────────────────────────────────────────┘
                                  │
                                  ▼
┌─────────────────────────────────────────────────────────────────────────────────┐
│                                FrameHub (帧枢纽)                                  │
│  ┌──────────────┬──────────────┬──────────────┬──────────────┬──────────────┐   │
│  │ Slot[0]      │ Slot[1]      │ Slot[2]      │ Slot[3]      │ Slot[4]      │   │
│  │ ExternalRtsp1│ ExternalRtsp2│ ExternalRtsp3│ ExternalRtsp4│ ExternalRtsp5│   │
│  │ + DMA帧      │ + DMA帧      │ + DMA帧      │ + DMA帧      │ + DMA帧      │   │
│  │ + 检测结果   │ + 检测结果   │ + 检测结果   │ + 检测结果   │ + 检测结果   │   │
│  │ + 同步队列   │ + 同步队列   │ + 同步队列   │ + 同步队列   │ + 同步队列   │   │
│  └──────────────┴──────────────┴──────────────┴──────────────┴──────────────┘   │
└─────────────────────────────────┬───────────────────────────────────────────────┘
                                  │
                                  ▼
┌─────────────────────────────────────────────────────────────────────────────────┐
│                        MosaicStreamPipeline (马赛克合成)                          │
│  ┌─────────────────────────────────────────────────────────────────────────────┐ │
│  │                           worker_thread_                                     │ │
│  │  ┌──────────────────┐    ┌──────────────────┐    ┌──────────────────────┐   │ │
│  │  │ FrameHub::       │───▶│ RGA DMA合成      │───▶│ ComposedFrame        │   │ │
│  │  │ snapshot()       │    │ (六路→画布)      │    │ submitFrame()        │   │ │
│  │  └──────────────────┘    └──────────────────┘    └──────────┬───────────┘   │ │
│  └────────────────────────────────────────────────────────────│───────────────┘ │
└─────────────────────────────────┬─────────────────────────────┼─────────────────┘
                                  │                             │
                                  ▼                             ▼
┌─────────────────────────────────────────────────────────────────────────────────┐
│                         EncodedMediaService (编码推流)                            │
│  ┌─────────────────────────────────────────────────────────────────────────────┐ │
│  │  encoder_thread_                     │  rtsp_thread_                         │ │
│  │  ┌──────────────────┐                │  ┌──────────────────┐                │ │
│  │  │ RGA DMA合成      │──▶ MPP H.264 ──▶│  │ RtspPacketWriter │──▶ MediaMTX   │ │
│  │  │ (DMA→编码器NV12) │    Encoder      │  │ (FFmpeg写RTSP)   │                │ │
│  │  └──────────────────┘                │  └──────────────────┘                │ │
│  └─────────────────────────────────────────────────────────────────────────────┘ │
└─────────────────────────────────────────────────────────────────────────────────┘
```

---

## 二、程序启动流程

### 2.1 main() 入口

**文件**: [src/main.cpp](src/main.cpp)

```cpp
int main() {
    std::signal(SIGPIPE, SIG_IGN);  // 忽略 SIGPIPE 信号
    
    AppContext context;                          // 创建应用上下文
    if (!AppInitializer::initialize(context)) {  // 初始化所有组件
        return 1;
    }
    return app::runRuntimeMonitor(context);      // 运行主监控循环
}
```

### 2.2 AppInitializer 初始化

**文件**: [src/app/app_initializer.cpp](src/app/app_initializer.cpp)

初始化顺序：
1. 加载 sensors.ini 配置文件
2. 创建 FrameHub 单例
3. 创建 InferenceService (NPU推理服务)
4. 创建 InferenceScheduler (推理调度器)
5. 创建 ResultStore (结果存储)
6. 创建各路 VisibleRtspPipeline
7. 创建 MosaicStreamPipeline
8. 创建 EncodedMediaService

---

## 三、RTSP 拉流流程

### 3.1 StreamLoader 核心类

**文件**: [include/video/input/stream_loader.h](include/video/input/stream_loader.h)

#### 3.1.1 open() - 打开视频流

**文件**: [src/video/input/stream_loader.cpp:418-587](src/video/input/stream_loader.cpp#L418-L587)

```cpp
int StreamLoader::open() {
    // 1. 分配 FFmpeg 格式上下文
    fmtCtx = avformat_alloc_context();
    fmtCtx->interrupt_callback.callback = streamLoaderInterrupt;  // 中断回调
    
    // 2. 配置网络选项（低延迟优化）
    av_dict_set(&options, "rtsp_transport", "tcp", 0);           // TCP传输
    av_dict_set(&options, "fflags", "nobuffer", 0);              // 无缓冲
    av_dict_set(&options, "flags", "low_delay", 0);              // 低延迟模式
    av_dict_set(&options, "reconnect", "1", 0);                  // 自动重连
    
    // 3. 打开输入流 (RTSP握手)
    avformat_open_input(&fmtCtx, stream_url, NULL, &options);
    
    // 4. 探测流信息 (解析SPS/PPS)
    avformat_find_stream_info(fmtCtx, NULL);
    
    // 5. 定位视频流
    videoStreamIndex = 找到第一个 AVMEDIA_TYPE_VIDEO 流
    
    // 6. 初始化 MPP 硬件解码器
    decoder.Init(264/265, fps, this, stream_loader_id);  // 传入 this 作为回调 userdata
    
    // 7. H.264 需要 BSF 过滤器 (MP4→AnnexB 转换)
    if (codec == AV_CODEC_ID_H264) {
        bsf = av_bsf_get_by_name("h264_mp4toannexb");
        av_bsf_alloc(bsf, &bsf_ctx);
        avcodec_parameters_copy(bsf_ctx->par_in, codecpar);
        av_bsf_init(bsf_ctx);
        isnotAnnexB = true;
    }
    
    // 8. 绑定解码回调
    decoder.SetCallback(mpp_decoder_frame_callback);
    
    return 0;
}
```

#### 3.1.2 operator() - 拉流主循环

**文件**: [src/video/input/stream_loader.cpp:605-663](src/video/input/stream_loader.cpp#L605-L663)

```cpp
void StreamLoader::operator()() {
    while (!stopFlag) {
        if (!fmtCtx) {
            if (open() != 0) {
                // 指数退避重连: 1s→2s→4s→8s→30s(上限)
                waitInterruptibly(backoff_ms);
                backoff_ms = std::min(backoff_ms * 2, 30000);
                continue;
            }
        }
        
        if (!read_frame()) {
            status = -1;  // 触发重连
        }
    }
    desc_cv_.notify_all();  // 唤醒所有等待者
}
```

#### 3.1.3 read_frame() - 读取并解码一帧

**文件**: [src/video/input/stream_loader.cpp:318-369](src/video/input/stream_loader.cpp#L318-L369)

```cpp
bool StreamLoader::read_frame() {
    do {
        // 1. 从网络读取码流包
        int x = av_read_frame(fmtCtx, temp_pkt);
        if (x < 0) {
            status = x;  // 读取失败，触发重连
            continue;
        }
        
        // 2. 只处理视频流
        if (temp_pkt->stream_index != videoStreamIndex) {
            av_packet_unref(temp_pkt);
            continue;
        }
        
        // 3. H.264 需要 BSF 格式转换
        if (isnotAnnexB) {
            av_bsf_send_packet(bsf_ctx, temp_pkt);
            av_bsf_receive_packet(bsf_ctx, temp_pkt);
        }
        
        // 4. 提交给 MPP 硬件解码器 (异步)
        decoder.Decode(temp_pkt->data, temp_pkt->size, 0, pts_us);
        
        av_packet_unref(temp_pkt);
        return true;
    } while (retry_times < 10);
    return false;
}
```

### 3.2 线程模型

```
┌─────────────────────────────────────────────────────────────┐
│                    VisibleRtspPipeline                       │
│                                                             │
│  loader_thread_                    processing_thread_       │
│  ┌─────────────────┐              ┌─────────────────┐       │
│  │ StreamLoader::  │   DMA-BUF    │ processingLoop()│       │
│  │ operator()      │─────────────▶│                 │       │
│  │                 │   FD队列      │                 │       │
│  │  av_read_frame  │              │ waitAndGetFrame │       │
│  │       ↓         │              │       ↓         │       │
│  │  MPP Decode     │              │  RGA 转换       │       │
│  │       ↓         │              │       ↓         │       │
│  │  mpp_decoder_   │              │  推理提交       │       │
│  │  frame_callback │              │       ↓         │       │
│  │       ↓         │              │  FrameHub       │       │
│  │  onDecodedFrame │              │  updateDma()    │       │
│  └─────────────────┘              └─────────────────┘       │
└─────────────────────────────────────────────────────────────┘
```

---

## 四、MPP 硬件解码流程

### 4.1 解码器初始化

**文件**: [include/video/codec/mpp_decoder.h](include/video/codec/mpp_decoder.h)

```cpp
// MPP 解码器初始化
int MppDecoder::Init(int codec_type, int fps, void* userdata, int id) {
    // 1. 创建 MPP 解码器
    mpp_decoder_create(&ctx);
    
    // 2. 配置解码参数 (H.264/H.265)
    MppParam param;
    param.type = MPP_VIDEO_CodingAVC;  // 或 MPP_VIDEO_CodingHEVC
    mpp_decoder_init(ctx, param);
    
    // 3. 设置帧回调
    decoder.SetCallback(callback);  // mpp_decoder_frame_callback
    
    // 4. 创建解码缓冲区组
    mpp_buffer_group_get(&group, MPP_BUFFER_TYPE_DRM);  // DMA-BUF 模式
    
    return 1;
}
```

### 4.2 解码回调 - 零拷贝 DMA-BUF 传递

**文件**: [src/video/input/stream_loader.cpp:45-98](src/video/input/stream_loader.cpp#L45-L98)

```cpp
void mpp_decoder_frame_callback(void* buffer, int width_stride,
                                int height_stride, int width, int height,
                                int format, int fd, void* data,
                                size_t buffer_size, int64_t pts_us,
                                int id, const std::shared_ptr<void>& frame_hold_token) {
    StreamLoader* loader = static_cast<StreamLoader*>(buffer);
    
    // 格式校验: 只接受线性 NV12/NV16
    const int base_format = format & MPP_FRAME_FMT_MASK;
    if (!linear || !supported) return;  // 丢弃不支持的格式
    
    // 构建硬件帧描述符 (零拷贝: 仅透传 FD)
    DecodedHwFrameDesc hw_desc;
    hw_desc.dma_fd = fd;                // DMA-BUF 文件描述符
    hw_desc.width = width;
    hw_desc.height = height;
    hw_desc.pts_us = pts_us;
    hw_desc.frame_hold = frame_hold_token;  // 生命周期令牌
    
    // 入队
    loader->onDecodedFrame(hw_desc);
}
```

### 4.3 生产者-消费者模型

**文件**: [src/video/input/stream_loader.cpp:104-177](src/video/input/stream_loader.cpp#L104-L177)

```cpp
// 生产者: onDecodedFrame (在 MPP 回调线程中调用)
void StreamLoader::onDecodedFrame(const DecodedHwFrameDesc& hw_desc) {
    std::lock_guard<std::mutex> lock(desc_mutex_);
    
    // 提交到固定描述符池
    bool accepted = descriptor_pool_.submit(hw_desc, max_ready_depth_, retired);
    
    if (accepted) {
        desc_cv_.notify_one();  // 通知消费者
    }
}

// 消费者: waitAndGetDecodedFrame (在 processing_thread_ 中调用)
bool StreamLoader::waitAndGetDecodedFrame(uint64_t& out_desc_id,
                                          DecodedHwFrameDesc& out_hw_desc,
                                          std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(desc_mutex_);
    
    // 阻塞等待新帧
    desc_cv_.wait_for(lock, timeout, [this]() {
        return descriptor_pool_.readySize() > 0 || stopFlag.load();
    });
    
    if (descriptor_pool_.readySize() == 0) return false;
    
    // 取出一帧
    descriptor_pool_.takeNext(target_ready_depth_, id, desc, retired, count);
    
    return true;
}
```

---

## 五、NPU 推理流程

### 5.1 推理任务提交

**文件**: [src/video/input/visible_rtsp_pipeline.cpp:448-556](src/video/input/visible_rtsp_pipeline.cpp#L448-L556)

```cpp
// 在 processingLoop 中按间隔提交推理任务
void VisibleRtspPipeline::processingLoop() {
    // ...
    if (config_.inference.enable && 
        (now - last_submit > config_.inference.interval_ms)) {
        
        // 构建推理任务
        InferenceJob job;
        job.stream_id = stream_id_;
        job.frame_id = frame_id;
        job.capture_mono_ns = capture_mono_ns;
        job.model_handle = coco_handle;
        job.task_class = InferenceTaskClass::Person;
        job.deadline_ns = capture_mono_ns + 150000000LL;  // 150ms 截止期
        
        // 传递 DMA 帧信息 (零拷贝)
        job.frame.dma_fd = hw_desc.dma_fd;
        job.frame.width = hw_desc.width;
        job.frame.height = hw_desc.height;
        job.frame.lease = hw_desc.frame_hold;  // 持有 DMA 缓冲
        
        // 提交到调度器
        scheduler_->submit(std::move(job), capture_mono_ns);
    }
}
```

### 5.2 推理调度器

**文件**: [include/inference/scheduling/inference_scheduler.h](include/inference/scheduling/inference_scheduler.h)

```cpp
class InferenceScheduler {
    // 1. 接收推理任务
    SchedulerSubmitStatus submit(InferenceJob job, int64_t submit_time);
    
    // 2. 调度优化: 合并同帧的 Person + PPE 任务
    // 3. 按截止期排序，优先处理紧急任务
    // 4. 提交到 NPU Worker 执行
};
```

### 5.3 结果获取

**文件**: [src/video/input/visible_rtsp_pipeline.cpp:573-612](src/video/input/visible_rtsp_pipeline.cpp#L573-L612)

```cpp
// 从 ResultStore 获取推理结果
if (result_store_ && inference_service_) {
    auto record_opt = result_store_->latest(
        stream_id_, task_class, handle, generation);
    
    if (record_opt.has_value()) {
        const auto& rec = record_opt.value();
        // 检查结果是否新鲜 (< 700ms)
        if (capture_mono_ns - rec.capture_mono_ns <= kMaxReuseDetectionMs) {
            overlay.detections[slot] = rec.detections;
        }
    }
}
```

---

## 六、马赛克合成流程

### 6.1 MosaicStreamPipeline 合成循环

**文件**: [src/video/composition/mosaic_stream_pipeline.cpp:478-527](src/video/composition/mosaic_stream_pipeline.cpp#L478-L527)

```cpp
void MosaicStreamPipeline::loop() {
    while (running_) {
        // 帧率控制: 30fps = 每33.3ms输出一帧
        auto next_emit = current_time + frame_period;
        std::this_thread::sleep_until(next_emit);
        
        // 合成马赛克帧 (DMA 模式)
        ComposedFrame composed;
        if (composeDirectFrame(composed)) {
            // 提交到编码服务
            media_service_->submitFrame(std::move(composed));
        }
    }
}
```

### 6.2 composeDirectFrame - DMA 直接合成

**文件**: [src/video/composition/mosaic_stream_pipeline.cpp:529-690](src/video/composition/mosaic_stream_pipeline.cpp#L529-L690)

```cpp
bool MosaicStreamPipeline::composeDirectFrame(ComposedFrame& output) {
    // 1. 从 FrameHub 获取同步帧组
    FrameHub::SnapshotArray snapshot{};
    if (config_.sync_enabled) {
        FrameHub::SyncGroupResult group;
        if (hub_->takeSynchronizedGroup(sources, threshold_ns, group)) {
            snapshot = std::move(group.frames);  // 时间同步的帧组
        } else {
            hub_->snapshot(sources, snapshot);   // 回退到最新帧
        }
    }
    
    // 2. 为每路源构建 DMA 合成任务
    for (size_t i = 0; i < kMosaicSourceCount; ++i) {
        const auto& dma = snapshot[i].dma;
        
        // 计算几何映射 (保持宽高比)
        TileGeometry geometry = tileGeometry(
            dma.logicalWidth(), dma.logicalHeight(), tile,
            config_.preserve_aspect_ratio, config_.aspect_mode);
        
        // 构建 DMA 合成任务
        RgaDmaComposeTask task;
        task.src_fd = dma.fd;                    // DMA-BUF 文件描述符
        task.src_width = dma.width;
        task.src_height = dma.height;
        task.destination_rect = geometry.destination;
        task.lease = dma.lease;                  // 持有生命周期
        
        output.addDmaLayer(std::move(task));
    }
    
    // 3. 构建叠加层 (检测框、标签)
    overlay_plan.item_count = kMosaicSourceCount;
    for (size_t i = 0; i < kMosaicSourceCount; ++i) {
        overlay_plan.items[i] = MosaicOverlayItem{
            snapshot[i].overlay,      // 检测结果
            geometry.destination,     // 目标区域
            tile,                     // Tile区域
            detection_source          // 检测框映射
        };
    }
    
    return true;
}
```

### 6.3 RGA 硬件批量合成

**文件**: [src/video/composition/mosaic_stream_pipeline.cpp:705-799](src/video/composition/mosaic_stream_pipeline.cpp#L705-L799)

```cpp
bool MosaicStreamPipeline::rgaBatchCompose(
    const std::vector<std::tuple<cv::Mat, cv::Rect, cv::Rect>>& tasks,
    cv::Mat& canvas) {
    
    // 创建 RGA 批处理任务
    im_job_handle_t job = imbeginJob(0);
    
    // 配置目标画布
    rga_buffer_t rga_canvas{};
    rga_canvas.vir_addr = canvas.data;
    rga_canvas.width = canvas.cols;
    rga_canvas.height = canvas.rows;
    rga_canvas.format = RK_FORMAT_BGR_888;
    
    // 批量添加所有 tile 的 resize + blit 任务
    for (const auto& task : tasks) {
        rga_buffer_t rga_src{};
        rga_src.vir_addr = src.data;
        rga_src.width = src.cols;
        rga_src.height = src.rows;
        rga_src.format = RK_FORMAT_BGR_888;
        
        improcessTask(job, rga_src, rga_canvas, {},
                      source_rect, destination_rect, {}, nullptr, IM_ASYNC);
    }
    
    // 一次性提交给 RGA 硬件执行
    imendJob(job, IM_SYNC, 0, nullptr);
    
    return true;
}
```

---

## 七、H.264 编码与 RTSP 推流

### 7.1 EncodedMediaService 编码流程

**文件**: [src/video/output/encoded_media_service.cpp:240-337](src/video/output/encoded_media_service.cpp#L240-L337)

```cpp
void EncodedMediaService::encoderLoop() {
    while (running_ || !frame_queue_.empty()) {
        ComposedFrame frame;
        
        // 获取最新合成帧
        frame_queue_.popLatest(frame, std::chrono::milliseconds(200));
        
        // 1. RGA DMA 合成到编码器输入
        bool input_ready = direct_composer_.composeDmaToFdNv12(
            frame.dma_layers, frame.dma_layer_count,
            encoder_->inputFd(), config_.width, config_.height);
        
        // 2. 绘制 OSD 叠加层 (可选)
        if (input_ready && frame.luma_overlay_enabled) {
            cv::Mat luma(config_.height, config_.width, CV_8UC1,
                         encoder_->inputData(), encoder_->stride());
            frame.luma_overlay.draw(luma);
        }
        
        // 3. MPP H.264 编码
        std::vector<uint8_t> bytes;
        bool key_frame = false;
        encoder_->encode(encode_index++, bytes, key_frame);
        
        // 4. 构建编码包
        auto packet = std::make_shared<EncodedPacket>();
        packet->data = std::move(bytes);
        packet->pts_ns = last_pts_ns + default_duration;
        packet->key_frame = key_frame;
        
        // 5. 分发到录像和 RTSP
        recorder_.submitPacket(packet);           // 录像
        rtsp_queue_.push(std::move(packet));      // RTSP 推流
    }
}
```

### 7.2 RTSP 推流线程

**文件**: [src/video/output/encoded_media_service.cpp:344-405](src/video/output/encoded_media_service.cpp#L344-L405)

```cpp
void EncodedMediaService::rtspLoop() {
    RtspPacketWriter writer;  // FFmpeg RTSP 写入器
    bool waiting_for_key = true;  // 等待 IDR 关键帧
    
    while (running_ || !rtsp_queue_.empty()) {
        std::shared_ptr<EncodedPacket> packet;
        rtsp_queue_.pop(packet, std::chrono::milliseconds(200));
        
        // 等待关键帧 (重连后必须从 IDR 开始)
        if (waiting_for_key && !packet->key_frame) continue;
        
        // 尝试建立连接
        if (waiting_for_key && writer.open(config_, codec_header_)) {
            waiting_for_key = false;
        }
        if (waiting_for_key) continue;
        
        // 写入 RTSP 流
        if (!writer.write(*packet)) {
            // 写入失败，触发重连
            writer.close();
            waiting_for_key = true;
            next_reconnect = now + std::chrono::seconds(2);
        }
    }
}
```

### 7.3 RtspPacketWriter - FFmpeg RTSP 写入

**文件**: [src/video/output/encoded_media_service.cpp:19-123](src/video/output/encoded_media_service.cpp#L19-L123)

```cpp
class RtspPacketWriter {
    bool open(const EncodedMediaConfig& config, const std::vector<uint8_t>& header) {
        // 1. 分配输出格式上下文
        avformat_alloc_output_context2(&context_, nullptr, "rtsp", config.rtsp_url);
        
        // 2. 创建视频流
        AVStream* stream = avformat_new_stream(context_, nullptr);
        stream->codecpar->codec_id = AV_CODEC_ID_H264;
        stream->codecpar->width = config.width;
        stream->codecpar->height = config.height;
        
        // 3. 设置 extradata (SPS/PPS)
        stream->codecpar->extradata = header.data();
        stream->codecpar->extradata_size = header.size();
        
        // 4. 配置 RTSP 选项
        av_dict_set(&options, "rtsp_transport", "tcp", 0);
        av_dict_set(&options, "muxdelay", "0", 0);
        
        // 5. 打开输出并写入头部
        avio_open2(&context_->pb, config.rtsp_url, AVIO_FLAG_WRITE, nullptr, &options);
        avformat_write_header(context_, &options);
        
        return true;
    }
    
    bool write(const EncodedPacket& packet) {
        AVPacket output{};
        output.data = packet.data.data();
        output.size = packet.size;
        output.pts = av_rescale_q(packet.pts_ns, ns_base, stream_base);
        output.dts = av_rescale_q(packet.dts_ns, ns_base, stream_base);
        if (packet.key_frame) output.flags |= AV_PKT_FLAG_KEY;
        
        return av_interleaved_write_frame(context_, &output) >= 0;
    }
};
```

---

## 八、FrameHub 帧枢纽

**文件**: [include/video/core/frame_hub.h](include/video/core/frame_hub.h)

### 8.1 核心数据结构

```cpp
class FrameHub {
    // 每路视频源一个 Slot，独立锁
    struct Slot {
        mutable std::mutex              mtx;
        mutable std::condition_variable cv;
        std::shared_ptr<cv::Mat>        frame;
        DmaFrame                        dma;           // DMA 帧
        FrameOverlay                    overlay;       // 检测结果+元数据
        FixedRingBuffer<FrameSnapshot>  sync_queue;    // 同步队列
    };
    
    std::array<Slot, 6> slots_;  // 5路RTSP + 1路IMX415
};
```

### 8.2 写入帧数据

```cpp
// 从 VisibleRtspPipeline processingLoop 调用
void FrameHub::updateDma(FrameSource source, DmaFrame frame,
                         std::chrono::system_clock::time_point timestamp,
                         int64_t capture_mono_ns,
                         FrameOverlay overlay) {
    std::lock_guard<std::mutex> lock(slots_[source].mtx);
    
    slots_[source].dma = std::move(frame);
    slots_[source].timestamp = timestamp;
    slots_[source].capture_mono_ns = capture_mono_ns;
    slots_[source].overlay = std::move(overlay);
    slots_[source].seq++;
    
    // 入同步队列
    slots_[source].sync_queue.push(FrameSnapshot{...});
    
    slots_[source].cv.notify_all();  // 唤醒等待者
}
```

### 8.3 读取帧快照

```cpp
// MosaicStreamPipeline 调用
void FrameHub::snapshot(const SourceArray& sources, SnapshotArray& out) const {
    for (size_t i = 0; i < sources.size(); ++i) {
        const auto& slot = slots_[sources[i]];
        std::lock_guard<std::mutex> lock(slot.mtx);
        
        out[i].frame = slot.frame;
        out[i].dma = slot.dma;
        out[i].timestamp = slot.timestamp;
        out[i].capture_mono_ns = slot.capture_mono_ns;
        out[i].overlay = slot.overlay;
    }
}
```

---

## 九、关键设计要点

### 9.1 零拷贝 DMA-BUF 传递

```
传统方式: 网络→FFmpeg→CPU拷贝→GPU→NPU→CPU拷贝→编码器→网络
              ↓         ↓           ↓         ↓
本系统:    网络→FFmpeg→MPP解码→DMA-BUF FD──────▶RGA→NPU→编码器→网络
                                        ↓
                                   同一块 DMA 内存，文件描述符传递
```

### 9.2 生产者-消费者模式

- **生产者**: `loader_thread_` 中的 MPP 解码回调
- **消费者**: `processing_thread_` 中的 `waitAndGetDecodedFrame`
- **队列**: 固定槽位池 (16个槽)，避免动态内存分配

### 9.3 时间同步机制

- `FrameHub::sync_queue` 保留最近 N 帧历史
- `takeSynchronizedGroup()` 查找时间差在阈值内的帧组
- 同步失败时回退到各路最新帧

### 9.4 帧率控制

- **拉流端**: 按配置间隔 `pull_interval_ms` 取帧
- **合成端**: 绝对时间锚点调度，30fps = 每33.3ms输出
- **编码端**: 恒定帧率输出，PTS 按固定间隔递增

---

## 十、函数调用链总结

### 10.1 RTSP 拉流→解码完整链

```
main()
  └─ AppInitializer::initialize()
       └─ 创建 VisibleRtspPipeline
            └─ start()
                 ├─ loader_thread_ = thread([this] { (*loader_)(); })
                 │    └─ StreamLoader::operator()
                 │         ├─ open()
                 │         │    ├─ avformat_open_input()
                 │         │    ├─ avformat_find_stream_info()
                 │         │    └─ decoder.Init()
                 │         │
                 │         └─ read_frame()  [循环]
                 │              ├─ av_read_frame()
                 │              ├─ av_bsf_* (H.264)
                 │              └─ decoder.Decode()
                 │                   └─ mpp_decoder_frame_callback()
                 │                        └─ onDecodedFrame()
                 │                             └─ desc_pool_.submit()
                 │                                  └─ desc_cv_.notify_one()
                 │
                 └─ processing_thread_ = thread([this] { processingLoop(); })
                      └─ processingLoop()  [循环]
                           ├─ waitAndGetDecodedFrame()
                           │    └─ desc_cv_.wait_for()
                           ├─ 推理任务提交 → scheduler_->submit()
                           ├─ FrameHub::updateDma()
                           └─ frame_callback_(dma_frame, ...)
```

### 10.2 合成→编码→推流完整链

```
MosaicStreamPipeline::loop()  [循环 @30fps]
  ├─ takeSynchronizedGroup() / snapshot()
  │    └─ FrameHub::snapshot()
  │         └─ 读取各 Slot 的 DMA 帧
  │
  ├─ composeDirectFrame()
  │    ├─ tileGeometry()  [计算布局]
  │    ├─ 构建 RgaDmaComposeTask[]
  │    └─ 构建 MosaicLumaOverlayPlan
  │
  └─ media_service_->submitFrame(composed)
       └─ frame_queue_.push(composed)
            │
            ▼
EncodedMediaService::encoderLoop()  [独立线程]
  ├─ frame_queue_.popLatest()
  ├─ RGA composeDmaToFdNv12()  [DMA→编码器NV12]
  ├─ encoder_->encode()
  │    └─ MPP H.264 硬件编码
  ├─ recorder_.submitPacket()  [录像]
  └─ rtsp_queue_.push(packet)  [RTSP]
       │
       ▼
EncodedMediaService::rtspLoop()  [独立线程]
  ├─ rtsp_queue_.pop()
  ├─ RtspPacketWriter::write()
  │    └─ av_interleaved_write_frame()
  └─ [MediaMTX/RTSP服务器] → 客户端
```

---

## 十一、配置参数说明

### 11.1 sensors.ini 关键配置

```ini
[visible_rtsp]
enable = true
url = rtsp://192.168.137.1:8554/camera1
pull_interval_ms = 10
loader_max_ready_depth = 4
loader_rtbufsize_bytes = 1048576
loader_stimeout_us = 2000000
loader_rtsp_transport = tcp
inference_enable = true
inference_interval_ms = 0  ; 0=每帧推理

[mosaic_stream]
enable = true
width = 1280
height = 720
fps = 30
bitrate = 2000000
enable_rtsp = true
url = rtsp://192.168.137.1:8554/result

[stream_output]
url = rtsp://192.168.137.1:8554/result
```

### 11.2 性能调优参数

| 参数 | 默认值 | 说明 |
|------|--------|------|
| `loader_max_ready_depth` | 4 | 解码就绪队列深度，越大延迟越高 |
| `loader_target_ready_depth` | 1 | 消费后保留帧数 |
| `pull_interval_ms` | 10 | 拉流取帧间隔 |
| `inference_interval_ms` | 0 | 推理间隔，0=每帧推理 |
| `sync_threshold_ms` | 15 | 帧同步阈值 |
| `frame_queue_size` | 2 | 编码帧队列深度 |

---

## 十二、调试与监控

### 12.1 关键日志标签

```
[StreamLoader]        - 拉流状态、重连
[VisRtspPipeline]     - 管线启停、帧处理
[FrameSync]           - 帧同步统计
[EncodedMedia]        - 编码状态
[RtspOutput]          - RTSP 推流状态
[MosaicPipeline]      - 马赛克合成
```

### 12.2 性能指标

```bash
# 查看帧率统计
cat /tmp/rk3568_app_metrics.json

# 关键指标:
# - rtsp_fps: 拉流帧率
# - encoded_fps: 编码帧率
# - sent_fps: 推流帧率
# - last_frame_age_ms: 端到端延迟
# - queue_depth: 队列深度
# - drops: 丢帧数
```

### 12.3 延迟拆解 (LAT-001~LAT-005)

| 阶段 | 时间戳 | 说明 |
|------|--------|------|
| T0 | t0_capture_mono_ns | 源端采集时间 |
| T1 | t1_source_enc_mono_ns | 源端H.264编码完成 |
| T2 | t2_mpp_dec_mono_ns | RK3568 MPP解码完成 |
| T3 | t3_framehub_select_mono_ns | FrameHub选帧合成 |
| T4 | t4_mpp_enc_mono_ns | 输出编码完成 |

---

## 总结

本系统采用 **模块化流水线架构**：

1. **拉流层**: FFmpeg + MPP 硬件解码，零拷贝 DMA-BUF 输出
2. **推理层**: 独立调度器，按截止期调度，异步执行不阻塞主流程
3. **合成层**: RGA 硬件批量 resize + blit，支持时间同步
4. **编码层**: MPP H.264 硬件编码 + FFmpeg RTSP 推流
5. **数据交换**: FrameHub 帧枢纽，解耦各模块，支持多路并发

核心设计理念: **硬件加速最大化、内存拷贝最小化、延迟可控化**
