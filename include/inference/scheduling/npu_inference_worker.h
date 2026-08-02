/**
 * @file npu_inference_worker.h
 * @brief NPU 推理 Worker
 *
 * 从调度器获取任务、执行 RKNN 推理并发布结果。
 * 使用 runtime_statistics.h 中的统一统计基类。
 *
 * 设计模式：
 * - 生产者-消费者模式：外部通过 submit() 提交任务，Worker 消费执行
 * - 单线程模型：避免多线程竞争 NPU 硬件资源
 * - 条件变量唤醒：空闲时休眠，有任务时唤醒，低资源占用
 *
 * 线程安全：
 * - 使用 mutex 保护生命周期状态
 * - 使用原子变量保护运行状态
 * - 统计数组使用 atomic 操作
 *
 * 异常处理：
 * - 执行器异常由 Worker 捕获并记录
 * - 不会导致 Worker 崩溃
 * - 支持从工作线程内部调用 stop()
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
 * @brief NPU 推理 Worker 配置
 *
 * 用于配置 Worker 的运行时行为参数。
 */
struct NpuInferenceWorkerConfig {
    std::uint32_t maximum_idle_wait_ms = 100;  ///< 空闲时最大等待时间（毫秒）
                                                ///< 控制 Worker 无任务时的休眠时长
                                                ///< 建议范围：50~1000ms
};

/**
 * @brief 单任务推理统计
 *
 * 按流和任务类型细分的推理统计信息。
 * 用于分析不同场景下的推理性能。
 *
 * 统计周期：
 * - first_completed_ns: 首次完成时间戳（只设置一次）
 * - last_completed_ns: 最近完成时间戳（每次更新）
 * - attempts/successes/failures: 累计计数
 */
struct NpuInferenceTaskStats {
    std::uint64_t attempts = 0;           ///< 任务尝试次数，包括成功和失败
    std::uint64_t successes = 0;          ///< 推理成功次数（executor 返回 true）
    std::uint64_t failures = 0;           ///< 推理失败次数（executor 返回 false 或异常）
    std::uint64_t published = 0;          ///< 结果发布成功次数
    std::uint64_t publish_rejections = 0; ///< 结果发布被拒绝次数（结果过期或队列满）
    std::int64_t first_completed_ns = 0;  ///< 首次任务完成时间（单调时钟，纳秒）
    std::int64_t last_completed_ns = 0;   ///< 最近任务完成时间（单调时钟，纳秒）
    std::int64_t last_execution_us = 0;   ///< 最近一次执行耗时（微秒）
};

/**
 * @brief 任务统计数组大小常量
 *
 * 6 路视频流 × 4 种任务类型 = 24 个独立统计槽位
 * 每个槽位独立统计，便于细粒度性能分析
 */
inline constexpr std::size_t kNpuInferenceTaskStatsCount =
    kStreamCount * kInferenceTaskClassesPerStream;

/**
 * @brief NPU 推理 Worker 只读统计快照
 *
 * 快照用于外部模块读取统计信息。
 * 设计原则：快照只包含普通值，可安全按值返回；
 * 运行态原子计数器由 Worker 内部持有。
 *
 * 统计分类：
 * - 通用统计：submitted, executed, published 等
 * - 错误统计：execution_failures, executor_exceptions, publish_rejections
 * - 性能统计：execution_latency, last_execution_us, maximum_execution_us
 * - 心跳：last_heartbeat_ns（用于检测 Worker 是否存活）
 * - 任务统计：task_stats 数组（6路 × 4类）
 */
struct NpuInferenceWorkerStats {
    std::uint64_t submitted = 0;           ///< 已提交任务总数（进入调度器）
    std::uint64_t executed = 0;            ///< 已执行任务总数（Worker 取出的任务）
    std::uint64_t execution_failures = 0;  ///< 推理执行失败次数（executor 返回 false）
    std::uint64_t executor_exceptions = 0; ///< 执行器异常次数（异常被捕获）
    std::uint64_t published = 0;           ///< 结果发布成功次数
    std::uint64_t publish_rejections = 0;  ///< 结果发布被拒绝次数
    monitoring::LatencyStatsSnapshot execution_latency;  ///< 执行延迟统计快照
    std::int64_t last_execution_us = 0;    ///< 最近一次执行耗时（微秒）
    std::int64_t maximum_execution_us = 0; ///< 历史最大执行耗时（微秒）
    std::int64_t last_heartbeat_ns = 0;    ///< 最近心跳时间（单调时钟，纳秒）
                                            ///< 用于外部监控检测 Worker 存活状态
    std::array<NpuInferenceTaskStats, kNpuInferenceTaskStatsCount> task_stats{};  ///< 任务统计数组
                                            ///< 索引 = stream_index * 4 + task_class - 1
};

