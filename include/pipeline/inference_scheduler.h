#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "pipeline/inference_job.h"

namespace pipeline {

inline constexpr std::size_t kInferenceTaskClassesPerStream = 4;
inline constexpr std::size_t kInferenceSchedulerMaxCapacity =
    kStreamCount * kInferenceTaskClassesPerStream;

struct InferenceSchedulerConfig {
    std::size_t capacity = kInferenceSchedulerMaxCapacity;
    // SCH-016: 容量准入配置
    double max_utilization = 0.70;  // 正常目标 ≤70%
    double short_term_utilization = 0.80;  // 短时上限 ≤80%
    std::uint64_t default_estimated_cost_us = 1000;  // 默认任务成本 1ms
};

enum class SchedulerSubmitStatus : std::uint8_t {
    Added = 0,
    Replaced,
    RejectedStopped,
    RejectedInvalid,
    RejectedExpired,
    RejectedStale,
    RejectedCapacity,
    RejectedCapacityUtilization,  // SCH-016: 容量利用率超限
};

enum class SchedulerTakeStatus : std::uint8_t {
    Taken = 0,
    Empty,
    NotReady,
    Stopped,
    InvalidTime,
};

struct InferenceSchedulerStats {
    std::uint64_t accepted = 0;
    std::uint64_t replacements = 0;
    std::uint64_t taken = 0;
    std::uint64_t expired = 0;
    std::uint64_t invalid_rejections = 0;
    std::uint64_t stale_rejections = 0;
    std::uint64_t capacity_rejections = 0;
    std::uint64_t utilization_rejections = 0;  // SCH-016
    std::size_t current_depth = 0;
    std::size_t peak_depth = 0;
    std::size_t capacity = 0;
    double current_utilization = 0.0;  // SCH-016
};

class InferenceScheduler {
public:
    InferenceScheduler() = default;
    ~InferenceScheduler();

    InferenceScheduler(const InferenceScheduler&) = delete;
    InferenceScheduler& operator=(const InferenceScheduler&) = delete;

    bool start(const InferenceSchedulerConfig& config = {});
    void stop();
    void clear();

    SchedulerSubmitStatus submit(
        InferenceJob job,
        std::int64_t now_mono_ns);
    SchedulerTakeStatus tryTake(
        std::int64_t now_mono_ns,
        InferenceJob& output);

    bool running() const;
    std::size_t size() const;
    std::size_t capacity() const;
    std::int64_t nextReleaseNs() const;
    InferenceSchedulerStats statsSnapshot() const;

    // SCH-017: 过载降级
    enum class OverloadLevel : std::uint8_t {
        Normal = 0,     // ρ ≤ 70%
        Warning = 1,    // 70% < ρ ≤ 80%
        Critical = 2,   // ρ > 80% 或队列满
        Emergency = 3   // 拒绝特定任务
    };
    OverloadLevel currentOverloadLevel() const;
    // 降级 Specific 任务（返回被降级的任务数）
    std::size_t degradeSpecificTasks(std::int64_t now_mono_ns);
    // SCH-017: 更新执行统计并刷新利用率与 DRR 配额
    void recordExecutionTime(
        std::int64_t now_mono_ns,
        std::uint64_t execution_us,
        std::size_t flow_index = kMailboxCount);

private:
    // SCH-012: 三邮箱层 — 每路每类一个最新任务，同类新任务自动替换旧任务
    struct Mailbox {
        bool used = false;
        std::uint64_t submit_sequence = 0;
        InferenceJob job;
    };
    // 6路 × 3类(Person/PPE/Specific) = 18个邮箱槽位
    static constexpr std::size_t kMailboxCount =
        kStreamCount * (kInferenceTaskClassesPerStream - 1);  // 排除 Maintenance
    static constexpr std::size_t kPersonMailboxOffset = 0;
    static constexpr std::size_t kPpeMailboxOffset = kStreamCount;
    static constexpr std::size_t kSpecificMailboxOffset = kStreamCount * 2;
    std::array<Mailbox, kMailboxCount> mailboxes_{};

