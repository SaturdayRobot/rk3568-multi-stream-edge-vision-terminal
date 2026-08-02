/**
 * @file npu_inference_worker.cpp
 * @brief NPU 推理工作线程实现
 *
 * 核心职责：
 * - 运行专用工作线程，从 Scheduler 取出推理任务并执行
 * - 调用 Executor（实际是 InferenceService）执行 RKNN 推理
 * - 将推理结果发布到 ResultStore
 *
 * 工作线程模型：
 * - 单线程循环（workerLoop），避免多线程竞争 NPU 硬件
 * - 线程名称设置为 "npu-infer"（方便调试）
 * - 使用条件变量实现高效等待（有任务时立即唤醒，无任务时休眠）
 *
 * 执行流程：
 * 1. tryTake() 从调度器取出一个就绪任务
 * 2. executor_(job, detections) 调用 RKNN 执行推理
 * 3. 记录执行时间和统计信息
 * 4. result_store_->publish() 发布检测结果
 *
 * 生命周期管理：
 * - 支持从工作线程内部调用 stop()（安全处理）
 * - 双重检查运行状态（取任务前、执行前）
 * - 停止时清空调度器，防止悬空任务
 *
 * 统计指标：
 * - submitted: 提交数
 * - executed: 执行数
 * - execution_failures: 执行失败数
 * - published: 成功发布数
 * - 每路流每个任务类独立统计
 */

#include "inference/scheduling/npu_inference_worker.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <utility>

#include <pthread.h>

namespace pipeline {

NpuInferenceWorker::~NpuInferenceWorker() {
    stop();  // 析构时确保停止工作线程，释放资源
}

bool NpuInferenceWorker::start(
    InferenceScheduler* scheduler,
    ResultStore* result_store,
    Executor executor,
    const NpuInferenceWorkerConfig& config) {
    // 参数校验：所有指针必须有效，配置参数必须在合理范围
    if (!scheduler ||
        !result_store ||
        !executor ||
        config.maximum_idle_wait_ms == 0 ||  // 必须大于 0
        config.maximum_idle_wait_ms > 1000 ||  // 最大不超过 1 秒
        !scheduler->running()) {  // 调度器必须正在运行
        return false;
    }

    std::lock_guard<std::mutex> lock(lifecycle_mutex_);  // 互斥锁保护启动过程
    if (stopping_) return false;  // 正在停止中，拒绝新启动
    if (running_.load(std::memory_order_acquire)) return true;  // 已在运行，直接返回成功
    if (worker_.joinable()) return false;  // 线程未分离，无法重用

    scheduler->clear();  // 清空调度器，确保干净的开始状态
    scheduler_ = scheduler;
    result_store_ = result_store;
    executor_ = std::move(executor);  // 移动语义转移执行器所有权
    config_ = config;
    resetStats();  // 重置所有统计计数器
    {
        std::lock_guard<std::mutex> wake_lock(wake_mutex_);
        wake_sequence_ = 0;  // 重置唤醒序列号
    }
    running_.store(true, std::memory_order_release);  // 设置运行标志
    try {
        worker_ = std::thread(&NpuInferenceWorker::workerLoop, this);  // 创建工作线程
    } catch (...) {  // 捕获线程创建失败
        running_.store(false, std::memory_order_release);  // 回滚运行标志
        executor_ = {};  // 清理执行器
        result_store_ = nullptr;  // 清空指针
        scheduler_ = nullptr;
        return false;
    }
    return true;
}

void NpuInferenceWorker::stop() {
    std::thread worker_to_join;  // 待 join 的工作线程
    InferenceScheduler* scheduler_to_clear = nullptr;  // 待清空的调度器
    bool called_from_worker = false;  // 是否从工作线程内部调用（自停止）
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (stopping_) return;  // 防止重复停止
        // 检测是否从工作线程内部调用（自停止场景）
        if (worker_.joinable() &&
            worker_.get_id() == std::this_thread::get_id()) {
            running_.store(false, std::memory_order_release);  // 只设置标志，不 join 自己
            called_from_worker = true;
        } else {
            // 外部调用：正常停止流程
            if (!running_.exchange(false, std::memory_order_acq_rel) &&  // 原子设置 false 并返回旧值
                !worker_.joinable()) {  // 已停止且无线程可 join
                return;
            }
            stopping_ = true;  // 设置停止标志
            scheduler_to_clear = scheduler_;  // 记录待清空的调度器
            worker_to_join = std::move(worker_);  // 转移线程所有权
        }
    }
    signalWake(true);  // 唤醒工作线程（notify_all），使其检查停止标志
    if (called_from_worker) return;  // 自停止：已在工作线程中，直接返回
    if (worker_to_join.joinable()) worker_to_join.join();  // 等待工作线程结束
    if (scheduler_to_clear) scheduler_to_clear->clear();  // 清空调度器，防止悬空任务
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        executor_ = {};  // 清理执行器
        result_store_ = nullptr;  // 清空指针
        scheduler_ = nullptr;
        stopping_ = false;  // 重置停止标志
    }
}

