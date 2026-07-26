#include "pipeline/npu_inference_worker.h"

#include <algorithm>
#include <chrono>
#include <exception>
#include <utility>

#include <pthread.h>

#include "pipeline/inference_service.h"  // RKNN 推理服务

namespace pipeline {

NpuInferenceWorker::~NpuInferenceWorker() {
    stop();
}

bool NpuInferenceWorker::start(
    InferenceScheduler* scheduler,
    ResultStore* result_store,
    Executor executor,
    const NpuInferenceWorkerConfig& config) {
    if (!scheduler ||
        !result_store ||
        !executor ||
        config.maximum_idle_wait_ms == 0 ||
        config.maximum_idle_wait_ms > 1000 ||
        !scheduler->running()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (stopping_) return false;
    if (running_.load(std::memory_order_acquire)) return true;
    if (worker_.joinable()) return false;

    scheduler->clear();
    scheduler_ = scheduler;
    result_store_ = result_store;
    executor_ = std::move(executor);
    config_ = config;
    resetStats();
    {
        std::lock_guard<std::mutex> wake_lock(wake_mutex_);
        wake_sequence_ = 0;
    }
    running_.store(true, std::memory_order_release);
    try {
        worker_ = std::thread(&NpuInferenceWorker::workerLoop, this);
    } catch (...) {
        running_.store(false, std::memory_order_release);
        executor_ = {};
        result_store_ = nullptr;
        scheduler_ = nullptr;
        return false;
    }
    return true;
}

void NpuInferenceWorker::stop() {
    std::thread worker_to_join;
    InferenceScheduler* scheduler_to_clear = nullptr;
    bool called_from_worker = false;
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (stopping_) return;
        if (worker_.joinable() &&
            worker_.get_id() == std::this_thread::get_id()) {
            running_.store(false, std::memory_order_release);
            called_from_worker = true;
        } else {
            if (!running_.exchange(false, std::memory_order_acq_rel) &&
                !worker_.joinable()) {
                return;
            }
            stopping_ = true;
            scheduler_to_clear = scheduler_;
            worker_to_join = std::move(worker_);
        }
    }
    signalWake(true);
    if (called_from_worker) return;
    if (worker_to_join.joinable()) worker_to_join.join();
    if (scheduler_to_clear) scheduler_to_clear->clear();
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        executor_ = {};
        result_store_ = nullptr;
        scheduler_ = nullptr;
        stopping_ = false;
    }
}

SchedulerSubmitStatus NpuInferenceWorker::submit(
    InferenceJob job,
    std::int64_t now_mono_ns) {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    if (!running_.load(std::memory_order_acquire) ||
        !scheduler_) {
        return SchedulerSubmitStatus::RejectedStopped;
    }
    const auto status =
        scheduler_->submit(std::move(job), now_mono_ns);
    if (status == SchedulerSubmitStatus::Added ||
        status == SchedulerSubmitStatus::Replaced) {
        submitted_.fetch_add(1, std::memory_order_relaxed);
        signalWake(false);
    }
    return status;
}

NpuInferenceWorkerStats NpuInferenceWorker::statsSnapshot() const {
    NpuInferenceWorkerStats stats;
    stats.submitted = submitted_.load(std::memory_order_relaxed);
    stats.executed = executed_.load(std::memory_order_relaxed);
    stats.execution_failures =
        execution_failures_.load(std::memory_order_relaxed);
    stats.executor_exceptions =
        executor_exceptions_.load(std::memory_order_relaxed);
    stats.published = published_.load(std::memory_order_relaxed);
    stats.publish_rejections =
        publish_rejections_.load(std::memory_order_relaxed);
    stats.last_heartbeat_ns =
        last_heartbeat_ns_.load(std::memory_order_relaxed);
    stats.last_execution_us =
        last_execution_us_.load(std::memory_order_relaxed);
    stats.maximum_execution_us =
        maximum_execution_us_.load(std::memory_order_relaxed);
    for (std::size_t i = 0; i < kNpuInferenceTaskStatsCount; ++i) {
        auto& task = stats.task_stats[i];
        task.attempts = task_attempts_[i].load(std::memory_order_relaxed);
        task.successes = task_successes_[i].load(std::memory_order_relaxed);
        task.failures = task_failures_[i].load(std::memory_order_relaxed);
        task.published = task_published_[i].load(std::memory_order_relaxed);
        task.publish_rejections =
            task_publish_rejections_[i].load(std::memory_order_relaxed);
        task.first_completed_ns =
            task_first_completed_ns_[i].load(std::memory_order_relaxed);
        task.last_completed_ns =
            task_last_completed_ns_[i].load(std::memory_order_relaxed);
        task.last_execution_us =
            task_last_execution_us_[i].load(std::memory_order_relaxed);
    }
    return stats;
}

