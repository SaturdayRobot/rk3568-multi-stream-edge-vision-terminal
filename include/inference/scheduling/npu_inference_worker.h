/**
 * @file npu_inference_worker.h
 * @brief NPU 推理 Worker
 *
 * 从调度器获取任务、执行 RKNN 推理并发布结果。
 * 使用 runtime_statistics.h 中的统一统计基类。
 */

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>

#include "inference/scheduling/inference_scheduler.h"
#include "inference/results/result_store.h"
#include "monitoring/runtime_statistics.h"

namespace pipeline {

/**
 * @brief NPU推理Worker配置
 */
struct NpuInferenceWorkerConfig {
    std::uint32_t maximum_idle_wait_ms = 100;  // 空闲最大等待时间（毫秒）
};

/**
 * @brief 单任务推理统计
 */
struct NpuInferenceTaskStats {
    std::uint64_t attempts = 0;           // 尝试次数
    std::uint64_t successes = 0;          // 成功次数
    std::uint64_t failures = 0;           // 失败次数
    std::uint64_t published = 0;          // 发布成功次数
    std::uint64_t publish_rejections = 0; // 发布拒绝次数
    std::int64_t first_completed_ns = 0;  // 首次完成时间
    std::int64_t last_completed_ns = 0;   // 最近完成时间
    std::int64_t last_execution_us = 0;   // 最近执行耗时
};

inline constexpr std::size_t kNpuInferenceTaskStatsCount =
    kStreamCount * kInferenceTaskClassesPerStream;  // 统计任务数 = 6路 × 4类

/**
 * @brief NPU推理Worker只读统计快照
 *
 * 快照只包含普通值，可安全按值返回；运行态原子计数器由 Worker 内部持有。
 */
struct NpuInferenceWorkerStats {
    std::uint64_t submitted = 0;           // 已提交任务数
    std::uint64_t executed = 0;            // 已执行任务数
    std::uint64_t execution_failures = 0;  // 执行失败数
    std::uint64_t executor_exceptions = 0; // 执行器异常数
    std::uint64_t published = 0;           // 发布成功数
    std::uint64_t publish_rejections = 0;  // 发布拒绝数
    monitoring::LatencyStatsSnapshot execution_latency; // 执行延迟统计
    std::int64_t last_execution_us = 0;
    std::int64_t maximum_execution_us = 0;
    std::int64_t last_heartbeat_ns = 0;           // 最近心跳时间
    std::array<NpuInferenceTaskStats, kNpuInferenceTaskStatsCount> task_stats{};  // 任务统计数组
};

/**
 * @brief NPU推理Worker
 *
 * 核心职责：
 * - 从调度器获取推理任务
 * - 执行RKNN推理（通过executor回调）
 * - 发布结果到ResultStore
 * - 收集性能统计
 */
class NpuInferenceWorker {
public:
    // 推理执行器：接收任务和检测结果引用，返回是否成功
    using Executor = std::function<bool(
        InferenceJob&,
        detect_result_group_t&)>;

    NpuInferenceWorker() = default;
    ~NpuInferenceWorker();

    NpuInferenceWorker(const NpuInferenceWorker&) = delete;  // 禁用拷贝
    NpuInferenceWorker& operator=(const NpuInferenceWorker&) = delete;

    // 启动Worker
    bool start(
        InferenceScheduler* scheduler,  // 调度器指针
        ResultStore* result_store,       // 结果存储指针
        Executor executor,               // 推理执行器
        const NpuInferenceWorkerConfig& config = {});
    void stop();  // 停止Worker

    // 提交推理任务
    SchedulerSubmitStatus submit(
        InferenceJob job,
        std::int64_t now_mono_ns);

    bool running() const {  // 检查是否运行中
        return running_.load(std::memory_order_acquire);
    }
    NpuInferenceWorkerStats statsSnapshot() const;  // 获取统计快照

private:
    static std::int64_t monotonicNowNs();  // 获取当前单调时钟时间
    static std::size_t taskStatsIndex(  // 计算任务统计索引
        StreamId stream_id,
        InferenceTaskClass task_class);
    void signalWake(bool notify_all);  // 信号唤醒Worker线程
    void workerLoop();  // Worker主循环
    void execute(InferenceJob job);  // 执行单个任务
    void resetStats();  // 重置统计

    mutable std::mutex lifecycle_mutex_;  // 生命周期锁
    std::mutex wake_mutex_;               // 唤醒锁
    std::condition_variable wake_cv_;     // 唤醒条件变量
    std::thread worker_;                  // Worker线程
    InferenceScheduler* scheduler_ = nullptr;  // 调度器指针
    ResultStore* result_store_ = nullptr;       // 结果存储指针
    Executor executor_;                   // 推理执行器
    NpuInferenceWorkerConfig config_{};   // 配置
    std::atomic<bool> running_{false};    // 运行状态标志
    bool stopping_ = false;               // 停止标志
    std::uint64_t wake_sequence_ = 0;     // 唤醒序列号

    // Worker 统计（使用统一的 WorkerStats）
    monitoring::WorkerStats worker_stats_{};
    monitoring::LatencyStats worker_latency_{};  // Worker 执行延迟
    monitoring::AtomicCounter executor_exceptions_{};
    std::atomic<std::int64_t> last_heartbeat_ns_{0};

    // 按流和任务类型统计（6路 × 4类）
    std::array<std::atomic<std::uint64_t>, kNpuInferenceTaskStatsCount> task_attempts_{};
    std::array<std::atomic<std::uint64_t>, kNpuInferenceTaskStatsCount> task_successes_{};
    std::array<std::atomic<std::uint64_t>, kNpuInferenceTaskStatsCount> task_failures_{};
    std::array<std::atomic<std::uint64_t>, kNpuInferenceTaskStatsCount> task_published_{};
    std::array<std::atomic<std::uint64_t>, kNpuInferenceTaskStatsCount> task_publish_rejections_{};
    std::array<std::atomic<std::int64_t>, kNpuInferenceTaskStatsCount> task_first_completed_ns_{};
    std::array<std::atomic<std::int64_t>, kNpuInferenceTaskStatsCount> task_last_completed_ns_{};
    std::array<std::atomic<std::int64_t>, kNpuInferenceTaskStatsCount> task_last_execution_us_{};
};

}  // namespace pipeline
