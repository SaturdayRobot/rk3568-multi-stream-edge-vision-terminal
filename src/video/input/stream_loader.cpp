/**
 * @file stream_loader.cpp
 * @brief 视频流加载与管理模块实现
 *
 * 该文件实现了StreamLoader类的核心功能，
 * 包括视频流的打开、读取、解码、帧回调处理以及流的管理。
 *
 * 数据流向：
 *   网络/文件 → FFmpeg(av_read_frame) → BSF(H.264格式转换) → MPP Decoder(硬解)
 *   → mpp_decoder_frame_callback(零拷贝DMA-BUF) → onDecodedFrame(入队)
 *   → waitAndGetDecodedFrame(出队) → RGA/NPU(后续处理)
 */

#include "video/input/stream_loader.h"

#include <algorithm>
#include <cmath>
#include <iostream>

namespace {
// FFmpeg 中断回调：stopFlag 为 true 时返回 1，中断所有 FFmpeg 阻塞操作
int streamLoaderInterrupt(void* opaque) {
    auto* loader = static_cast<StreamLoader*>(opaque);
    return loader && loader->stopFlag.load(std::memory_order_relaxed) ? 1 : 0;
}
}

// ============================================================================
// MPP 解码回调 — C风格回调，桥接MPP SDK与StreamLoader
// ============================================================================

/**
 * @brief MPP解码器帧回调函数
 *
 * MPP解码器每完成一帧NV12硬件解码即回调此函数。
 *
 * 关键设计 — 全链路零拷贝：
 * - 仅透传DMA-BUF FD与帧生命周期令牌(frame_hold_token)
 * - 不做像素格式转换或内存拷贝
 * - BGR物化延迟到下游按需执行（通常由RGA硬件完成）
 *
 * 格式安全校验：
 * - 仅接受线性NV12 (YUV420SP) 格式
 * - AFBC压缩/tile排布/10-bit色深等变体会导致偏色或驱动错误，直接丢弃
 */
void mpp_decoder_frame_callback(void *buffer,
                                int width_stride,
                                int height_stride,
                                int width,
                                int height,
                                int format,
                                int fd,
                                void *data,
                                size_t buffer_size,
                                int64_t pts_us,
                                int id,
                                const std::shared_ptr<void>& frame_hold_token)
{
    StreamLoader* loader = reinterpret_cast<StreamLoader*>(buffer);
    if (!loader) return;

    (void)data;
    (void)id;

    // RK3568 对 4:2:2 H.264 源会原生输出 NV16(0x2)，RGA 可直接转换为
    // 最终画布的 NV12。仅拒绝压缩/tile/10-bit 及未知格式。
    const int base_format = format & MPP_FRAME_FMT_MASK;
    const bool linear = (format & (MPP_FRAME_FBC_MASK | MPP_FRAME_TILE_FLAG)) == 0;
    const bool supported = base_format == MPP_FMT_YUV420SP ||
                           base_format == MPP_FMT_YUV422SP;
    if (!linear || !supported) {
        std::cerr << "[stream_loader] unsupported MPP frame format=0x"
                  << std::hex << format << std::dec << ", drop frame" << std::endl;
        return;
    }

    // 帧参数有效性校验
    if (fd < 0 || width <= 0 || height <= 0 ||
        width_stride < width || height_stride < height || buffer_size == 0) {
        std::cerr << "[stream_loader] invalid dma fd from MPP, drop frame" << std::endl;
        return;
    }

    // 构建硬件帧描述符（零拷贝：仅透传FD与生命周期令牌）
    StreamLoader::DecodedHwFrameDesc hw_desc;
    hw_desc.dma_fd = fd;
    hw_desc.width = width;
    hw_desc.height = height;
    hw_desc.width_stride = width_stride;
    hw_desc.height_stride = height_stride;
    hw_desc.format = base_format;
    hw_desc.buffer_size = buffer_size;
    hw_desc.pts_us = pts_us;
    hw_desc.ready_mono_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    hw_desc.frame_hold = frame_hold_token;

    loader->onDecodedFrame(hw_desc);
}