SchedulerSubmitStatus NpuInferenceWorker::submit(
    InferenceJob job,
    std::int64_t now_mono_ns) {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);  // 保护运行状态检查
    if (!running_.load(std::memory_order_acquire) ||  // 检查是否运行中
        !scheduler_) {  // 检查调度器是否存在
        return SchedulerSubmitStatus::RejectedStopped;  // 已停止，拒绝提交
    }
    // 提交任务到调度器（使用移动语义避免复制）
    const auto status =
        scheduler_->submit(std::move(job), now_mono_ns);
    // 如果成功提交（新增或替换），唤醒工作线程并更新统计
    if (status == SchedulerSubmitStatus::Added ||
        status == SchedulerSubmitStatus::Replaced) {
        worker_stats_.submitted.inc();  // 原子递增已提交计数器
        signalWake(false);  // 唤醒工作线程（有新任务）
    }
    return status;  // 返回调度器的实际状态
}

NpuInferenceWorkerStats NpuInferenceWorker::statsSnapshot() const {
    NpuInferenceWorkerStats stats;  // 创建快照结构体
    // Worker 级统计（使用统一的 WorkerStats 基类）
    stats.submitted = worker_stats_.submitted.value();  // 已提交任务总数
    stats.executed = worker_stats_.executed.value();  // 已执行任务总数
    stats.execution_failures = worker_stats_.execution_failures.value();  // 执行失败次数
    stats.executor_exceptions = executor_exceptions_.value();  // 执行器异常次数
    stats.published = worker_stats_.published.value();  // 发布成功次数
    stats.publish_rejections = worker_stats_.publish_rejections.value();  // 发布被拒绝次数
    stats.last_execution_us = worker_latency_.last_us();  // 最近一次执行耗时
    stats.maximum_execution_us = worker_latency_.max_us();  // 历史最大执行耗时
    stats.last_heartbeat_ns =
        last_heartbeat_ns_.load(std::memory_order_relaxed);  // 最近心跳时间（用于存活检测）
    // 执行延迟统计快照（包含 min/max/avg/p50/p90/p99 等百分位数）
    stats.execution_latency = worker_latency_.snapshot();

    // 任务级统计（6路 × 4类 = 24 个独立计数器）
    for (std::size_t i = 0; i < kNpuInferenceTaskStatsCount; ++i) {
        auto& task = stats.task_stats[i];  // 获取任务统计引用
        task.attempts = task_attempts_[i].load(std::memory_order_relaxed);  // 尝试次数
        task.successes = task_successes_[i].load(std::memory_order_relaxed);  // 成功次数
        task.failures = task_failures_[i].load(std::memory_order_relaxed);  // 失败次数
        task.published = task_published_[i].load(std::memory_order_relaxed);  // 发布成功次数
        task.publish_rejections =
            task_publish_rejections_[i].load(std::memory_order_relaxed);  // 发布拒绝次数
        task.first_completed_ns =
            task_first_completed_ns_[i].load(std::memory_order_relaxed);  // 首次完成时间
        task.last_completed_ns =
            task_last_completed_ns_[i].load(std::memory_order_relaxed);  // 最近完成时间
        task.last_execution_us =
            task_last_execution_us_[i].load(std::memory_order_relaxed);  // 最近执行耗时
    }
    return stats;  // 返回快照（按值返回，调用者获得独立副本）
}

