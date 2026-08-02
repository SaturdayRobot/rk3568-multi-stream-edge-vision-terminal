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
 * @brief 健康等级枚举
 *
 * 表示系统或组件的当前健康状态等级，用于：
 * - 告警级别判断
 * - 健康状态汇总
 * - 告警频率控制
 */
enum class HealthLevel : std::uint8_t {
    Healthy = 0,   ///< 完全健康，所有指标正常
    Warning = 1,   ///< 轻度异常，部分指标超过警告阈值
    Critical = 2,  ///< 严重异常，部分指标超过严重阈值
    Unknown = 3    ///< 未知状态，尚未完成初始化或数据不可用
};

/**
 * @struct HealthStatus
 * @brief 健康状态结构体
 *
 * 存储单个时间点的健康评估结果，包括：
 * - 整体健康等级
 * - 状态消息描述
 * - 警告列表（超过警告阈值的问题）
 * - 严重问题列表（超过严重阈值的问题）
 * - 时间戳
 */
struct HealthStatus {
    HealthLevel level = HealthLevel::Unknown;        ///< 当前健康等级
    std::string message;                              ///< 状态描述消息
    std::vector<std::string> warnings;                ///< 警告信息列表（超过警告阈值）
    std::vector<std::string> criticals;               ///< 严重问题列表（超过严重阈值）
    std::int64_t timestamp_ms = 0;                    ///< 状态评估时间戳（毫秒，从 Unix epoch 起）

    /// @brief 判断当前状态是否完全健康
    /// @return true 表示健康状态为 Healthy
    bool isHealthy() const { return level == HealthLevel::Healthy; }

    /// @brief 判断当前状态是否存在警告级别的问题
    /// @return true 表示健康状态为 Warning
    bool isWarning() const { return level == HealthLevel::Warning; }

    /// @brief 判断当前状态是否存在严重问题
    /// @return true 表示健康状态为 Critical
    bool isCritical() const { return level == HealthLevel::Critical; }
};

/**
 * @struct SystemMetrics
 * @brief 系统级指标结构体
 *
 * 收集并存储底层系统资源的使用情况，用于：
 * - 硬件健康评估
 * - 性能调优参考
 * - 异常诊断依据
 */
struct SystemMetrics {
    // ========== NPU 温控相关 ==========
    float npu_temperature = 0.0f;       ///< NPU 芯片温度（摄氏度），过高会导致性能下降
    int thermal_level = 0;              ///< 节流等级：0=正常, 1=轻度, 2=中度, 3=重度节流
    float throttle_factor = 1.0f;       ///< 节流因子，1.0=无节流，值越小 NPU 性能越受限

    // ========== 内存相关 ==========
    float memory_usage_percent = 0.0f;  ///< 内存使用率（百分比），超过阈值可能导致 OOM
    std::uint64_t memory_used_bytes = 0;///< 已使用内存大小（字节）

    // ========== CPU 相关 ==========
    float cpu_usage_percent = 0.0f;     ///< CPU 使用率（百分比），反映系统整体负载

    // ========== 磁盘相关 ==========
    float disk_usage_percent = 0.0f;    ///< 磁盘使用率（百分比），影响日志写入和录像存储
};

/**
 * @struct InferenceMetrics
 * @brief 推理指标结构体
 *
 * 存储 NPU 推理引擎的性能指标，用于：
 * - 推理性能评估
 * - 延迟趋势分析
 * - 成功率监控
 */
struct InferenceMetrics {
    double inference_fps = 0.0;         ///< 推理吞吐量（帧/秒），反映 NPU 处理能力
    double average_latency_ms = 0.0;    ///< 平均推理延迟（毫秒），从输入到输出的平均耗时
    double max_latency_ms = 0.0;        ///< 最大推理延迟（毫秒），用于检测极端情况
    std::uint64_t total_inferences = 0; ///< 累计推理总次数，用于计算成功率基数
    float success_rate = 1.0f;          ///< 推理成功率（0.0-1.0），失败包括超时和错误
    bool metrics_available = false;     ///< 指标数据是否可用（未接入真实 NPU 时为 false）
};