    // SCH-014: 分级调度优先级
    enum class SchedulePriority : std::uint8_t {
        Fixed = 0,      // Person/PPE - 必须保证最低服务率
        Specific = 1,   // Specific - 容量不足时先暂停
        Maintenance = 2  // Maintenance - 最后处理
    };
    // DRR (Deficit Round Robin) 每个 flow 的配额
    struct FlowQuota {
        std::uint32_t deficit = 0;
        std::int64_t last_served_ns = 0;
    };
    std::array<FlowQuota, kMailboxCount> flow_quotas_{};

    // 优先级层和 DRR 计算
    static SchedulePriority taskPriority(InferenceTaskClass task_class);
    static std::size_t flowMailboxIndex(const InferenceJob& job);

    // 邮箱索引计算
    static std::size_t mailboxIndex(const InferenceJob& job);
    static std::size_t mailboxIndex(
        std::size_t stream_index,
        InferenceTaskClass task_class);

    // SCH-012: 内部邮箱提交（只在邮箱层记录 latest-job，不影响调度队列行为）
    void submitToMailboxLocked(
        const InferenceJob& job,
        std::int64_t now_mono_ns);

    struct Slot {
        bool used = false;
        std::uint64_t submit_sequence = 0;
        InferenceJob job;
    };

    struct FlowHighWater {
        bool initialized = false;
        std::uint64_t registration_order = 0;
        std::uint32_t model_generation = 0;
        std::uint64_t frame_id = 0;
        std::int64_t capture_mono_ns = 0;
    };

    enum class IdentityOrder : std::uint8_t {
        Older = 0,
        Same,
        Newer,
    };

    static bool sameFlow(const Slot& slot, const InferenceJob& job);
    static IdentityOrder compareIdentity(
        const InferenceJob& candidate,
        const FlowHighWater& current);
    static bool newerFrame(
        const InferenceJob& candidate,
        const FlowHighWater& current);
    static std::size_t flowIndex(const InferenceJob& job);
    static void advanceHighWater(
        FlowHighWater& high_water,
        const InferenceJob& accepted);

    std::size_t purgeExpiredLocked(
        std::int64_t now_mono_ns,
        std::array<InferenceJob,
                   kInferenceSchedulerMaxCapacity>& retired);
    std::uint64_t nextSequenceLocked();
    void clearLocked(
        std::array<InferenceJob,
                   kInferenceSchedulerMaxCapacity>& retired);

    // SCH-016: 容量利用率跟踪
    double max_utilization_ = 0.70;
    double short_term_utilization_ = 0.80;
    double current_utilization_ = 0.0;  // 当前利用率 ρ
    std::uint64_t last_utilization_update_ns_ = 0;

    // SCH-016: 更新利用率（基于最近一次执行时间和当前深度）
    void updateUtilizationLocked(std::int64_t now_mono_ns, std::uint64_t execution_us);
    bool checkUtilizationLocked(const InferenceJob& job);

    mutable std::mutex mutex_;
    std::array<Slot, kInferenceSchedulerMaxCapacity> slots_{};
    // take、过期清理和 clear() 保留高水位；stop()->start() 才开启新会话。
    std::array<FlowHighWater,
               kInferenceSchedulerMaxCapacity> flow_high_water_{};
    InferenceSchedulerStats stats_{};
    std::size_t configured_capacity_ = 0;
    std::uint64_t next_submit_sequence_ = 1;
    std::size_t last_taken_flow_index_ = kMailboxCount;
    std::uint64_t last_estimated_cost_us_ = 0;
    bool running_ = false;
};

const char* schedulerSubmitStatusName(SchedulerSubmitStatus status);
const char* schedulerTakeStatusName(SchedulerTakeStatus status);

}  // namespace pipeline
