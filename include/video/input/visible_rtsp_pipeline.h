#pragma once  // 头文件保护宏，防止重复包含

// 标准库头文件
#include <atomic>               // std::atomic 原子操作类型
#include <array>                // std::array 固定大小数组
#include <chrono>               // std::chrono 时间工具
#include <cstdint>              // int64_t / uint8_t 等定宽整数
#include <functional>           // std::function 可调用对象包装器
#include <memory>               // std::unique_ptr 独占所有权智能指针
#include <mutex>                // std::mutex 互斥锁
#include <string>               // std::string 字符串类型
#include <thread>               // std::thread 线程管理
#include <condition_variable>   // std::condition_variable 条件变量

// OpenCV 头文件
#include <opencv2/core/mat.hpp>               // cv::Mat 图像矩阵

// 项目内部头文件
#include "config/ini_config.h"                // INI 配置文件解析工具
#include "inference/postprocess/postprocess.h"      // detect_result_group_t 检测结果结构
#include "inference/results/detection_result_cache.h" // generation-aware detection cache
#include "video/input/stream_loader.h"    // StreamLoader RTSP 流加载器
#include "monitoring/pipeline_metrics.h"        // PipelineMetrics 管线指标 & RateCounter
#include "monitoring/runtime_statistics.h"     // 统一运行时统计组件与快照
#include "video/core/frame_hub.h"               // FrameHub 多路帧数据交换中心
#include "data_collection/inference_stats.h"

namespace pipeline { class InferenceService; class InferenceScheduler; class ResultStore; }  // 前向声明推理与调度服务类

namespace pipeline {  // 管线命名空间

/**
 * @struct VisibleInferenceConfig
 * @brief 可见光推理配置
 *
 * 控制推理的启停和帧间隔。
 */
struct VisibleInferenceConfig {
    bool enable = true;        // 是否启用推理
    int interval_ms = 0;       // 推理间隔（毫秒），0 表示每帧都推理
};

/**
 * @struct VisibleRtspPipelineConfig
 * @brief 可见光 RTSP 管线配置
 *
 * 封装可见光 RTSP 输入源的所有配置参数：
 * - RTSP 拉流地址和传输参数
 * - StreamLoader 缓冲区和超时参数
 * - 推理间隔配置
 */
struct VisibleRtspPipelineConfig {
    bool enable = false;                     // 是否启用此管线
    std::string url;                         // RTSP 拉流 URL 地址
    int pull_interval_ms = 10;               // 拉流间隔（毫秒），控制拉流帧率
    int loader_max_ready_depth = 4;          // StreamLoader 最大就绪帧深度
    int loader_target_ready_depth = 1;       // 消费后保留帧数，积压超过此值时主动追新
    int loader_rtbufsize_bytes = 1048576;    // StreamLoader 环形缓冲区大小（字节，默认 1MB）
    int loader_stimeout_us = 2000000;        // StreamLoader 单帧超时（微秒，默认 2s）
    int loader_max_delay_us = 100000;        // StreamLoader 最大允许延迟（微秒，默认 100ms）
    bool loader_pts_pacing_enable = true;    // 是否按 RTSP PTS 等待发布；关闭时优先最低延迟追新
    std::string loader_rtsp_transport = "tcp";  // RTSP 传输协议（tcp/udp）

    VisibleInferenceConfig inference;         // 推理配置（启用和间隔）
};

/**
 * @class VisibleRtspPipeline
 * @brief 可见光 RTSP 管线
 *
 * 负责从 RTSP URL 拉取视频流，解码后经 RGA 预处理和推理，
 * 将结果写入 FrameHub 供其他模块使用。
 *
 * 线程模型：
 *   1. loader 线程：StreamLoader 内部拉流解码
 *   2. 处理线程：读取解码帧 → RGA 转换 → FrameHub + 回调
 *   3. 推理线程：按间隔读取帧 → InferenceService → 缓存结果
 */
/**
 * @struct RtspPipelineStats
 * @brief RTSP 管线完整统计信息
 *
 * 通过 getStats() 一次获取所有统计指标，避免业务代码中散布大量零散 getter。
 */
struct RtspPipelineStats {
    // 管线基本状态
    bool running = false;

    // 解码队列、描述符池、丢帧和 MPP 缓冲统计（直接复用统一快照）
    monitoring::StreamLoaderStatsSnapshot decoder;
    std::uint32_t decoder_ready_age_ms = 0;       // 最新帧就绪队列驻留时间

