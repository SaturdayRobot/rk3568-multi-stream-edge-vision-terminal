#pragma once  // 头文件保护宏，防止重复包含

// 标准库头文件
#include <array>       // std::array 固定容量采样数组
#include <atomic>      // std::atomic 原子操作类型，线程安全的标志位和计数器
#include <chrono>      // std::chrono 时间工具
#include <cstdint>     // int64_t / uint64_t 等定宽整数
#include <functional>  // std::function 回调
#include <memory>      // std::unique_ptr 独占所有权智能指针
#include <string>      // std::string 字符串类型
#include <thread>      // std::thread 线程管理
#include <utility>     // std::move
#include <vector>      // std::vector 动态数组，仅用于初始化期编码头

// OpenCV 头文件
#include <opencv2/core/mat.hpp>               // cv::Mat 图像矩阵

// 项目内部头文件
#include "pipeline/bounded_queue.hpp"          // BoundedQueue 线程安全有界队列
#include "pipeline/mosaic_overlay_plan.h"      // 固定容量六路OSD绘制计划
#include "pipeline/pipeline_metrics.h"         // RateCounter 帧率计数器
#include "pipeline/rga_preprocessor.h"
#include "data_processing/mpp_encoder.h"       // MppH264Encoder Rockchip MPP 硬编码器
#include "storage/event_recorder.h"            // EventRecorder 事件录像管理器

namespace pipeline {  // 管线命名空间

struct ComposedLatencySample {
    FrameSource source = FrameSource::Count;
    int64_t t0_capture_mono_ns = 0;
    int64_t t1_source_enc_mono_ns = 0;
    int64_t t2_mpp_dec_mono_ns = 0;
    int64_t t3_framehub_select_mono_ns = 0;
    bool valid = false;
};

/**
 * @struct EncodedMediaConfig
 * @brief 编码媒体服务配置
 *
 * 封装 H.264 编码和 RTSP 推流的所有参数。
 */
struct EncodedMediaConfig {
    int width = 1280;                // 编码输出宽度（像素）
    int height = 720;                // 编码输出高度（像素）
    int fps = 30;                    // 编码目标帧率
    int bitrate = 2000000;           // 编码目标码率（bps，默认 2Mbps）
    bool enable_rtsp = true;         // 是否启用 RTSP 推流
    std::string rtsp_url;            // RTSP 推流目标地址（如 rtsp://mediamtx:8554/stream）
    int frame_queue_size = 2;        // 待编码帧队列容量
    bool consume_latest_only = true; // 编码落后时跳过队列中的旧画面
    int rtsp_packet_queue_size = 4;  // 编码后 RTSP 包队列容量
    recording::RecorderConfig recorder;  // 事件录像配置
};

/**
 * @struct ComposedFrame
 * @brief 待编码的合成帧
 *
 * 由MosaicStreamPipeline提交DMA图层，编码线程直接合成到MPP NV12输入。
 */
struct ComposedFrame {
    RgaDmaComposeTaskArray dma_layers{}; // 六路固定DMA任务槽
    size_t dma_layer_count = 0;
    MosaicLumaOverlayPlan luma_overlay;
    bool luma_overlay_enabled = false;
    int64_t capture_mono_ns = 0;  // 原始采集 monotonic 时间戳（纳秒）
    int64_t capture_real_ms = 0;  // 原始采集真实时间（毫秒，epoch）
    uint64_t frame_id = 0;        // 帧唯一标识 ID
    std::array<ComposedLatencySample, kMosaicSourceCount> latency_samples{};
    size_t latency_sample_count = 0;

    bool addDmaLayer(RgaDmaComposeTask task) {
        if (dma_layer_count >= dma_layers.size()) return false;
        dma_layers[dma_layer_count++] = std::move(task);
        return true;
    }
    bool addLatencySample(FrameSource source, const FrameHub::FrameOverlay& overlay) {
        if (latency_sample_count >= latency_samples.size()) return false;
        auto& sample = latency_samples[latency_sample_count++];
        sample.source = source;
        sample.t0_capture_mono_ns = overlay.t0_capture_mono_ns;
        sample.t1_source_enc_mono_ns = overlay.t1_source_enc_mono_ns;
        sample.t2_mpp_dec_mono_ns = overlay.t2_mpp_dec_mono_ns;
        sample.t3_framehub_select_mono_ns = overlay.t3_framehub_select_mono_ns;
        sample.valid = sample.t0_capture_mono_ns > 0;
        return true;
    }
    bool directDma() const { return dma_layer_count > 0; }
};

/**
 * @class EncodedMediaService
 * @brief 编码媒体服务
 *
 * 负责将合成帧经 MPP 硬件编码为 H.264 后通过 RTSP 推送，
 * 同时支持事件触发的录像功能。
 *
 * 线程模型：
 *   1. 编码线程：从 frame_queue_ 取帧 → MPP 编码 → 推入 rtsp_queue_
 *   2. RTSP 线程：从 rtsp_queue_ 取包 → 发送到 MediaMTX
 *
 * 使用 BoundedQueue 线程安全队列连接各阶段，避免锁竞争。
 */
class EncodedMediaService {
public:
    using LatencySampleCallback = std::function<void(
        const ComposedLatencySample&, int64_t t4_mpp_enc_mono_ns)>;