/**
 * @brief NPU 推理 Worker
 *
 * 核心职责：
 * - 从调度器获取就绪的推理任务
 * - 调用 Executor 执行 RKNN 推理（实际是 InferenceService）
 * - 将检测结果发布到 ResultStore
 * - 收集性能统计信息
 *
 * 工作线程模型：
 * - 单线程循环（workerLoop），避免多线程竞争 NPU 硬件
 * - 线程名称设置为 "npu-infer"（方便调试）
 * - 使用条件变量实现高效等待
 *
 * 执行流程：
 * 1. scheduler->tryTake() 从调度器取出就绪任务
 * 2. executor_(job, detections) 调用 RKNN 执行推理
 * 3. result_store->publish() 发布检测结果
 * 4. 记录执行时间和统计信息
 *
 * 生命周期管理：
 * - 支持从工作线程内部调用 stop()（安全处理）
 * - 双重检查运行状态（取任务前、执行前）
 * - 停止时清空调度器，防止悬空任务
 */
class NpuInferenceWorker {
public:
    /**
     * @brief 推理执行器类型
     *
     * 执行器是实际执行 RKNN 推理的回调函数。
     * 由 InferenceService 实现，接收任务和结果引用。
     *
     * @param job 推理任务引用（包含输入帧和元数据）
     * @param detections 检测结果输出引用
     * @return true 表示推理成功，false 表示失败
     */
    using Executor = std::function<bool(
        InferenceJob&,
        detect_result_group_t&)>;

    NpuInferenceWorker() = default;        ///< 默认构造函数
    ~NpuInferenceWorker();                 ///< 析构函数，自动调用 stop()

    // 禁用拷贝构造和拷贝赋值，防止资源重复管理
    NpuInferenceWorker(const NpuInferenceWorker&) = delete;
    NpuInferenceWorker& operator=(const NpuInferenceWorker&) = delete;

    /**
     * @brief 启动 Worker
     * @param scheduler 调度器指针，不能为空
     * @param result_store 结果存储指针，不能为空
     * @param executor 推理执行器回调，不能为空
     * @param config Worker 配置参数，使用默认值
     * @return true 启动成功，false 启动失败（参数无效或已在运行）
     *
     * 启动流程：
     * 1. 参数校验：所有指针必须有效，配置参数必须在合理范围
     * 2. 互斥锁保护：防止并发启动
     * 3. 清空调度器：确保干净的开始状态
     * 4. 创建工作线程：开始执行 workerLoop
     *
     * @note 如果 Worker 已在运行，直接返回 true
     */
    bool start(
        InferenceScheduler* scheduler,  ///< 调度器指针
        ResultStore* result_store,      ///< 结果存储指针
        Executor executor,              ///< 推理执行器回调
        const NpuInferenceWorkerConfig& config = {});

    /**
     * @brief 停止 Worker
     *
     * 安全停止 Worker，释放所有资源。
     * 支持从工作线程内部调用（自停止）。
     *
     * 停止流程：
     * 1. 设置停止标志
     * 2. 唤醒工作线程（notify_all）
     * 3. 等待工作线程结束
     * 4. 清空调度器（防止悬空任务）
     * 5. 清理资源引用
     */
    void stop();

    /**
     * @brief 提交推理任务
     * @param job 待提交的推理任务（移动语义）
     * @param now_mono_ns 当前时间（单调时钟，纳秒）
     * @return 提交状态：Added（新增）、Replaced（替换）、RejectedStopped（已停止）等
     *
     * 提交流程：
     * 1. 检查运行状态
     * 2. 调用调度器 submit()
     * 3. 如果成功，唤醒工作线程
     * 4. 更新统计信息
     */
    SchedulerSubmitStatus submit(
        InferenceJob job,
        std::int64_t now_mono_ns);

    /**
     * @brief 检查 Worker 是否运行中
     * @return true 表示正在运行，false 表示已停止
     *
     * 使用原子操作，无锁读取。
     */
    bool running() const {
        return running_.load(std::memory_order_acquire);
    }

    /**
     * @brief 获取统计快照
     * @return 只读的统计信息快照
     *
     * 用于外部监控和诊断。
     * 快照是瞬间状态，可能不反映实时变化。
     */
    NpuInferenceWorkerStats statsSnapshot() const;

private:
    /**
     * @brief 获取当前单调时钟时间
     * @return 当前时间（单调时钟，纳秒）
     */
    static std::int64_t monotonicNowNs();