    // 帧率统计
    struct RateStats {
        double frame_fps = 0.0;       // 处理帧率
        double inference_fps = 0.0;   // 推理帧率
    } rate;

    PipelineMetricsSnapshot pipeline;
};

class VisibleRtspPipeline {
public:
    /**
     * @brief 构造函数
     * @param config 可见光 RTSP 管线配置
     */
    explicit VisibleRtspPipeline(VisibleRtspPipelineConfig config);

    /// 析构函数：确保 stop() 被调用
    ~VisibleRtspPipeline();

    /**
     * @brief 启动管线
     * @return true 启动成功；false RTSP 连接或初始化解码失败
     */
    bool start();

    /// 停止管线：断开 RTSP、等待线程退出、释放资源
    void stop();

    /// 解码帧回调函数类型：接收 BGR 帧、时间戳、monotonic 时间和覆盖层元数据
    using DecodedFrameCallback = std::function<void(const FrameHub::DmaFrame&,
        std::chrono::system_clock::time_point, int64_t, const FrameHub::FrameOverlay&)>;
    /// 设置解码帧回调函数（处理后的 BGR 帧由此输出）
    void setFrameCallback(DecodedFrameCallback cb);

    /// 推理统计回调函数类型
    using InferenceCallback = std::function<void(const data_lifecycle::InferenceStats&)>;
    /// 设置推理统计回调函数
    void setInferenceCallback(InferenceCallback cb);

    /// 设置流 ID（用于多路 RTSP 区分标识）
    void setStreamId(StreamId id);

    /// 注入全局共享推理服务（外部持有生命周期）
    void setInferenceService(InferenceService* svc);

    /// 注入中央推理调度器与结果存储
    void setInferenceSchedulerAndResultStore(InferenceScheduler* scheduler, ResultStore* store) {
        scheduler_ = scheduler;
        result_store_ = store;
    }

    /// 输出管线性能摘要（运行日志使用）。
    void dumpMetrics() const { metrics_.dump(); }

    /// 统一获取所有统计信息（业务代码只需调用此一个函数）
    RtspPipelineStats getStats() const;

    /**
     * @brief 从 INI 文件加载配置
     * @param path    INI 文件路径
     * @param out     输出配置对象
     * @param section INI 节名称（如 "visible_rtsp"）
     * @return true 加载成功
     */
    static bool loadFromIni(const std::string& path, VisibleRtspPipelineConfig& out,
                            const std::string& section);

private:
    /// 处理线程主循环：从 StreamLoader 取帧、RGA 转换、回调输出、写 FrameHub
    void processingLoop();

    VisibleRtspPipelineConfig config_;                   // 管线配置副本
    std::atomic<bool> running_{false};                   // 运行状态标志（所有线程的退出信号）

    std::unique_ptr<StreamLoader> loader_;               // RTSP 流加载器（独占所有权）
    std::thread loader_thread_;                          // StreamLoader 内部线程（由 loader 管理）
    std::thread processing_thread_;                      // 处理线程句柄

    monitoring::RateCounter frame_rate_;                   // 处理帧率计数器
    monitoring::RateCounter inference_rate_;               // 推理帧率计数器

    InferenceService* inference_service_ = nullptr;      // 共享推理服务（非持有，外部管理生命周期）
    InferenceScheduler* scheduler_ = nullptr;            // 中央推理调度器（非持有）
    ResultStore* result_store_ = nullptr;                // 中央结果存储（非持有）
    DetectionResultCache detection_cache_;               // 本流检测结果缓存，保留模型代次保护
    std::atomic<std::uint64_t> frame_seq_{0};            // 帧序号计数器

    DecodedFrameCallback frame_callback_;                // 帧输出回调函数
    InferenceCallback inference_callback_;               // 推理统计回调函数
    StreamId stream_id_ = StreamId::Invalid;             // 稳定六路流 ID
    PipelineMetrics metrics_;                            // 管线性能指标收集器
    std::atomic<std::uint32_t> decoded_ready_age_ms_{0}; // 解码就绪队列驻留时间

    static constexpr std::int64_t kMaxReuseDetectionMs = 700; // 检测结果最大复用时间（毫秒），超时须重新推理
};

} // namespace pipeline