/**
 * @struct StreamHealth
 * @brief 单路流健康状态结构体
 *
 * 描述单个视频流的运行状态，包括：
 * - 流标识和活跃状态
 * - 队列缓冲情况
 * - 丢帧统计
 * - 帧率和推理统计
 *
 * @note 项目支持 6 路视频流同时处理
 */
struct StreamHealth {
    pipeline::StreamId stream_id = pipeline::StreamId::Invalid;  ///< 流的唯一标识符
    bool active = false;                                          ///< 流是否处于活跃状态
    std::uint32_t queue_depth = 0;                                ///< 当前队列深度（待处理帧数）
    std::uint32_t queue_limit = 0;                                ///< 队列最大容量
    std::uint64_t dropped_frames = 0;                             ///< 累计丢弃帧数
    double fps = 0.0;                                             ///< 视频输入帧率（帧/秒）
    double inference_fps = 0.0;                                   ///< 推理输出帧率（帧/秒）
    std::uint64_t person_inferences = 0;                          ///< Person 模型推理次数
    std::uint64_t ppe_inferences = 0;                             ///< PPE（个人防护装备）模型推理次数
};

/**
 * @struct HealthReport
 * @brief 综合健康报告结构体
 *
 * 包含系统各维度的完整健康信息，用于：
 * - 日志记录和调试
 * - 监控 Dashboard 展示
 * - 历史趋势分析
 */
struct HealthReport {
    HealthStatus overall;                     ///< 整体健康状态评估
    SystemMetrics system;                     ///< 系统级指标快照
    InferenceMetrics inference;               ///< 推理引擎指标快照
    std::array<StreamHealth, 6> streams;      ///< 6 路视频流的健康状态数组
    std::string details_json;                 ///< 详细信息 JSON 格式（预留扩展字段）
    std::int64_t timestamp_ms = 0;            ///< 报告生成时间戳（毫秒）

    /**
     * @brief 将报告转换为可读字符串格式
     * @return 格式化的多行文本报告
     */
    std::string toString() const;
};

/**
 * @class HealthSupervisor
 * @brief 统一健康监控系统
 *
 * 核心职责：
 * 1. 收集各子系统上报的指标数据
 * 2. 根据预设阈值评估系统健康状态
 * 3. 生成综合健康报告
 * 4. 在检测到异常时触发告警回调
 *
 * 设计特点：
 * - 线程安全：所有公开方法使用互斥锁保护共享状态
 * - 无锁查询：健康检查(check)期间允许继续更新数据
 * - 告警去重：相同或更低级别的告警不会重复触发
 * - 可配置阈值：运行时可调整各指标的警告和严重阈值
 *
 * @note 该类是监控系统的中心节点，需要定期调用 check() 方法执行健康检查
 */
class HealthSupervisor {
public:
    /// @brief 默认构造函数，初始化所有内部状态为默认值
    HealthSupervisor() = default;

    /**
     * @brief 更新 NPU 温控数据
     *
     * 由温度监控模块定期调用，上报 NPU 芯片的：
     * - 当前温度
     * - 节流等级
     * - 节流因子
     *
     * @param temperature NPU 温度（摄氏度）
     * @param level 节流等级：0=正常, 1=轻度, 2=中度, 3=重度
     * @param throttle_factor 节流因子：1.0=无节流，0.5=性能降半
     */
    void updateThermal(float temperature, int level, float throttle_factor) {
        std::lock_guard<std::mutex> lock(mutex_);
        system_metrics_.npu_temperature = temperature;      // 更新 NPU 温度
        system_metrics_.thermal_level = level;              // 更新节流等级
        system_metrics_.throttle_factor = throttle_factor;  // 更新节流因子
    }

    /**
     * @brief 更新系统内存数据
     *
     * 由内存监控模块定期调用，上报系统内存使用情况。
     *
     * @param usage_percent 内存使用率（百分比，0-100）
     * @param used_bytes 已使用内存大小（字节）
     */
    void updateMemory(float usage_percent, std::uint64_t used_bytes) {
        std::lock_guard<std::mutex> lock(mutex_);
        system_metrics_.memory_usage_percent = usage_percent;  // 更新内存使用率
        system_metrics_.memory_used_bytes = used_bytes;        // 更新已用内存字节数
    }