std::int64_t NpuInferenceWorker::monotonicNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::size_t NpuInferenceWorker::taskStatsIndex(
    StreamId stream_id,
    InferenceTaskClass task_class) {
    const auto idx = streamIndex(stream_id);
    if (!idx || !isValidInferenceTaskClass(task_class)) {
        return kNpuInferenceTaskStatsCount;
    }
    const auto task_offset = static_cast<std::size_t>(task_class) - 1;
    if (task_offset >= kInferenceTaskClassesPerStream) {
        return kNpuInferenceTaskStatsCount;
    }
    return (*idx * kInferenceTaskClassesPerStream) + task_offset;
}

void NpuInferenceWorker::signalWake(bool notify_all) {
    {
        std::lock_guard<std::mutex> lock(wake_mutex_);
        ++wake_sequence_;
    }
    if (notify_all) {
        wake_cv_.notify_all();
    } else {
        wake_cv_.notify_one();
    }
}

void NpuInferenceWorker::workerLoop() {
    pthread_setname_np(pthread_self(), "npu-infer");
    while (running_.load(std::memory_order_acquire)) {
        std::uint64_t observed_wake = 0;
        {
            std::lock_guard<std::mutex> wake_lock(wake_mutex_);
            observed_wake = wake_sequence_;
        }
        const std::int64_t now_ns = monotonicNowNs();
        last_heartbeat_ns_.store(now_ns, std::memory_order_relaxed);

        InferenceJob job;
        const auto take_status =
            scheduler_->tryTake(now_ns, job);
        if (take_status == SchedulerTakeStatus::Taken) {
            if (!running_.load(std::memory_order_acquire)) break;
            execute(std::move(job));
            continue;
        }
        if (take_status == SchedulerTakeStatus::Stopped) break;

        std::chrono::nanoseconds wait_duration =
            std::chrono::milliseconds(config_.maximum_idle_wait_ms);
        if (take_status == SchedulerTakeStatus::NotReady) {
            const std::int64_t next_release =
                scheduler_->nextReleaseNs();
            const std::int64_t remaining_ns =
                std::max<std::int64_t>(0, next_release - now_ns);
            wait_duration = std::min(
                wait_duration,
                std::chrono::nanoseconds(remaining_ns));
        }

        std::unique_lock<std::mutex> wake_lock(wake_mutex_);
        wake_cv_.wait_for(
            wake_lock, wait_duration,
            [this, observed_wake] {
                return !running_.load(std::memory_order_acquire) ||
                       wake_sequence_ != observed_wake;
            });
    }
    running_.store(false, std::memory_order_release);
}

