#pragma once

/**
 * @file health_supervisor.h
 * @brief 统一健康监控系统
 *
 * 整合多维度健康检查：
 * - NPU 温度与节流状态
 * - 各管线队列深度
 * - 推理延迟与吞吐量
 * - 内存使用率
 * - 各子系统健康状态
 *
 * 定期输出综合健康报告，异常时触发告警。
 */

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "core/stream_identity.h"

namespace monitoring {

/**
 * @enum HealthLevel
 * @brief 健康等级
 */
enum class HealthLevel : std::uint8_t {
    Healthy = 0,   // 完全健康
    Warning = 1,   // 轻度异常
    Critical = 2,   // 严重异常
    Unknown = 3    // 未知状态
};

/**
 * @struct HealthStatus
 * @brief 健康状态
 */
struct HealthStatus {
    HealthLevel level = HealthLevel::Unknown;
    std::string message;
    std::vector<std::string> warnings;
    std::vector<std::string> criticals;
    std::int64_t timestamp_ms = 0;

    bool isHealthy() const { return level == HealthLevel::Healthy; }
    bool isWarning() const { return level == HealthLevel::Warning; }
    bool isCritical() const { return level == HealthLevel::Critical; }
};

/**
 * @struct SystemMetrics
 * @brief 系统级指标
 */
struct SystemMetrics {
    // NPU 温控
    float npu_temperature = 0.0f;       // NPU 温度（摄氏度）
    int thermal_level = 0;               // 节流等级：0=正常, 1=轻度, 2=中度, 3=重度
    float throttle_factor = 1.0f;       // 节流因子，1.0=无节流，值越小性能越低

    // 内存
    float memory_usage_percent = 0.0f;   // 内存使用率（百分比）
    std::uint64_t memory_used_bytes = 0; // 已使用内存（字节）

    // CPU
    float cpu_usage_percent = 0.0f;      // CPU 使用率（百分比）

    // 磁盘
    float disk_usage_percent = 0.0f;     // 磁盘使用率（百分比）
};

/**
 * @struct InferenceMetrics
 * @brief 推理指标
 */
struct InferenceMetrics {
    double inference_fps = 0.0;        // 推理帧率
    double average_latency_ms = 0.0;   // 平均推理延迟（毫秒）
    double max_latency_ms = 0.0;       // 最大推理延迟（毫秒）
    std::uint64_t total_inferences = 0;  // 总推理次数
    float success_rate = 1.0f;         // 推理成功率
    bool metrics_available = false;    // 指标数据是否可用
};

/**
 * @struct StreamHealth
 * @brief 单路流健康状态
 */
struct StreamHealth {
    pipeline::StreamId stream_id = pipeline::StreamId::Invalid;  // 流标识
    bool active = false;              // 流是否活跃
    std::uint32_t queue_depth = 0;    // 队列深度
    std::uint32_t queue_limit = 0;    // 队列上限
    std::uint64_t dropped_frames = 0;  // 丢弃帧数
    double fps = 0.0;                 // 帧率
    double inference_fps = 0.0;       // 推理帧率
    std::uint64_t person_inferences = 0;  // Person 推理次数
    std::uint64_t ppe_inferences = 0;     // PPE 推理次数
};

/**
 * @struct HealthReport
 * @brief 健康报告
 */
struct HealthReport {
    HealthStatus overall;                        // 整体健康状态
    SystemMetrics system;                        // 系统指标
    InferenceMetrics inference;                  // 推理指标
    std::array<StreamHealth, 6> streams;         // 6 路流的健康状态
    std::string details_json;                    // 详细信息的 JSON 格式
    std::int64_t timestamp_ms = 0;               // 报告时间戳

    std::string toString() const;  // 转换为可读字符串
};

/**
 * @class HealthSupervisor
 * @brief 统一健康监控系统
 */
class HealthSupervisor {
public:
    HealthSupervisor() = default;

