/**
 * @file metrics_collector.h
 * @brief 应用指标收集与输出
 *
 * 负责采集各模块的运行时指标并输出到 JSON 文件，
 * 供外部监控脚本定期读取。
 */

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace monitoring {

/**
 * @brief 延迟统计结构
 */
struct LatencyStats {
    std::atomic<std::uint64_t> count{0};
    std::atomic<std::int64_t> last_us{0};      // 最近一次延迟（微秒）
    std::atomic<std::int64_t> min_us{INT64_MAX};  // 最小延迟
    std::atomic<std::int64_t> max_us{0};          // 最大延迟
    std::atomic<std::uint64_t> total_us{0};       // 累计延迟

    double average_us() const {
        const auto c = count.load(std::memory_order_relaxed);
        if (c == 0) return 0.0;
        return static_cast<double>(total_us.load(std::memory_order_relaxed)) / c;
    }

    double average_ms() const { return average_us() / 1000.0; }

    // 简单 P99 计算（需要更大的样本量，这里用近似）
    double p99_us() const {
        // 简化实现：返回 max 作为近似
        return static_cast<double>(max_us.load(std::memory_order_relaxed));
    }
};

/**
 * @brief 每路流的统计
 */
struct StreamMetrics {
    std::atomic<std::uint64_t> frames_in{0};
    std::atomic<std::uint64_t> frames_processed{0};
    std::atomic<std::uint64_t> frames_dropped{0};
    std::atomic<std::uint64_t> frames_sent{0};
    std::atomic<std::uint64_t> person_count{0};
    std::atomic<std::uint64_t> ppe_count{0};
    std::atomic<std::uint64_t> person_success{0};
    std::atomic<std::uint64_t> ppe_success{0};
    std::atomic<std::int64_t> person_last_latency_us{0};
    std::atomic<std::int64_t> ppe_last_latency_us{0};
    std::atomic<double> fps{0.0};
    std::atomic<double> inference_fps{0.0};
    std::atomic<std::size_t> queue_depth{0};
    std::atomic<std::size_t> queue_limit{0};
    std::atomic<std::size_t> dropped_frames{0};
    std::string status{"unknown"};

    double person_success_rate() const {
        const auto c = person_count.load(std::memory_order_relaxed);
        if (c == 0) return 100.0;
        return 100.0 * person_success.load(std::memory_order_relaxed) / c;
    }

    double ppe_success_rate() const {
        const auto c = ppe_count.load(std::memory_order_relaxed);
        if (c == 0) return 100.0;
        return 100.0 * ppe_success.load(std::memory_order_relaxed) / c;
    }
};

/**
 * @brief 推理耗时统计
 */
struct InferenceTimingStats {
    LatencyStats coco_latency;   // COCO/person 模型
    LatencyStats ppe_latency;    // PPE 模型
    LatencyStats fire_latency;   // Fire 模型
    LatencyStats decode_latency;  // 解码延迟
    LatencyStats preprocess_latency;  // RGA 预处理延迟
    LatencyStats total_latency;   // 端到端延迟
};

/**
 * @brief 调度器统计
 */
struct SchedulerMetrics {
    std::atomic<std::uint64_t> accepted{0};
    std::atomic<std::uint64_t> replaced{0};
    std::atomic<std::uint64_t> taken{0};
    std::atomic<std::uint64_t> expired{0};
    std::atomic<std::uint64_t> capacity_rejects{0};
    std::atomic<std::size_t> current_depth{0};
    std::atomic<std::size_t> capacity{0};
    std::atomic<double> utilization{0.0};
};

/**
 * @brief 解码器统计
 */
struct DecoderMetrics {
    std::atomic<std::size_t> queue_depth{0};
    std::atomic<std::size_t> queue_limit{0};
    std::atomic<std::uint64_t> drop_total{0};
    std::atomic<std::size_t> descriptor_in_use{0};
    std::atomic<std::size_t> descriptor_capacity{0};
    std::atomic<std::size_t> descriptor_peak{0};
    std::atomic<std::uint64_t> descriptor_exhausted{0};
    std::atomic<std::uint64_t> mpp_buffer_usage{0};
};

/**
 * @brief T0~T4 管线阶段延迟统计
 *
 * 来自 FrameHub 的聚合延迟数据：
 * - T0: 传感器曝光/采集时刻
 * - T1: 源端 H.264 编码输出时刻
 * - T2: RK3568 MPP 解码输出时刻
 * - T3: FrameHub 选帧合成时刻
 * - T4: MPP 编码输出时刻
 */
struct PipelineLatencyMetrics {
    LatencyStats source_enc;           // T1 - T0: 源端编码耗时
    LatencyStats net_dec;             // T2 - T1: 网络传输 + 解码耗时
    LatencyStats dec_to_select;       // T3 - T2: 解码到选帧耗时
    LatencyStats capture_to_select;   // T3 - T0: 采集到选帧耗时
    LatencyStats select_to_render;     // T4 - T3: 选帧到编码/渲染耗时
    LatencyStats total_pipeline;       // T4 - T0: 全管线端到端耗时
};

/**
 * @brief 健康状态摘要
 */
struct HealthSummary {
    // 健康等级：0=Healthy, 1=Warning, 2=Critical, 3=Unknown
    std::atomic<std::uint8_t> level{3};
    std::string message;
    std::vector<std::string> warnings;
    std::vector<std::string> criticals;

    bool isHealthy() const { return level.load() == 0; }
    bool isWarning() const { return level.load() == 1; }
    bool isCritical() const { return level.load() == 2; }
};

/**
 * @brief 指标收集器
 *
 * 定期采集各子系统的运行时指标并输出到 JSON 文件。
 */
class MetricsCollector {
public:
    static constexpr std::size_t kStreamCount = 6;
    static constexpr const char* kMetricsFilePath = "/tmp/rk3568_app_metrics.json";

    MetricsCollector();
    ~MetricsCollector();

    // 禁止拷贝
    MetricsCollector(const MetricsCollector&) = delete;
    MetricsCollector& operator=(const MetricsCollector&) = delete;

    /**
     * @brief 记录 Person 推理结果
     */
    void recordPersonInference(
        std::size_t stream_index,
        bool success,
        std::int64_t latency_us,
        std::int64_t capture_mono_ns,
        std::int64_t inference_done_ns);

    /**
     * @brief 记录 PPE 推理结果
     */
    void recordPpeInference(
        std::size_t stream_index,
        bool success,
        std::int64_t latency_us,
        std::int64_t capture_mono_ns,
        std::int64_t inference_done_ns);

    /**
     * @brief 记录 COCO 模型耗时
     */
    void recordCocoTiming(std::int64_t infer_us);

    /**
     * @brief 记录 PPE 模型耗时
     */
    void recordPpeTiming(std::int64_t infer_us);

    /**
     * @brief 记录 Fire 模型耗时
     */
    void recordFireTiming(std::int64_t infer_us);

    /**
     * @brief 记录解码延迟
     */
    void recordDecodeLatency(std::int64_t latency_us);

    /**
     * @brief 记录预处理延迟
     */
    void recordPreprocessLatency(std::int64_t latency_us);

    /**
     * @brief 记录端到端延迟
     */
    void recordTotalLatency(std::int64_t latency_us);

    /**
     * @brief 更新调度器统计
     */
    void updateSchedulerStats(const SchedulerMetrics& stats);

    /**
     * @brief 更新解码器统计
     */
    void updateDecoderStats(const DecoderMetrics& stats);

    /**
     * @brief 更新某路流的状态
     */
    void updateStreamStats(
        std::size_t stream_index,
        double fps,
        double inference_fps,
        std::size_t queue_depth,
        std::size_t queue_limit,
        std::size_t dropped_frames,
        const std::string& status);

    /**
     * @brief 更新帧统计
     */
    void updateFrameStats(
        std::uint64_t frames_in,
        std::uint64_t frames_processed,
        std::uint64_t frames_dropped,
        std::uint64_t frames_sent);

    /**
     * @brief 更新 T0~T4 管线延迟统计（来自 FrameHub）
     */
    void updatePipelineLatency(
        std::int64_t source_enc_us,
        std::int64_t net_dec_us,
        std::int64_t dec_to_select_us,
        std::int64_t capture_to_select_us,
        std::int64_t select_to_render_us,
        std::int64_t total_pipeline_us);

    /**
     * @brief 更新健康状态摘要（来自 HealthSupervisor）
     */
    void updateHealthSummary(
        std::uint8_t level,
        const std::string& message,
        const std::vector<std::string>& warnings,
        const std::vector<std::string>& criticals);

    /**
     * @brief 添加告警消息
     */
    void addAlert(const std::string& alert);

    /**
     * @brief 刷新指标到文件
     */
    void flush();

    /**
     * @brief 重置所有统计
     */
    void reset();

    // 获取引用供外部直接更新
    InferenceTimingStats& inferenceTiming() { return inference_timing_; }
    SchedulerMetrics& schedulerMetrics() { return scheduler_; }
    DecoderMetrics& decoderMetrics() { return decoder_; }
    std::array<StreamMetrics, kStreamCount>& streams() { return streams_; }

private:
    std::string buildJson() const;
    bool writeJsonFile(const std::string& json);

    InferenceTimingStats inference_timing_;
    SchedulerMetrics scheduler_;
    DecoderMetrics decoder_;
    PipelineLatencyMetrics pipeline_latency_;
    HealthSummary health_;
    std::array<StreamMetrics, kStreamCount> streams_;

    std::vector<std::string> alerts_;
    mutable std::mutex alerts_mutex_;

    std::atomic<std::uint64_t> total_frames_in_{0};
    std::atomic<std::uint64_t> total_frames_processed_{0};
    std::atomic<std::uint64_t> total_frames_dropped_{0};
    std::atomic<std::uint64_t> total_frames_sent_{0};

    std::uint64_t last_flush_count_{0};
    std::uint64_t last_flush_time_ms_{0};
};

}  // namespace monitoring