// ============================================================================
// 帧消费者接口 — waitAndGetDecodedFrame / releaseDecodedFrame
// ============================================================================

bool StreamLoader::waitAndGetDecodedFrame(uint64_t& out_desc_id,
                                          DecodedHwFrameDesc& out_hw_desc,
                                          std::chrono::milliseconds timeout)
{
    // MPP holder 的最后一个引用可能进入阻塞回收路径，必须在 desc_mutex_ 解锁后析构。
    std::array<DecodedHwFrameDesc, kDescriptorPoolCapacity> retired{};
    size_t retired_count = 0;
    DecodedHwFrameDesc acquired;
    uint64_t acquired_id = 0;
    std::unique_lock<std::mutex> lock(desc_mutex_);

    // 消费者阻塞点：condition_variable::wait_for 等待生产者通知
    // 唤醒条件：(1) 固定池存在 ready 帧  (2) stopFlag → 流停止
    if (!desc_cv_.wait_for(lock, timeout, [this]() {
            return descriptor_pool_.readySize() > 0 || stopFlag.load();
        })) {
        return false; // 超时
    }

    if (descriptor_pool_.readySize() == 0) {
        return false; // stopFlag 触发的唤醒，无帧可消费
    }

    if (!descriptor_pool_.takeNext(
            target_ready_depth_, acquired_id, acquired,
            retired, retired_count)) {
        updateDescriptorStatsLocked();
        lock.unlock();
        return false;
    }
    if (!acquired.valid()) {
        DecodedHwFrameDesc invalid;
        descriptor_pool_.release(acquired_id, invalid);
        if (retired_count < retired.size()) {
            retired[retired_count++] = std::move(invalid);
        }
        updateDescriptorStatsLocked();
        lock.unlock();
        return false;
    }
    updateDescriptorStatsLocked();
    lock.unlock();
    out_desc_id = acquired_id;
    out_hw_desc = std::move(acquired);
    return true;
}

void StreamLoader::releaseDecodedFrame(uint64_t desc_id)
{
    if (desc_id == 0) return;

    // 最后一个 frame_hold 析构时可能进入 MPP 回收路径，不能在 desc_mutex_
    // 内执行。先移出 holder 并擦除映射，解锁后再让局部引用析构。
    DecodedHwFrameDesc retired;
    {
        std::lock_guard<std::mutex> lock(desc_mutex_);
        descriptor_pool_.release(desc_id, retired);
        updateDescriptorStatsLocked();
    }
}

// ============================================================================
// 帧生产者接口 — onDecodedFrame（回调→入队核心逻辑）
// ============================================================================
void StreamLoader::onDecodedFrame(const DecodedHwFrameDesc& hw_desc)
{
    if (!hw_desc.valid()) return;

    DecodedHwFrameDesc retired;
    bool accepted = false;
    {
        std::lock_guard<std::mutex> lock(desc_mutex_);
        accepted = descriptor_pool_.submit(
            hw_desc, max_ready_depth_, retired);
        updateDescriptorStatsLocked();
    }
    if (accepted) desc_cv_.notify_one();
}

// ============================================================================
// 运行时配置与统计
// ============================================================================
void StreamLoader::configureRuntime(const RuntimeOptions& options) {
    std::lock_guard<std::mutex> lock(desc_mutex_);  // 线程安全配置更新
    max_ready_depth_ = std::clamp(
        options.max_ready_depth, size_t{1}, kDescriptorPoolCapacity);  // 限制最大队列深度
    target_ready_depth_ = std::min(options.target_ready_depth, max_ready_depth_ - 1);  // 目标深度不超过上限
    rtbufsize_bytes_ = std::max(1024, options.rtbufsize_bytes);  // FFmpeg 读缓冲区大小
    stimeout_us_ = std::max(100000, options.stimeout_us);  // socket 超时时间（微秒）
    max_delay_us_ = std::max(0, options.max_delay_us);  // 最大媒体延迟（微秒）
    rtsp_transport_ = options.rtsp_transport.empty() ? "tcp" : options.rtsp_transport;  // 默认 TCP 传输
    updateDescriptorStatsLocked();
}