std::int64_t NpuInferenceWorker::monotonicNowNs() {
    // 使用 steady_clock 获取单调时钟时间（不受系统时间调整影响）
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::size_t NpuInferenceWorker::taskStatsIndex(
    StreamId stream_id,
    InferenceTaskClass task_class) {
    // 获取流索引，无效流返回超出范围的索引
    const auto idx = streamIndex(stream_id);
    if (!idx || !isValidInferenceTaskClass(task_class)) {
        return kNpuInferenceTaskStatsCount;  // 超出范围，表示无效
    }
    // 计算任务类型偏移（枚举值从 1 开始，0 是 Invalid）
    const auto task_offset = static_cast<std::size_t>(task_class) - 1;
    if (task_offset >= kInferenceTaskClassesPerStream) {
        return kNpuInferenceTaskStatsCount;  // 超出范围，表示无效
    }
    // 索引计算：stream_index * 每流任务数 + task_offset
    // 例如：stream=2, task=Ppe(2) -> idx = 2, offset = 1 -> 2*4+1 = 9
    return (*idx * kInferenceTaskClassesPerStream) + task_offset;
}

void NpuInferenceWorker::signalWake(bool notify_all) {
    {
        std::lock_guard<std::mutex> lock(wake_mutex_);  // 保护 wake_sequence_
        ++wake_sequence_;  // 递增序列号，打破条件变量的等待条件
    }
    // notify_all: 停止时唤醒所有等待者
    // notify_one: 有新任务时唤醒一个等待者
    if (notify_all) {
        wake_cv_.notify_all();
    } else {
        wake_cv_.notify_one();
    }
}

void NpuInferenceWorker::workerLoop() {
    pthread_setname_np(pthread_self(), "npu-infer");  // 设置线程名称（方便调试和监控）
    while (running_.load(std::memory_order_acquire)) {  // 主循环：运行标志为真时继续
        std::uint64_t observed_wake = 0;
        {
            std::lock_guard<std::mutex> wake_lock(wake_mutex_);
            observed_wake = wake_sequence_;  // 记录当前唤醒序列号
        }
        const std::int64_t now_ns = monotonicNowNs();  // 获取当前时间
        last_heartbeat_ns_.store(now_ns, std::memory_order_relaxed);  // 更新心跳时间

        InferenceJob job;  // 声明任务变量（用于接收取出的任务）
        const auto take_status =
            scheduler_->tryTake(now_ns, job);  // 尝试从调度器取出一个就绪任务
        if (take_status == SchedulerTakeStatus::Taken) {  // 成功取出任务
            if (!running_.load(std::memory_order_acquire)) break;  // 双重检查运行状态
            execute(std::move(job));  // 执行推理任务（移动语义避免复制）
            continue;  // 继续下一轮循环
        }
        if (take_status == SchedulerTakeStatus::Stopped) break;  // 调度器已停止，退出循环

        // 计算等待时间：无任务时的休眠时长
        std::chrono::nanoseconds wait_duration =
            std::chrono::milliseconds(config_.maximum_idle_wait_ms);  // 默认最大等待时间
        if (take_status == SchedulerTakeStatus::NotReady) {  // 有任务但未到释放时间
            const std::int64_t next_release =
                scheduler_->nextReleaseNs();  // 获取下一个任务的释放时间
            const std::int64_t remaining_ns =
                std::max<std::int64_t>(0, next_release - now_ns);  // 计算剩余等待时间（非负）
            // 取较小值：不超过配置的最大等待时间
            wait_duration = std::min(
                wait_duration,
                std::chrono::nanoseconds(remaining_ns));
        }

        // 使用条件变量实现高效等待（有任务时立即唤醒，无任务时休眠）
        std::unique_lock<std::mutex> wake_lock(wake_mutex_);
        wake_cv_.wait_for(
            wake_lock, wait_duration,  // 等待指定时长或被唤醒
            [this, observed_wake] {  // 唤醒条件：运行状态改变或唤醒序列号改变
                return !running_.load(std::memory_order_acquire) ||
                       wake_sequence_ != observed_wake;
            });
    }
    running_.store(false, std::memory_order_release);  // 退出循环时重置运行标志
}

void NpuInferenceWorker::execute(InferenceJob job) {
    // 计算任务统计索引：用于按流和任务类型细分的性能统计
    const auto task_index = taskStatsIndex(job.stream_id, job.task_class);
    const bool has_task_stats = task_index < kNpuInferenceTaskStatsCount;  // 是否有效索引
    if (has_task_stats) {
        task_attempts_[task_index].fetch_add(1, std::memory_order_relaxed);  // 记录尝试次数
    }

    const auto started = std::chrono::steady_clock::now();  // 记录开始时间
    detect_result_group_t detections{};  // 检测结果输出缓冲区（初始化为空）
    bool success = false;  // 执行结果标志
    try {
        // 调用推理执行器（实际是 InferenceService 的推理回调）
        success = executor_(job, detections);
    } catch (const std::exception&) {
        executor_exceptions_.inc();  // 记录标准异常
    } catch (...) {
        executor_exceptions_.inc();  // 记录其他异常（包括 C 风格异常）
    }

    const auto finished = std::chrono::steady_clock::now();  // 记录结束时间
    // 计算执行耗时（微秒）
    const std::int64_t elapsed_us =
        std::chrono::duration_cast<std::chrono::microseconds>(
            finished - started).count();

    // 使用统一的统计基类记录执行次数和延迟
    worker_stats_.executed.inc();  // 递增已执行计数器
    worker_latency_.record(elapsed_us);  // 记录执行延迟（用于百分位数统计）

    // 向调度器报告执行时间（用于优化调度策略和超时判断）
    if (scheduler_) {
        scheduler_->recordExecutionTime(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                finished.time_since_epoch()).count(),
            static_cast<std::uint64_t>(std::max<std::int64_t>(0, elapsed_us)));
    }

    // 执行失败路径
    if (!success) {
        worker_stats_.execution_failures.inc();  // 递增执行失败计数器
        worker_stats_.success_rate.record_failure();  // 记录失败（用于成功率统计）
        if (has_task_stats) {
            task_failures_[task_index].fetch_add(1, std::memory_order_relaxed);  // 记录失败次数
            task_last_completed_ns_[task_index].store(  // 记录完成时间（即使失败也算完成）
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    finished.time_since_epoch()).count(),
                std::memory_order_relaxed);
            task_last_execution_us_[task_index].store(  // 记录执行耗时
                elapsed_us,
                std::memory_order_relaxed);
        }
        return;  // 失败路径结束，不发布结果
    }

    // 执行成功路径
    worker_stats_.success_rate.record_success();  // 记录成功（用于成功率统计）

    const std::int64_t completed_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            finished.time_since_epoch()).count();  // 完成时间（单调时钟，纳秒）
    if (has_task_stats) {
        task_successes_[task_index].fetch_add(1, std::memory_order_relaxed);  // 记录成功次数
        // 使用 compare_exchange_strong 确保只设置一次首次完成时间
        std::int64_t first_completed = 0;
        task_first_completed_ns_[task_index].compare_exchange_strong(
            first_completed,  // expected：期望的当前值
            completed_ns,  // desired：期望的新值
            std::memory_order_relaxed,  // success memory order
            std::memory_order_relaxed);  // failure memory order
        task_last_completed_ns_[task_index].store(  // 更新最近完成时间
            completed_ns,
            std::memory_order_relaxed);
        task_last_execution_us_[task_index].store(  // 更新最近执行耗时
            elapsed_us,
            std::memory_order_relaxed);
    }
    // 发布检测结果到 ResultStore
    const auto publish_status =
        result_store_->publish(job, detections, completed_ns);
    if (publish_status == ResultPublishStatus::Published ||  // 新发布成功
        publish_status == ResultPublishStatus::ReplacedLatest) {  // 替换最新结果成功
        worker_stats_.published.inc();  // 递增发布成功计数器
        if (has_task_stats) {
            task_published_[task_index].fetch_add(1, std::memory_order_relaxed);  // 记录发布成功
        }
    } else {  // 发布被拒绝（结果过期或队列满）
        worker_stats_.publish_rejections.inc();  // 递增发布拒绝计数器
        if (has_task_stats) {
            task_publish_rejections_[task_index].fetch_add(  // 记录发布拒绝
                1,
                std::memory_order_relaxed);
        }
    }
}