    /**
     * @brief 更新 CPU 使用率数据
     *
     * 由 CPU 监控模块定期调用，上报系统 CPU 负载。
     *
     * @param usage_percent CPU 使用率（百分比，0-100）
     */
    void updateCpu(float usage_percent) {
        std::lock_guard<std::mutex> lock(mutex_);
        system_metrics_.cpu_usage_percent = usage_percent;  // 更新 CPU 使用率
    }

    /**
     * @brief 更新推理引擎指标
     *
     * 由 NPU worker 或推理管理器定期调用，上报推理性能数据。
     *
     * @param fps 当前推理吞吐量（帧/秒）
     * @param avg_latency_ms 平均推理延迟（毫秒）
     * @param max_latency_ms 最大推理延迟（毫秒）
     * @param total 累计推理总次数
     * @param success_rate 推理成功率（0.0-1.0）
     */
    void updateInference(double fps, double avg_latency_ms, double max_latency_ms,
                       std::uint64_t total, float success_rate) {
        std::lock_guard<std::mutex> lock(mutex_);
        inference_metrics_.inference_fps = fps;                  // 更新推理帧率
        inference_metrics_.average_latency_ms = avg_latency_ms;  // 更新平均延迟
        inference_metrics_.max_latency_ms = max_latency_ms;      // 更新最大延迟
        inference_metrics_.total_inferences = total;             // 更新总推理次数
        inference_metrics_.success_rate = success_rate;          // 更新成功率
        inference_metrics_.metrics_available = true;             // 标记指标数据可用
    }

    /**
     * @brief 更新单路流的健康状态
     *
     * 由管线管理器或流加载器定期调用，上报指定流的运行状态。
     *
     * @param index 流索引（0-5），对应 6 路视频流
     * @param health 该流的健康状态数据
     *
     * @note 如果 index >= 6，调用将直接返回，不修改任何状态
     */
    void updateStreamHealth(std::size_t index, const StreamHealth& health) {
        if (index >= 6) return;                                  // 越界检查，防止数组越界
        std::lock_guard<std::mutex> lock(mutex_);
        streams_[index] = health;                                // 更新指定流的健康状态
    }

    /**
     * @brief 执行综合健康检查
     *
     * 遍历所有指标数据，根据预设阈值判断健康状态，生成完整报告。
     * 同时在检测到异常时触发告警回调。
     *
     * 检查维度包括：
     * - NPU 温度
     * - 内存使用率
     * - 推理延迟
     * - 推理成功率
     * - 各路队列深度
     * - 各路丢帧率
     *
     * @return HealthReport 包含各维度健康状态和系统指标的综合报告
     */
    HealthReport check();

    /**
     * @brief 获取上次生成的健康报告快照
     *
     * 返回最近一次 check() 调用生成的报告，用于：
     * - 快速查询当前状态（无需重新计算）
     * - 监控模块获取最新状态
     *
     * @return HealthReport 上次健康报告的副本
     */
    HealthReport lastReport() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return last_report_;  // 返回上次报告的副本（拷贝构造）
    }

    /**
     * @brief 设置告警回调函数
     *
     * 注册一个告警回调，当健康检查发现异常时会调用此回调。
     * 回调函数签名：void(HealthLevel level, const std::string& message)
     *
     * @param callback 告警回调函数，参数为告警级别和消息
     */
    void setAlertCallback(std::function<void(HealthLevel, const std::string&)> callback) {
        std::lock_guard<std::mutex> lock(mutex_);
        alert_callback_ = std::move(callback);  // 使用 std::move 避免不必要的拷贝
    }

    /**
     * @brief 健康检查阈值配置结构体
     *
     * 定义各指标的警告和严重阈值，用于判断是否触发告警。
     * 可在运行时通过 thresholds() 方法修改。
     */
    struct Thresholds {
        // ========== NPU 温度阈值 ==========
        float npu_temp_warning = 60.0f;    ///< NPU 温度警告阈值（摄氏度）
        float npu_temp_critical = 75.0f;   ///< NPU 温度严重阈值（摄氏度）

        // ========== 内存阈值 ==========
        float memory_warning = 80.0f;      ///< 内存使用率警告阈值（百分比）
        float memory_critical = 95.0f;     ///< 内存使用率严重阈值（百分比）

        // ========== 队列深度阈值 ==========
        float queue_depth_warning = 0.7f;  ///< 队列深度警告阈值（相对于上限的比例，0.7 = 70%）
        float queue_depth_critical = 0.9f; ///< 队列深度严重阈值（相对于上限的比例，0.9 = 90%）

        // ========== 推理延迟阈值 ==========
        double latency_warning_ms = 200.0;   ///< 平均延迟警告阈值（毫秒）
        double latency_critical_ms = 500.0;  ///< 平均延迟严重阈值（毫秒）

        // ========== 推理成功率阈值 ==========
        float success_rate_warning = 0.8f;  ///< 成功率警告阈值（80%）
        float success_rate_critical = 0.5f; ///< 成功率严重阈值（50%）

        // ========== 丢帧率阈值 ==========
        double stream_drop_rate_warning_fps = 1.0;   ///< 丢帧率警告阈值（帧/秒）
        double stream_drop_rate_critical_fps = 5.0;  ///< 丢帧率严重阈值（帧/秒）
        std::int64_t stream_drop_rate_min_window_ms = 1000;  ///< 丢帧率计算最小时间窗口（毫秒）
    };

    /// @brief 获取当前阈值配置的常量引用
    /// @return Thresholds 常量引用
    const Thresholds& thresholds() const { return thresholds_; }

    /// @brief 获取当前阈值配置的可变引用（用于运行时修改阈值）
    /// @return Thresholds 可变引用
    Thresholds& thresholds() { return thresholds_; }