void StreamLoader::updateDescriptorStatsLocked() {
    stats_.ready_queue.set_capacity(max_ready_depth_);
    stats_.ready_queue.set_depth(descriptor_pool_.readySize());
    stats_.ready_queue.set_exhausted_count(descriptor_pool_.readyDrops());
    stats_.descriptor_pool.set_capacity(kDescriptorPoolCapacity);
    stats_.descriptor_pool.set_in_use(descriptor_pool_.inUse());
    stats_.descriptor_pool.set_high_watermark(
        descriptor_pool_.highWatermark());
    stats_.descriptor_pool.set_exhausted_count(
        descriptor_pool_.exhaustedTotal());
    stats_.dropped_latency.set(descriptor_pool_.latencyDrops());
}

monitoring::StreamLoaderStatsSnapshot StreamLoader::getStats() const {
    stats_.buffer.update(
        decoder.bufferGroupUsageBytes(),
        decoder.bufferFrameSizeBytes(),
        decoder.bufferLimit());
    return stats_.snapshot();
}

// ============================================================================
// 流生命周期管理 — close / open / operator()
// ============================================================================

/**
 * @brief 关闭流并释放所有资源
 *
 * 释放顺序：MPP解码器 → BSF上下文 → AVDictionary → AVPacket →
 * AVFormatContext → AVCodecParameters → 帧描述符队列。
 * 每步均有空指针检查，方法幂等，可安全多次调用。
 */
void StreamLoader::close()
{
    decoder.Reset();  // 重置 MPP 解码器，释放所有硬件帧

    if (bsf_ctx) {
        av_bsf_free(&bsf_ctx);  // 释放 H.264 比特流过滤器上下文
        bsf_ctx = nullptr;
    }

    if (options) {
        av_dict_free(&options);  // 释放 FFmpeg 字典选项
        options = nullptr;
    }

    if (temp_pkt) {
        av_packet_free(&temp_pkt);  // 释放临时数据包
        temp_pkt = nullptr;
    }

    if (fmtCtx) {
        // avformat_close_input: TEARDOWN网络连接 + 释放所有内部streams + 释放上下文
        avformat_close_input(&fmtCtx);
        fmtCtx = nullptr;
    }

    if (codecPar) {
        avcodec_parameters_free(&codecPar);  // 释放编解码参数
        codecPar = nullptr;
    }

    videoStreamIndex = -1;  // 重置视频流索引
    width = 0;  // 重置视频宽度
    height = 0;  // 重置视频高度
    isnotAnnexB = false;  // 重置 AnnexB 标志

    // 清理帧队列并唤醒所有等待者
    std::array<DecodedHwFrameDesc, kDescriptorPoolCapacity> retired{};
    size_t retired_count = 0;
    {
        std::lock_guard<std::mutex> lock(desc_mutex_);  // 线程安全清空队列
        descriptor_pool_.clear(retired, retired_count);  // 归还所有描述符到池中
        updateDescriptorStatsLocked();
    }
    desc_cv_.notify_all();  // 唤醒所有阻塞在 waitAndGetDecodedFrame 的消费者
}

/**
 * @brief 从视频流中读取一帧数据并提交硬件解码
 *
 * 单帧处理流水线：
 * 1. av_read_frame → 从网络/文件读取原始码流包
 * 2. 过滤非视频包 → 丢弃音频等其他类型
 * 3. BSF格式转换 → H.264的MP4→AnnexB转换（如需要）
 * 4. MPP硬件解码 → 提交给Rockchip VPU（解码结果通过回调异步返回）
 *
 * 容错：最多重试10次，每次失败后睡眠2ms。
 */