void NpuInferenceWorker::resetStats() {
    // 重置 Worker 级统计（使用统一的统计基类）
    worker_stats_.reset();  // 重置 submitted/executed/success_rate 等计数器
    worker_latency_.reset();  // 重置延迟统计（min/max/avg 和百分位数直方图）
    executor_exceptions_.reset();  // 重置执行器异常计数器
    last_heartbeat_ns_.store(0, std::memory_order_relaxed);  // 重置心跳时间

    // 重置任务级统计数组（6路 × 4类 = 24 个计数器）
    for (std::size_t i = 0; i < kNpuInferenceTaskStatsCount; ++i) {
        task_attempts_[i].store(0, std::memory_order_relaxed);  // 尝试次数归零
        task_successes_[i].store(0, std::memory_order_relaxed);  // 成功次数归零
        task_failures_[i].store(0, std::memory_order_relaxed);  // 失败次数归零
        task_published_[i].store(0, std::memory_order_relaxed);  // 发布成功次数归零
        task_publish_rejections_[i].store(0, std::memory_order_relaxed);  // 发布拒绝次数归零
        task_first_completed_ns_[i].store(0, std::memory_order_relaxed);  // 首次完成时间归零
        task_last_completed_ns_[i].store(0, std::memory_order_relaxed);  // 最近完成时间归零
        task_last_execution_us_[i].store(0, std::memory_order_relaxed);  // 最近执行耗时归零
    }
}

}  // namespace pipeline
