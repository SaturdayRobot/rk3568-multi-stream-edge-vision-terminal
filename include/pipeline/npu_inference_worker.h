#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>

#include "pipeline/inference_scheduler.h"
#include "pipeline/result_store.h"

namespace pipeline {

struct NpuInferenceWorkerConfig {
    std::uint32_t maximum_idle_wait_ms = 100;
};

struct NpuInferenceTaskStats {
    std::uint64_t attempts = 0;
    std::uint64_t successes = 0;
    std::uint64_t failures = 0;
    std::uint64_t published = 0;
    std::uint64_t publish_rejections = 0;
    std::int64_t first_completed_ns = 0;
    std::int64_t last_completed_ns = 0;
    std::int64_t last_execution_us = 0;
};

inline constexpr std::size_t kNpuInferenceTaskStatsCount =
    kStreamCount * kInferenceTaskClassesPerStream;

struct NpuInferenceWorkerStats {
    std::uint64_t submitted = 0;
    std::uint64_t executed = 0;
    std::uint64_t execution_failures = 0;
    std::uint64_t executor_exceptions = 0;
    std::uint64_t published = 0;
    std::uint64_t publish_rejections = 0;
    std::int64_t last_heartbeat_ns = 0;
    std::int64_t last_execution_us = 0;
    std::int64_t maximum_execution_us = 0;
    std::array<NpuInferenceTaskStats,
               kNpuInferenceTaskStatsCount> task_stats{};
};

class NpuInferenceWorker {
public:
    using Executor = std::function<bool(
        const InferenceJob&,
        detect_result_group_t&)>;

    NpuInferenceWorker() = default;
    ~NpuInferenceWorker();

    NpuInferenceWorker(const NpuInferenceWorker&) = delete;
    NpuInferenceWorker& operator=(const NpuInferenceWorker&) = delete;

    bool start(
        InferenceScheduler* scheduler,
        ResultStore* result_store,
        Executor executor,
        const NpuInferenceWorkerConfig& config = {});
    void stop();

    SchedulerSubmitStatus submit(
        InferenceJob job,
        std::int64_t now_mono_ns);

    bool running() const {
        return running_.load(std::memory_order_acquire);
    }
    NpuInferenceWorkerStats statsSnapshot() const;

private:
    static std::int64_t monotonicNowNs();
    static std::size_t taskStatsIndex(
        StreamId stream_id,
        InferenceTaskClass task_class);
    void signalWake(bool notify_all);
    void workerLoop();
    void execute(InferenceJob job);
    void resetStats();

    mutable std::mutex lifecycle_mutex_;
    std::mutex wake_mutex_;
    std::condition_variable wake_cv_;
    std::thread worker_;
    InferenceScheduler* scheduler_ = nullptr;
    ResultStore* result_store_ = nullptr;
    Executor executor_;
    NpuInferenceWorkerConfig config_{};
    std::atomic<bool> running_{false};
    bool stopping_ = false;
    std::uint64_t wake_sequence_ = 0;

    std::atomic<std::uint64_t> submitted_{0};
    std::atomic<std::uint64_t> executed_{0};
    std::atomic<std::uint64_t> execution_failures_{0};
    std::atomic<std::uint64_t> executor_exceptions_{0};
    std::atomic<std::uint64_t> published_{0};
    std::atomic<std::uint64_t> publish_rejections_{0};
    std::atomic<std::int64_t> last_heartbeat_ns_{0};
    std::atomic<std::int64_t> last_execution_us_{0};
    std::atomic<std::int64_t> maximum_execution_us_{0};
    std::array<std::atomic<std::uint64_t>,
               kNpuInferenceTaskStatsCount> task_attempts_{};
    std::array<std::atomic<std::uint64_t>,
               kNpuInferenceTaskStatsCount> task_successes_{};
    std::array<std::atomic<std::uint64_t>,
               kNpuInferenceTaskStatsCount> task_failures_{};
    std::array<std::atomic<std::uint64_t>,
               kNpuInferenceTaskStatsCount> task_published_{};
    std::array<std::atomic<std::uint64_t>,
               kNpuInferenceTaskStatsCount> task_publish_rejections_{};
    std::array<std::atomic<std::int64_t>,
               kNpuInferenceTaskStatsCount> task_last_completed_ns_{};
    std::array<std::atomic<std::int64_t>,
               kNpuInferenceTaskStatsCount> task_first_completed_ns_{};
    std::array<std::atomic<std::int64_t>,
               kNpuInferenceTaskStatsCount> task_last_execution_us_{};
};

}  // namespace pipeline