bool StreamLoader::read_frame()
{
    using namespace std::chrono_literals;
    int retry_times = 0;  // 重试计数器，上限 10 次

    do {
        int x = av_read_frame(fmtCtx, temp_pkt);  // 从输入流读取一个数据包

        if (x < 0) {
            std::cerr << "av_read_frame failed " << retry_times << std::endl;
            status = x;  // 记录错误状态
            std::this_thread::sleep_for(2ms);  // 等待 2ms 后重试
            av_packet_unref(temp_pkt);  // 清理数据包引用
            continue;
        }

        if (temp_pkt->stream_index == videoStreamIndex) {
            // BSF格式转换：H.264的MP4/AVCC→AnnexB（MPP硬解要求AnnexB输入）
            if (isnotAnnexB) {
                int ret = av_bsf_send_packet(bsf_ctx, temp_pkt);  // 发送数据包到过滤器
                if (ret < 0) {
                    fprintf(stderr, "Error sending packet to filter\n");
                    break;
                }
                ret = av_bsf_receive_packet(bsf_ctx, temp_pkt);  // 接收转换后的数据包
                if (ret < 0) {
                    fprintf(stderr, "Error receiving packet from filter\n");
                    break;
                }
            }

            // 提交给MPP硬件解码器（异步：解码结果通过回调返回）
            // MPP 是异步流水线：packet 成功投喂后不一定在同一次调用中立即产出帧。
            // "本次产出0帧"不是读取失败，下一 packet 会继续抽取已经完成的输出。
            int64_t pts_us = -1;  // 初始化 PTS（显示时间戳）
            if (temp_pkt->pts != AV_NOPTS_VALUE) {  // 检查 PTS 是否有效
                pts_us = av_rescale_q(temp_pkt->pts,  // 转换 PTS 到微秒单位
                    fmtCtx->streams[videoStreamIndex]->time_base, AV_TIME_BASE_Q);
            }
            decoder.Decode(temp_pkt->data, temp_pkt->size, 0, pts_us);  // 提交给 MPP 解码
            av_packet_unref(temp_pkt);  // 释放数据包引用
            status = 0;  // 标记读取成功
            return true;
        } else {
            // 非视频包直接丢弃
            av_packet_unref(temp_pkt);
            continue;
        }
    } while (++retry_times < 10);  // 最多重试 10 次

    return false;  // 重试耗尽，返回失败
}

/**
 * @brief 构造函数 — 初始化流加载器核心状态
 */
StreamLoader::StreamLoader(char *url, int id)
{
    stream_loader_id = id;  // 保存流加载器唯一标识
    std::cout << "StreamLoader: " << std::to_string(id) << std::endl;

    // 绑定C风格回调 → MPP解码完成后回调 mpp_decoder_frame_callback
    // → 内部将userdata转型回StreamLoader → 调用onDecodedFrame入队
    callback = mpp_decoder_frame_callback;

    stream_url = url;  // 保存视频流 URL
    status = 0;  // 初始化状态为正常
    stopFlag = false;  // 初始化停止标志为 false
    updateDescriptorStatsLocked();
}

/**
 * @brief 析构函数 — 自动释放所有资源
 */
StreamLoader::~StreamLoader()
{
    std::cout << "destory stream loader: " << stream_loader_id << std::endl;
    close();
}

/**
 * @brief 打开并初始化视频流
 *
 * 一次性串联"网络拉流 + 码流适配 + MPP硬解 + 回调绑定"的完整初始化流程。
 * 成功后 operator() 线程只需持续 read_frame() 即可。
 *
 * 初始化步骤：
 * 1. 防御式 close() 清理残留
 * 2. 分配 AVPacket/AVCodecParameters
 * 3. 配置FFmpeg网络选项（低延迟、TCP重连、实时模式）
 * 4. avformat_open_input（RTSP: OPTIONS→DESCRIBE→SETUP→PLAY）
 * 5. avformat_find_stream_info（解析SPS/PPS获取编码参数和分辨率）
 * 6. 遍历流定位视频流索引
 * 7. 根据编码格式(H.264/H.265)初始化MPP硬解管道
 *    - H.264: 额外配置 h264_mp4toannexb BSF过滤器
 *    - H.265: 原生AnnexB格式，无需BSF
 * 8. 绑定解码回调 + 拷贝编解码参数
 *
 * @return 0=成功, -1=FFmpeg失败, -2=无视频流, -3=解码器失败,
 *         -4=不支持编码格式, -5=参数复制失败
 */