    /**
     * @brief 构造函数
     * @param config 编码媒体服务配置
     */
    explicit EncodedMediaService(EncodedMediaConfig config);

    /// 析构函数：确保 stop() 被调用
    ~EncodedMediaService();

    /**
     * @brief 启动编码和 RTSP 推流线程
     * @return true 启动成功；false MPP 编码器初始化失败
     */
    bool start();

    /// 停止编码和推流线程，释放资源
    void stop();

    /**
     * @brief 提交合成帧到编码队列
     * @param frame 合成帧（包含图像和时间戳）
     *
     * 生产者调用，帧进入 frame_queue_ 等待编码。
     */
    void submitFrame(ComposedFrame frame);

    /// 触发录像事件（开始/停止/分段录像）
    void trigger(const recording::Event& event);

    /**
     * @brief 更新检测状态（用于录像触发逻辑）
     * @param type            事件类型（如火焰检测、人员检测）
     * @param detected        是否检测到目标
     * @param capture_mono_ns monotonic 时间戳（纳秒）
     * @param capture_real_ms 真实时间戳（毫秒）
     * @param camera_id       摄像头 ID
     */
    void updateDetection(recording::EventType type, bool detected,
                         int64_t capture_mono_ns, int64_t capture_real_ms, int camera_id);

    /**
     * @brief 设置录像完成回调
     * @param callback 录像完成时调用的回调函数
     */
    void setRecordingCompletionCallback(recording::EventRecorder::CompletionCallback callback);

    void setLatencySampleCallback(LatencySampleCallback callback) {
        latency_sample_callback_ = std::move(callback);
    }

    /// 服务是否正在运行
    bool active() const { return running_.load(std::memory_order_acquire); }

    /// 编码帧队列累计丢弃数
    uint64_t droppedFrames() const {
        return frame_queue_.dropCount() + processing_drops_.load(std::memory_order_relaxed);
    }

    uint64_t queuedFrameDrops() const { return frame_queue_.dropCount(); }

    uint64_t processingDrops() const {
        return processing_drops_.load(std::memory_order_relaxed);
    }

    size_t frameQueueDepth() const { return frame_queue_.size(); }

    size_t rtspQueueDepth() const { return rtsp_queue_.size(); }

    uint64_t encodedFrames() const {
        return encoded_frames_.load(std::memory_order_relaxed);
    }

    uint64_t sentFrames() const {
        return sent_frames_.load(std::memory_order_relaxed);
    }

    /// RTSP 包队列累计丢弃数
    uint64_t droppedRtspPackets() const { return rtsp_queue_.dropCount(); }

    /// 编码帧率（滑动窗口计算）
    double encodedFps() const { return encoded_rate_.rate(); }

    /// RTSP 推流帧率（滑动窗口计算）
    double sentFps() const { return sent_rate_.rate(); }

    /// 最后提交帧到当前时间的延迟（毫秒），用于判断管线是否卡顿
    int64_t lastFrameAgeMs() const { return last_frame_age_ms_.load(std::memory_order_relaxed); }

private:
    /// 编码线程主循环：取帧 → MPP 编码 → 生成 H.264 包 → 推入 rtsp_queue_
    void encoderLoop();

    /// RTSP 推流线程主循环：取包 → 发送到 RTSP 服务器
    void rtspLoop();

    EncodedMediaConfig config_;                                    // 编码服务配置副本
    BoundedQueue<ComposedFrame> frame_queue_;                      // 待编码帧队列（有界，drop-oldest 策略）
    BoundedQueue<std::shared_ptr<recording::EncodedPacket>> rtsp_queue_; // 编码后 RTSP 包队列
    recording::EventRecorder recorder_;                            // 事件录像管理器
    std::atomic<bool> running_{false};                             // 运行状态标志
    std::thread encoder_thread_;                                   // 编码线程句柄
    std::thread rtsp_thread_;                                      // RTSP 推流线程句柄
    std::unique_ptr<MppH264Encoder> encoder_;                      // MPP H.264 硬件编码器
    RgaPreprocessor direct_composer_;                              // DMA源直接合成到编码器NV12输入
    std::vector<uint8_t> codec_header_;                            // H.264 编码头（SPS/PPS），RTSP 初始化时发送
    LatencySampleCallback latency_sample_callback_;                 // 编码完成后回填 T4 阶段延迟
    RateCounter encoded_rate_;                                     // 编码帧率计数器
    RateCounter sent_rate_;                                        // 推流帧率计数器
    std::atomic<int64_t> last_frame_age_ms_{0};                   // 最后帧年龄（毫秒），原子操作，线程安全
    std::atomic<bool> force_next_idr_{false};                     // RTSP线程请求编码线程生成一次IDR
    std::atomic<uint64_t> processing_drops_{0};                  // RGA合成/OSD/编码失败丢帧
    std::atomic<uint64_t> encoded_frames_{0};                    // 成功编码累计帧数
    std::atomic<uint64_t> sent_frames_{0};                       // 成功写入RTSP累计帧数
};

}  // namespace pipeline