void NpuInferenceWorker::execute(InferenceJob job) {
    const auto task_index = taskStatsIndex(job.stream_id, job.task_class);
    const bool has_task_stats = task_index < kNpuInferenceTaskStatsCount;
    if (has_task_stats) {
        task_attempts_[task_index].fetch_add(1, std::memory_order_relaxed);
    }

    const auto started = std::chrono::steady_clock::now();
    detect_result_group_t detections{};
    bool success = false;
    try {
        success = executor_(job, detections);
    } catch (const std::exception&) {
        executor_exceptions_.fetch_add(1, std::memory_order_relaxed);
    } catch (...) {
        executor_exceptions_.fetch_add(1, std::memory_order_relaxed);
    }

    const auto finished = std::chrono::steady_clock::now();
    const std::int64_t elapsed_us =
        std::chrono::duration_cast<std::chrono::microseconds>(
            finished - started).count();
    if (scheduler_) {
        scheduler_->recordExecutionTime(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                finished.time_since_epoch()).count(),
            static_cast<std::uint64_t>(std::max<std::int64_t>(0, elapsed_us)));
    }
    last_execution_us_.store(elapsed_us, std::memory_order_relaxed);
    auto current_max =
        maximum_execution_us_.load(std::memory_order_relaxed);
    while (elapsed_us > current_max &&
           !maximum_execution_us_.compare_exchange_weak(
               current_max, elapsed_us,
               std::memory_order_relaxed)) {}
    executed_.fetch_add(1, std::memory_order_relaxed);

    if (!success) {
        execution_failures_.fetch_add(1, std::memory_order_relaxed);
        if (has_task_stats) {
            task_failures_[task_index].fetch_add(1, std::memory_order_relaxed);
            task_last_completed_ns_[task_index].store(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    finished.time_since_epoch()).count(),
                std::memory_order_relaxed);
            task_last_execution_us_[task_index].store(
                elapsed_us,
                std::memory_order_relaxed);
        }
        return;
    }

    const std::int64_t completed_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            finished.time_since_epoch()).count();
    if (has_task_stats) {
        task_successes_[task_index].fetch_add(1, std::memory_order_relaxed);
        std::int64_t first_completed = 0;
        task_first_completed_ns_[task_index].compare_exchange_strong(
            first_completed,
            completed_ns,
            std::memory_order_relaxed,
            std::memory_order_relaxed);
        task_last_completed_ns_[task_index].store(
            completed_ns,
            std::memory_order_relaxed);
        task_last_execution_us_[task_index].store(
            elapsed_us,
            std::memory_order_relaxed);
    }
    const auto publish_status =
        result_store_->publish(job, detections, completed_ns);
    if (publish_status == ResultPublishStatus::Published ||
        publish_status == ResultPublishStatus::ReplacedLatest) {
        published_.fetch_add(1, std::memory_order_relaxed);
        if (has_task_stats) {
            task_published_[task_index].fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        publish_rejections_.fetch_add(1, std::memory_order_relaxed);
        if (has_task_stats) {
            task_publish_rejections_[task_index].fetch_add(
                1,
                std::memory_order_relaxed);
        }
    }
}

void NpuInferenceWorker::resetStats() {
    submitted_.store(0, std::memory_order_relaxed);
    executed_.store(0, std::memory_order_relaxed);
    execution_failures_.store(0, std::memory_order_relaxed);
    executor_exceptions_.store(0, std::memory_order_relaxed);
    published_.store(0, std::memory_order_relaxed);
    publish_rejections_.store(0, std::memory_order_relaxed);
    last_heartbeat_ns_.store(0, std::memory_order_relaxed);
    last_execution_us_.store(0, std::memory_order_relaxed);
    maximum_execution_us_.store(0, std::memory_order_relaxed);
    for (std::size_t i = 0; i < kNpuInferenceTaskStatsCount; ++i) {
        task_attempts_[i].store(0, std::memory_order_relaxed);
        task_successes_[i].store(0, std::memory_order_relaxed);
        task_failures_[i].store(0, std::memory_order_relaxed);
        task_published_[i].store(0, std::memory_order_relaxed);
        task_publish_rejections_[i].store(0, std::memory_order_relaxed);
        task_first_completed_ns_[i].store(0, std::memory_order_relaxed);
        task_last_completed_ns_[i].store(0, std::memory_order_relaxed);
        task_last_execution_us_[i].store(0, std::memory_order_relaxed);
    }
}

}  // namespace pipeline