int StreamLoader::open()
{
    // 防御式清理
    close();

    // 预分配格式上下文并注册中断回调。TCP listen/accept 和网络读阻塞时，
    // stop() 可通过 stopFlag 立即打断，避免服务停机卡死。
    fmtCtx = avformat_alloc_context();  // 分配 FFmpeg 格式上下文
    if (!fmtCtx) {
        std::cerr << "alloc format context failed" << std::endl;
        return -1;
    }
    fmtCtx->interrupt_callback.callback = streamLoaderInterrupt;  // 注册中断回调
    fmtCtx->interrupt_callback.opaque = this;  // 传递 this 指针用于回调

    // 分配临时数据包和编解码参数
    temp_pkt = av_packet_alloc();  // 分配 AVPacket 用于存储压缩帧
    codecPar = avcodec_parameters_alloc();  // 分配编解码参数结构
    if (!temp_pkt || !codecPar) {
        std::cerr << "alloc temp_pkt/codecPar failed" << std::endl;
        close();
        return -1;
    }

    // 配置FFmpeg网络选项 — 优化RTSP实时流的低延迟和可靠性
    const std::string rtbufsize_str = std::to_string(rtbufsize_bytes_);  // 读缓冲区大小
    const std::string stimeout_str = std::to_string(stimeout_us_);  // socket 超时
    const std::string max_delay_str = std::to_string(max_delay_us_);  // 最大延迟

    av_dict_set(&options, "rtbufsize", rtbufsize_str.c_str(), 0);  // 设置读缓冲
    av_dict_set(&options, "start_time_realtime", 0, 0);  // 从实时时间开始
    const std::string url(stream_url ? stream_url : "");  // 转换为 string
    const bool is_rtsp = url.rfind("rtsp://", 0) == 0 || url.rfind("rtsps://", 0) == 0;  // 判断是否为 RTSP
    if (is_rtsp) {
        av_dict_set(&options, "rtsp_transport", rtsp_transport_.c_str(), 0);  // 设置 RTSP 传输层
        av_dict_set(&options, "reorder_queue_size", "0", 0);  // 禁用重排序队列
    }
    av_dict_set(&options, "stimeout", stimeout_str.c_str(), 0);  // 设置超时
    av_dict_set(&options, "rw_timeout", stimeout_str.c_str(), 0);  // 读写超时
    av_dict_set(&options, "max_delay", max_delay_str.c_str(), 0);  // 最大延迟
    // MPEG-TS直连只需尽快识别H.264视频PID；限制探测窗口，避免默认数秒分析
    // 给启动和断线重连额外制造延迟。
    av_dict_set(&options, "probesize", "32768", 0);  // 探测数据量（字节）
    av_dict_set(&options, "analyzeduration", "100000", 0);  // 探测时长（微秒）
    av_dict_set(&options, "fpsprobesize", "2", 0);  // FPS 探测帧数
    av_dict_set(&options, "buffer_size", "524288", 0);  // 网络缓冲区大小
    av_dict_set(&options, "fflags", "nobuffer", 0);       // 实时流不做额外探测缓存
    av_dict_set(&options, "flags", "low_delay", 0);        // 低延迟模式
    av_dict_set(&options, "flush_packets", "1", 0);        // 每包立即刷新
    if (is_rtsp) {
        av_dict_set(&options, "reconnect", "1", 0);            // 启用TCP自动重连
        av_dict_set(&options, "reconnect_delay_max", "5", 0);  // 最大重连间隔5秒
    }

    // 打开输入流（RTSP协议协商）
    if (avformat_open_input(&fmtCtx, stream_url, NULL, &options) != 0) {
        std::cerr << "[StreamLoader] open input failed: " << url << std::endl;
        close();
        return -1;
    }

    // 探测流信息（读取数据包解析编码格式、分辨率等）
    if (avformat_find_stream_info(fmtCtx, NULL) < 0) {
        close();
        return -1;
    }

    av_dump_format(fmtCtx, 0, stream_url, 0);  // 打印流信息到 stderr（调试用）

    // 定位第一个视频流
    videoStreamIndex = -1;  // 初始化为无效值
    for (unsigned int i = 0; i < fmtCtx->nb_streams; i++) {  // 遍历所有流
        if (fmtCtx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {  // 查找视频流
            width = fmtCtx->streams[i]->codecpar->width;  // 获取视频宽度
            height = fmtCtx->streams[i]->codecpar->height;  // 获取视频高度
            videoStreamIndex = i;  // 保存视频流索引
            break;
        }
    }

    std::cout << "videoindex: " << videoStreamIndex << std::endl;
    if (videoStreamIndex < 0) {  // 未找到视频流
        close();
        return -2;
    }

    // 初始化MPP硬件解码器
    AVStream* video_stream = fmtCtx->streams[videoStreamIndex];  // 获取视频流
    AVCodecID rtsp_format = video_stream->codecpar->codec_id;  // 获取编码格式
    const AVRational detected_rate = av_guess_frame_rate(  // 探测帧率
        fmtCtx, video_stream, nullptr);
    int decoder_fps = 30;  // 默认 30fps
    if (detected_rate.num > 0 && detected_rate.den > 0) {  // 有效帧率
        decoder_fps = std::clamp(  // 限制在 1-120 范围
            static_cast<int>(std::lround(av_q2d(detected_rate))), 1, 120);
    }
    std::cout << "[StreamLoader] detected frame rate: "
              << decoder_fps << " fps" << std::endl;

    if (status == 0) {
        int ret = 0;
        void *src_buffer = this;  // 作为回调的 userdata

        switch (rtsp_format) {
        case AV_CODEC_ID_H264:
            ret = decoder.Init(264, decoder_fps, src_buffer, stream_loader_id);  // 初始化 H264 解码器
            if (ret <= 0) {
                std::cerr << "H264 decoder init failed" << std::endl;
                close();
                return -3;
            }

            // H.264特有：配置 h264_mp4toannexb 比特流过滤器
            // MPP要求AnnexB格式输入，而MP4容器使用AVCC（长度前缀）格式
            bsf = av_bsf_get_by_name("h264_mp4toannexb");  // 获取 BSF 过滤器
            if (!bsf) {
                fprintf(stderr, "Could not find h264_mp4toannexb filter\n");
                close();
                return -3;
            }
            if (av_bsf_alloc(bsf, &bsf_ctx) < 0) {  // 分配 BSF 上下文
                fprintf(stderr, "Could not allocate bsf context\n");
                close();
                return -3;
            }
            avcodec_parameters_copy(bsf_ctx->par_in,  // 复制编解码参数到 BSF
                                    fmtCtx->streams[videoStreamIndex]->codecpar);
            bsf_ctx->time_base_in = fmtCtx->streams[videoStreamIndex]->time_base;  // 设置时间基
            if (av_bsf_init(bsf_ctx) < 0) {  // 初始化 BSF
                fprintf(stderr, "Could not initialize bsf context\n");
                av_bsf_free(&bsf_ctx);
                close();
                return -3;
            }
            isnotAnnexB = true;  // 标记需要 BSF 转换
            std::cout << "H264 " << ret << std::endl;
            break;

        case AV_CODEC_ID_HEVC:
            // H.265原生使用AnnexB格式，无需BSF转换
            ret = decoder.Init(265, decoder_fps, src_buffer, stream_loader_id);  // 初始化 H265 解码器
            if (ret <= 0) {
                std::cerr << "HEVC decoder init failed" << std::endl;
                close();
                return -3;
            }
            std::cout << "HEVC " << ret << std::endl;
            break;

        default:
            std::cerr << "Unsupported codec id: "
                      << static_cast<int>(rtsp_format) << std::endl;
            close();
            return -4;
        }
    }

    // 绑定解码回调（零拷贝DMA-BUF传递入口）
    decoder.SetCallback(this->callback);

    // 保存编解码参数供外部查询
    if (avcodec_parameters_copy(codecPar,  // 复制编解码参数
                                fmtCtx->streams[videoStreamIndex]->codecpar) < 0) {
        std::cerr << "avcodec_parameters_copy failed" << std::endl;
        close();
        return -5;
    }

    return 0;
}

/**
 * @brief 线程入口函数（operator() 重载）
 *
 * 独立线程主循环。调用方式：std::thread t(std::ref(loader));
 *
 * 线程模型：
 * - 单生产者线程持续 av_read_frame → MPP解码
 * - MPP回调异步推送帧到固定描述符池（生产者-消费者队列）
 * - 上层管线通过 waitAndGetDecodedFrame 阻塞消费
 *
 * 自动重连（指数退避）：
 * - status != 0 时触发：close() → open() 循环
 * - 退避序列: 1s → 2s → 4s → 8s → 16s → 30s(上限)
 * - 退避期间每100ms检查 stopFlag，保证快速响应停止信号
 * - 退出时 notify_all() 唤醒所有阻塞消费者
 */
void StreamLoader::operator()()
{
    const std::string url(stream_url ? stream_url : "");  // 转换为 string 用于判断
    const bool listener = url.find("listen=1") != std::string::npos ||  // 判断是否为 listener 模式
                          url.find("mode=listener") != std::string::npos;
    const int initial_backoff_ms = listener ? 200 : 1000;  // 初始退避时间：listener 快，RTSP 慢
    const int max_backoff_ms = listener ? 1000 : 30000;  // 最大退避时间
    int backoff_ms = initial_backoff_ms;  // 当前退避时间

    // 可中断等待 lambda：支持 stopFlag 提前退出
    auto waitInterruptibly = [this](int milliseconds) {
        const auto deadline = std::chrono::steady_clock::now() +  // 计算截止时间
                              std::chrono::milliseconds(milliseconds);
        while (!stopFlag.load(std::memory_order_relaxed) &&  // 未收到停止信号
               std::chrono::steady_clock::now() < deadline) {  // 未到达截止时间
            std::this_thread::sleep_for(std::chrono::milliseconds(50));  // 睡眠 50ms
        }
    };

    while (stopFlag == false) {  // 主循环：直到收到停止信号
        if (!fmtCtx) {  // fmtCtx 为空表示需要重新连接
            if (open() != 0) {  // 打开流失败
                if (stopFlag) break;  // 如果是停止信号则退出
                std::cout << "[StreamLoader] input unavailable, retry in " << backoff_ms
                          << "ms (stream " << stream_loader_id << ")" << std::endl;
                waitInterruptibly(backoff_ms);  // 等待退避时间
                backoff_ms = std::min(backoff_ms * 2, max_backoff_ms);  // 指数退避
                continue;
            }
            backoff_ms = initial_backoff_ms;  // 重置退避时间
            status = 0;  // 重置状态
            std::cout << "[StreamLoader] input connected (stream "
                      << stream_loader_id << ")" << std::endl;
        }

        try {
            if (!read_frame()) {  // 读取帧失败
                std::cout << "read frame error " << stream_loader_id << std::endl;
            }
        } catch (std::exception &e) {
            std::cout << "exception ............" << std::endl;
            std::cout << e.what() << std::endl;
        }

        // 流错误检测与自动重连 — RTSP采集链路自愈核心
        if (status) {  // status 非零表示有错误
            std::cout << "\nstatus: " << status << std::endl;
            std::cout << "Reconnecting " << stream_loader_id << std::endl;

            close();  // 关闭当前流

            // listener 立即回到 accept；RTSP 客户端则使用短退避，实际 open
            // 统一由循环顶部完成，避免两套重连状态机互相覆盖。
            waitInterruptibly(backoff_ms);  // 等待后重试
        }
    }

    // 优雅退出：唤醒所有等待消费者
    desc_cv_.notify_all();
}