    /**
     * @brief 计算任务统计索引
     * @param stream_id 流标识
     * @param task_class 任务类型
     * @return 统计数组索引，超出范围返回 kNpuInferenceTaskStatsCount
     *
     * 索引计算公式：stream_index * kInferenceTaskClassesPerStream + (task_class - 1)
     */
    static std::size_t taskStatsIndex(
        StreamId stream_id,
        InferenceTaskClass task_class);

    /**
     * @brief 信号唤醒工作线程
     * @param notify_all true 唤醒所有等待者，false 只唤醒一个
     *
     * 递增 wake_sequence_ 打破等待条件，然后通知条件变量。
     */
    void signalWake(bool notify_all);

    /**
     * @brief Worker 主循环
     *
     * 工作线程的入口函数。
     *
     * 循环逻辑：
     * 1. 从调度器 tryTake() 获取任务
     * 2. 如果获取到任务，执行 execute()
     * 3. 如果没有任务，计算等待时间并休眠
     * 4. 等待条件变量被唤醒（signalWake 或超时）
     * 5. 检查运行状态，继续循环或退出
     *
     * 线程名称：设置为 "npu-infer"（方便调试和监控）
     */
    void workerLoop();

    /**
     * @brief 执行单个推理任务
     * @param job 推理任务
     *
     * 执行流程：
     * 1. 记录任务尝试次数
     * 2. 调用 executor_ 执行推理
     * 3. 捕获异常并记录
     * 4. 记录执行时间和统计
     * 5. 发布结果到 ResultStore
     * 6. 更新成功/失败统计
     */
    void execute(InferenceJob job);

    /**
     * @brief 重置所有统计计数器
     *
     * 包括 Worker 统计和任务统计。
     * 在 start() 时调用。
     */
    void resetStats();

    mutable std::mutex lifecycle_mutex_;  ///< 生命周期互斥锁，保护 start/stop 等操作
    std::mutex wake_mutex_;               ///< 唤醒互斥锁，保护 wake_sequence_
    std::condition_variable wake_cv_;     ///< 唤醒条件变量，用于工作线程休眠/唤醒
    std::thread worker_;                  ///< 工作线程句柄
    InferenceScheduler* scheduler_ = nullptr;  ///< 调度器指针（不拥有）
    ResultStore* result_store_ = nullptr;      ///< 结果存储指针（不拥有）
    Executor executor_;                   ///< 推理执行器回调
    NpuInferenceWorkerConfig config_{};   ///< Worker 配置
    std::atomic<bool> running_{false};    ///< 运行状态标志（原子操作）
    bool stopping_ = false;               ///< 停止标志（非原子，仅在 lifecycle_mutex 下访问）
    std::uint64_t wake_sequence_ = 0;     ///< 唤醒序列号，用于打破条件变量等待

    // Worker 级统计（使用统一的统计基类）
    monitoring::WorkerStats worker_stats_{};  ///< Worker 通用统计（submitted/executed/success_rate 等）
    monitoring::LatencyStats worker_latency_{};  ///< 执行延迟统计（last/max/avg）
    monitoring::AtomicCounter executor_exceptions_{};  ///< 执行器异常计数器
    std::atomic<std::int64_t> last_heartbeat_ns_{0};  ///< 最近心跳时间（单调时钟，纳秒）

    // 任务级统计（6路 × 4类 = 24 个独立计数器）
    std::array<std::atomic<std::uint64_t>, kNpuInferenceTaskStatsCount> task_attempts_{};  ///< 尝试次数
    std::array<std::atomic<std::uint64_t>, kNpuInferenceTaskStatsCount> task_successes_{};  ///< 成功次数
    std::array<std::atomic<std::uint64_t>, kNpuInferenceTaskStatsCount> task_failures_{};  ///< 失败次数
    std::array<std::atomic<std::uint64_t>, kNpuInferenceTaskStatsCount> task_published_{};  ///< 发布成功次数
    std::array<std::atomic<std::uint64_t>, kNpuInferenceTaskStatsCount> task_publish_rejections_{};  ///< 发布拒绝次数
    std::array<std::atomic<std::int64_t>, kNpuInferenceTaskStatsCount> task_first_completed_ns_{};  ///< 首次完成时间
    std::array<std::atomic<std::int64_t>, kNpuInferenceTaskStatsCount> task_last_completed_ns_{};  ///< 最近完成时间
    std::array<std::atomic<std::int64_t>, kNpuInferenceTaskStatsCount> task_last_execution_us_{};  ///< 最近执行耗时
};

}  // namespace pipeline