private:
    /**
     * @struct StreamDropRateState
     * @brief 流丢帧率计算状态
     *
     * 用于计算滑动窗口内的丢帧率，需要记录：
     * - 上次记录时的丢帧累计数
     * - 上次记录时的时间戳
     * - 是否已完成初始化
     */
    struct StreamDropRateState {
        std::uint64_t dropped_frames = 0;  ///< 上次记录时的累计丢帧数
        std::int64_t timestamp_ms = 0;     ///< 上次记录时的时间戳（毫秒）
        bool initialized = false;          ///< 是否已初始化（用于处理首次计算）
    };

    /**
     * @brief 评估当前健康状态
     *
     * 内部方法，根据各指标数据和阈值生成 HealthStatus。
     * 检查所有维度并收集警告和严重问题。
     *
     * @return HealthStatus 包含评估结果的状态对象
     */
    HealthStatus evaluateHealth();

    /**
     * @brief 发送告警
     *
     * 内部方法，触发告警回调。
     * 实现告警去重逻辑：相同或更低级别的告警不会重复触发。
     *
     * @param level 告警级别
     * @param message 告警消息
     */
    void emitAlert(HealthLevel level, const std::string& message);

    /**
     * @brief 更新并计算单路流的丢帧率
     *
     * 内部方法，基于滑动窗口计算丢帧速率。
     * 使用时间差和丢帧差值计算当前丢帧速度（帧/秒）。
     *
     * @param index 流索引（0-5）
     * @param dropped_frames 当前累计丢帧数
     * @param now_ms 当前时间戳（毫秒）
     * @return double 当前丢帧率（帧/秒），如果时间窗口不足返回 0.0
     */
    double updateStreamDropRate(std::size_t index,
                                std::uint64_t dropped_frames,
                                std::int64_t now_ms);

    // ========== 私有成员变量 ==========

    mutable std::mutex mutex_;                                     ///< 保护共享状态的互斥锁
    SystemMetrics system_metrics_;                                 ///< 系统级指标（内存、CPU、NPU 温控）
    InferenceMetrics inference_metrics_;                           ///< 推理引擎指标
    std::array<StreamHealth, 6> streams_{};                        ///< 6 路视频流的健康状态数组
    std::array<StreamDropRateState, 6> stream_drop_rate_states_{};///< 丢帧率计算状态数组
    HealthReport last_report_{};                                   ///< 上次生成的健康报告快照
    Thresholds thresholds_{};                                      ///< 健康检查阈值配置
    std::function<void(HealthLevel, const std::string&)> alert_callback_;  ///< 告警回调函数
    HealthLevel last_alert_level_ = HealthLevel::Unknown;          ///< 上次告警级别（用于去重）
};

} // namespace monitoring