    /**
     * @brief 更新 NPU 温控数据
     */
    void updateThermal(float temperature, int level, float throttle_factor) {
        std::lock_guard<std::mutex> lock(mutex_);
        system_metrics_.npu_temperature = temperature;
        system_metrics_.thermal_level = level;
        system_metrics_.throttle_factor = throttle_factor;
    }

    /**
     * @brief 更新系统内存数据
     */
    void updateMemory(float usage_percent, std::uint64_t used_bytes) {
        std::lock_guard<std::mutex> lock(mutex_);
        system_metrics_.memory_usage_percent = usage_percent;
        system_metrics_.memory_used_bytes = used_bytes;
    }

    /**
     * @brief 更新 CPU 数据
     */
    void updateCpu(float usage_percent) {
        std::lock_guard<std::mutex> lock(mutex_);
        system_metrics_.cpu_usage_percent = usage_percent;
    }

    /**
     * @brief 更新推理指标
     */
    void updateInference(double fps, double avg_latency_ms, double max_latency_ms,
                       std::uint64_t total, float success_rate) {
        std::lock_guard<std::mutex> lock(mutex_);
        inference_metrics_.inference_fps = fps;
        inference_metrics_.average_latency_ms = avg_latency_ms;
        inference_metrics_.max_latency_ms = max_latency_ms;
        inference_metrics_.total_inferences = total;
        inference_metrics_.success_rate = success_rate;
        inference_metrics_.metrics_available = true;
    }

    /**
     * @brief 更新单路流状态
     */
    void updateStreamHealth(std::size_t index, const StreamHealth& health) {
        if (index >= 6) return;
        std::lock_guard<std::mutex> lock(mutex_);
        streams_[index] = health;
    }

    /**
     * @brief 执行健康检查
     * @return 健康报告
     */
    HealthReport check();

    /**
     * @brief 获取上次健康报告
     * @return 健康报告快照
     */
    HealthReport lastReport() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return last_report_;
    }

    /**
     * @brief 设置告警回调
     */
    void setAlertCallback(std::function<void(HealthLevel, const std::string&)> callback) {
        std::lock_guard<std::mutex> lock(mutex_);
        alert_callback_ = std::move(callback);
    }

    /**
     * @brief 获取配置阈值
     */
    struct Thresholds {
        float npu_temp_warning = 60.0f;
        float npu_temp_critical = 75.0f;
        float memory_warning = 80.0f;
        float memory_critical = 95.0f;
        float queue_depth_warning = 0.7f;  // 相对于上限的百分比
        float queue_depth_critical = 0.9f;
        double latency_warning_ms = 200.0;
        double latency_critical_ms = 500.0;
        float success_rate_warning = 0.8f;
        float success_rate_critical = 0.5f;
        double stream_drop_rate_warning_fps = 1.0;
        double stream_drop_rate_critical_fps = 5.0;
        std::int64_t stream_drop_rate_min_window_ms = 1000;
    };

    const Thresholds& thresholds() const { return thresholds_; }
    Thresholds& thresholds() { return thresholds_; }

private:
    struct StreamDropRateState {
        std::uint64_t dropped_frames = 0;
        std::int64_t timestamp_ms = 0;
        bool initialized = false;
    };

    HealthStatus evaluateHealth();
    void emitAlert(HealthLevel level, const std::string& message);
    double updateStreamDropRate(std::size_t index,
                                std::uint64_t dropped_frames,
                                std::int64_t now_ms);

    mutable std::mutex mutex_;
    SystemMetrics system_metrics_;
    InferenceMetrics inference_metrics_;
    std::array<StreamHealth, 6> streams_{};
    std::array<StreamDropRateState, 6> stream_drop_rate_states_{};
    HealthReport last_report_{};
    Thresholds thresholds_{};
    std::function<void(HealthLevel, const std::string&)> alert_callback_;
    HealthLevel last_alert_level_ = HealthLevel::Unknown;
};

} // namespace monitoring
