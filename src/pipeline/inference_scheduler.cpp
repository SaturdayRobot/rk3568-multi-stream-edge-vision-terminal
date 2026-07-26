#include "pipeline/inference_scheduler.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace pipeline {

InferenceScheduler::~InferenceScheduler() {
    stop();
}

bool InferenceScheduler::start(const InferenceSchedulerConfig& config) {
    if (config.capacity == 0 ||
        config.capacity > kInferenceSchedulerMaxCapacity) {
        return false;
    }

    std::array<InferenceJob, kInferenceSchedulerMaxCapacity> retired{};
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) return configured_capacity_ == config.capacity;
    clearLocked(retired);
    flow_high_water_.fill({});
    flow_quotas_.fill({});
    last_taken_flow_index_ = kMailboxCount;
    last_estimated_cost_us_ = 0;
    // SCH-016: 初始化容量配置
    max_utilization_ = config.max_utilization;
    short_term_utilization_ = config.short_term_utilization;
    current_utilization_ = 0.0;
    last_utilization_update_ns_ = 0;
    stats_ = {};
    stats_.capacity = config.capacity;
    configured_capacity_ = config.capacity;
    next_submit_sequence_ = 1;
    running_ = true;
    return true;
}

// SCH-016: 更新利用率
// ρ = Σ_stream Σ_model(estimated_cost_us) / 1000ms
void InferenceScheduler::updateUtilizationLocked(
    std::int64_t now_mono_ns,
    std::uint64_t execution_us) {
    // 时间窗口：1秒 = 1,000,000,000 ns
    constexpr std::int64_t kWindowNs = 1'000'000'000LL;
    const std::int64_t elapsed = now_mono_ns - last_utilization_update_ns_;

    if (elapsed >= kWindowNs) {
        // 重新计算当前队列的总成本
        std::uint64_t total_cost_us = 0;
        for (const auto& slot : slots_) {
            if (slot.used) {
                total_cost_us += slot.job.estimated_cost_us;
            }
        }
        // 添加刚完成的任务成本
        total_cost_us += execution_us;

        // ρ = 总成本(us) / 时间窗口(1,000,000us)
        current_utilization_ =
            static_cast<double>(total_cost_us) / 1'000'000.0;
        current_utilization_ = std::min(current_utilization_, 1.0);  // 上限 100%
        last_utilization_update_ns_ = now_mono_ns;
    } else {
        // 增量更新：加权平均
        const double elapsed_ratio =
            static_cast<double>(elapsed) / static_cast<double>(kWindowNs);
        const double decayed = current_utilization_ * (1.0 - elapsed_ratio);
        const double increment =
            static_cast<double>(execution_us) / 1'000'000.0 * elapsed_ratio;
        current_utilization_ = std::min(decayed + increment, 1.0);
        last_utilization_update_ns_ = now_mono_ns;
    }
    stats_.current_utilization = current_utilization_;
}

// SCH-016: 检查容量利用率是否允许新任务
bool InferenceScheduler::checkUtilizationLocked(const InferenceJob& job) {
    // current_utilization_ is a fraction of a one-second service window.
    const double job_cost_fraction =
        static_cast<double>(job.estimated_cost_us) / 1'000'000.0;
    const double projected = current_utilization_ + job_cost_fraction;

    // Person/PPE 固定任务保证最低服务率，不受 70%/80% 准入限制拒绝
    // Specific (扩展任务) 超过 short_term_utilization_ (0.80) 拒绝
    // Maintenance (维护任务) 超过 max_utilization_ (0.70) 拒绝
    switch (job.task_class) {
        case InferenceTaskClass::Person:
        case InferenceTaskClass::Ppe:
            return projected <= 1.0;
        case InferenceTaskClass::Specific:
            return projected <= short_term_utilization_;
        case InferenceTaskClass::Maintenance:
            return projected <= max_utilization_;
        default:
            return projected <= max_utilization_;
    }
}

// SCH-017: 获取当前过载等级
InferenceScheduler::OverloadLevel InferenceScheduler::currentOverloadLevel() const {
    if (current_utilization_ > 0.80 ||
        stats_.current_depth >= configured_capacity_) {
        return OverloadLevel::Emergency;
    }
    if (current_utilization_ > 0.80) {
        return OverloadLevel::Critical;
    }
    if (current_utilization_ > 0.70) {
        return OverloadLevel::Warning;
    }
    return OverloadLevel::Normal;
}

// SCH-017: 降级 Specific 任务（拒绝新提交，降级队列中任务）
std::size_t InferenceScheduler::degradeSpecificTasks(std::int64_t now_mono_ns) {
    std::size_t degraded = 0;
    for (auto& slot : slots_) {
        if (slot.used &&
            slot.job.task_class == InferenceTaskClass::Specific) {
            // 立即标记为过期，等下次 tryTake/purgeExpired 处理
            slot.job.expire_ns = now_mono_ns - 1;
            ++degraded;
        }
    }
    return degraded;
}

// SCH-017: 记录执行时间并更新利用率与 DRR 配额
void InferenceScheduler::recordExecutionTime(
    std::int64_t now_mono_ns,
    std::uint64_t execution_us,
    std::size_t flow_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    updateUtilizationLocked(now_mono_ns, execution_us);

    const std::size_t target_fidx =
        (flow_index < kMailboxCount) ? flow_index : last_taken_flow_index_;
    if (target_fidx < kMailboxCount) {
        auto& quota = flow_quotas_[target_fidx];
        const std::uint64_t est = last_estimated_cost_us_;
        if (execution_us > est) {
            const std::uint64_t diff = execution_us - est;
            if (quota.deficit >= diff) {
                quota.deficit -= static_cast<std::uint32_t>(diff);
            } else {
                quota.deficit = 0;
            }
        } else if (execution_us < est) {
            const std::uint64_t diff = est - execution_us;
            quota.deficit += static_cast<std::uint32_t>(diff);
        }
    }
}

void InferenceScheduler::stop() {
    std::array<InferenceJob, kInferenceSchedulerMaxCapacity> retired{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
        clearLocked(retired);
        configured_capacity_ = 0;
        stats_.capacity = 0;
    }
}

void InferenceScheduler::clear() {
    std::array<InferenceJob, kInferenceSchedulerMaxCapacity> retired{};
    std::lock_guard<std::mutex> lock(mutex_);
    clearLocked(retired);
}

SchedulerSubmitStatus InferenceScheduler::submit(
    InferenceJob job,
    std::int64_t now_mono_ns) {
    if (now_mono_ns <= 0 ||
        now_mono_ns < job.capture_mono_ns ||
        validateInferenceJob(job) != InferenceJobValidation::Valid) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.invalid_rejections;
        return SchedulerSubmitStatus::RejectedInvalid;
    }

    InferenceJob retired_job;
    std::array<InferenceJob, kInferenceSchedulerMaxCapacity> expired_jobs{};
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) return SchedulerSubmitStatus::RejectedStopped;
    if (now_mono_ns > job.expire_ns) {
        ++stats_.expired;
        return SchedulerSubmitStatus::RejectedExpired;
    }

    purgeExpiredLocked(now_mono_ns, expired_jobs);
    const std::size_t flow_index = flowIndex(job);
    if (flow_index >= flow_high_water_.size()) {
        ++stats_.invalid_rejections;
        return SchedulerSubmitStatus::RejectedInvalid;
    }
    const auto& high_water = flow_high_water_[flow_index];
    if (high_water.initialized) {
        const IdentityOrder identity =
            compareIdentity(job, high_water);
        if (identity == IdentityOrder::Older ||
            (identity == IdentityOrder::Same &&
             !newerFrame(job, high_water))) {
            ++stats_.stale_rejections;
            return SchedulerSubmitStatus::RejectedStale;
        }
    }

    for (auto& slot : slots_) {
        if (!sameFlow(slot, job)) continue;

        retired_job = std::move(slot.job);
        slot.job = std::move(job);
        slot.submit_sequence = nextSequenceLocked();
        advanceHighWater(
            flow_high_water_[flow_index], slot.job);
        // SCH-012: 任务被成功接受/替换时更新三邮箱层
        const auto mb_idx = mailboxIndex(slot.job);
        if (mb_idx < kMailboxCount) {
            mailboxes_[mb_idx].used = true;
            mailboxes_[mb_idx].job = slot.job;
            mailboxes_[mb_idx].submit_sequence = slot.submit_sequence;
        }
        ++stats_.accepted;
        ++stats_.replacements;
        return SchedulerSubmitStatus::Replaced;
    }

    if (stats_.current_depth >= configured_capacity_) {
        ++stats_.capacity_rejections;
        return SchedulerSubmitStatus::RejectedCapacity;
    }

    // SCH-016: 容量利用率检查（ρ ≤ 目标值）
    if (!checkUtilizationLocked(job)) {
        ++stats_.utilization_rejections;
        return SchedulerSubmitStatus::RejectedCapacityUtilization;
    }

    for (auto& slot : slots_) {
        if (slot.used) continue;
        const std::uint64_t sequence = nextSequenceLocked();
        slot.used = true;
        slot.submit_sequence = sequence;
        slot.job = std::move(job);
        advanceHighWater(
            flow_high_water_[flow_index], slot.job);
        // SCH-012: 任务被成功接受时更新三邮箱层
        const auto mb_idx = mailboxIndex(slot.job);
        if (mb_idx < kMailboxCount) {
            mailboxes_[mb_idx].used = true;
            mailboxes_[mb_idx].job = slot.job;
            mailboxes_[mb_idx].submit_sequence = slot.submit_sequence;
        }
        ++stats_.accepted;
        ++stats_.current_depth;
        stats_.peak_depth =
            std::max(stats_.peak_depth, stats_.current_depth);
        return SchedulerSubmitStatus::Added;
    }

    ++stats_.capacity_rejections;
    return SchedulerSubmitStatus::RejectedCapacity;
}

SchedulerTakeStatus InferenceScheduler::tryTake(
    std::int64_t now_mono_ns,
    InferenceJob& output) {
    if (now_mono_ns <= 0) return SchedulerTakeStatus::InvalidTime;

    InferenceJob retired_output;
    std::array<InferenceJob, kInferenceSchedulerMaxCapacity> expired_jobs{};
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) return SchedulerTakeStatus::Stopped;
    purgeExpiredLocked(now_mono_ns, expired_jobs);
    if (stats_.current_depth == 0) return SchedulerTakeStatus::Empty;

    // SCH-014: 分级 EDF + DRR 调度
    // 1. 按优先级层选择（Fixed > Specific > Maintenance）
    // 2. 同层内按 DRR 选 flow
    // 3. 候选内 EDF
    // 4. 平局：最久未服务 + 稳定 stream_id

    constexpr std::size_t kMaxCandidates = 8;
    std::array<std::size_t, kMaxCandidates> candidates{};
    std::size_t candidate_count = 0;
    SchedulePriority best_priority = SchedulePriority::Maintenance;
    std::int64_t best_deadline = 0;

    // 第一遍：收集所有就绪任务，按优先级和 deadline 筛选
    for (std::size_t index = 0; index < slots_.size(); ++index) {
        const auto& slot = slots_[index];
        if (!slot.used || slot.job.release_ns > now_mono_ns) continue;
        if (now_mono_ns > slot.job.expire_ns) continue;

        const auto priority = taskPriority(slot.job.task_class);
        const auto deadline = slot.job.deadline_ns;

        // 跳过比当前最佳优先级更低的任务
        if (priority > best_priority) continue;

        // 如果找到更高优先级的任务，清空之前的候选
        if (priority < best_priority) {
            best_priority = priority;
            best_deadline = deadline;
            candidate_count = 0;
        }

        // 如果 deadline 更早，清空之前的候选（EDF 优先 candidate.job.deadline_ns < current.job.deadline_ns）
        if (deadline < best_deadline) {
            best_deadline = deadline;
            candidate_count = 0;
        }

        if (candidate_count < kMaxCandidates) {
            candidates[candidate_count++] = index;
        }
    }

    if (candidate_count == 0) return SchedulerTakeStatus::NotReady;

    // 第二遍：在同优先级的候选中用 DRR 选择
    // 检查候选 flow 的 deficit 余额，若全为 0 则按 DRR 注入 quantum (以 1000us 为基准)
    std::int64_t max_deficit = -1;
    for (std::size_t i = 0; i < candidate_count; ++i) {
        const auto fidx = flowMailboxIndex(slots_[candidates[i]].job);
        if (fidx < kMailboxCount) {
            max_deficit = std::max<std::int64_t>(
                max_deficit, static_cast<std::int64_t>(flow_quotas_[fidx].deficit));
        }
    }
    if (max_deficit <= 0) {
        constexpr std::uint32_t kDrrQuantumUs = 1000;
        for (std::size_t i = 0; i < candidate_count; ++i) {
            const auto fidx = flowMailboxIndex(slots_[candidates[i]].job);
            if (fidx < kMailboxCount) {
                flow_quotas_[fidx].deficit += kDrrQuantumUs;
            }
        }
    }

    std::size_t selected = candidates[0];
    max_deficit = -1;
    std::int64_t min_last_served = std::numeric_limits<std::int64_t>::max();

    for (std::size_t i = 0; i < candidate_count; ++i) {
        const auto& slot = slots_[candidates[i]];
        const auto fidx = flowMailboxIndex(slot.job);

        const auto deficit_val = (fidx < kMailboxCount) ? static_cast<std::int64_t>(flow_quotas_[fidx].deficit) : -1LL;
        const auto last_served_val = (fidx < kMailboxCount) ? flow_quotas_[fidx].last_served_ns : 0LL;

        // DRR: 选择配额最大或最久未服务的 flow
        const bool better = (deficit_val > max_deficit) ||
            (deficit_val == max_deficit && last_served_val < min_last_served) ||
            (deficit_val == max_deficit && last_served_val == min_last_served &&
             stableStreamValue(slot.job.stream_id) < stableStreamValue(slots_[selected].job.stream_id));

        if (better) {
            max_deficit = deficit_val;
            min_last_served = last_served_val;
            selected = candidates[i];
        }
    }

    auto& slot = slots_[selected];
    // SCH-014: 更新 DRR 配额（扣减 estimated_cost_us，记录 last_taken_flow）
    const auto fidx = flowMailboxIndex(slot.job);
    const std::uint64_t est_cost = slot.job.estimated_cost_us;
    if (fidx < kMailboxCount) {
        if (flow_quotas_[fidx].deficit >= est_cost) {
            flow_quotas_[fidx].deficit -= static_cast<std::uint32_t>(est_cost);
        } else {
            flow_quotas_[fidx].deficit = 0;
        }
        flow_quotas_[fidx].last_served_ns = now_mono_ns;

        last_taken_flow_index_ = fidx;
        last_estimated_cost_us_ = est_cost;
    }

    // SCH-012: 同步清理邮箱槽位
    const auto mb_idx = mailboxIndex(slot.job);
    if (mb_idx < kMailboxCount) {
        mailboxes_[mb_idx] = {};
    }

    retired_output = std::move(output);
    output = std::move(slot.job);
    slot = {};
    --stats_.current_depth;
    ++stats_.taken;
    return SchedulerTakeStatus::Taken;
}

bool InferenceScheduler::running() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_;
}

std::size_t InferenceScheduler::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_.current_depth;
}

std::size_t InferenceScheduler::capacity() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return configured_capacity_;
}

std::int64_t InferenceScheduler::nextReleaseNs() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) return 0;
    std::int64_t next_release = 0;
    for (const auto& slot : slots_) {
        if (!slot.used) continue;
        if (next_release == 0 ||
            slot.job.release_ns < next_release) {
            next_release = slot.job.release_ns;
        }
    }
    return next_release;
}

InferenceSchedulerStats InferenceScheduler::statsSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

std::size_t InferenceScheduler::mailboxIndex(const InferenceJob& job) {
    const auto idx = streamIndex(job.stream_id);
    if (!idx) return kMailboxCount;
    return mailboxIndex(*idx, job.task_class);
}

std::size_t InferenceScheduler::mailboxIndex(
    std::size_t stream_index,
    InferenceTaskClass task_class) {
    if (stream_index >= kStreamCount) return kMailboxCount;
    switch (task_class) {
        case InferenceTaskClass::Person:
            return kPersonMailboxOffset + stream_index;
        case InferenceTaskClass::Ppe:
            return kPpeMailboxOffset + stream_index;
        case InferenceTaskClass::Specific:
            return kSpecificMailboxOffset + stream_index;
        default:
            return kMailboxCount;
    }
}

// SCH-014: 任务优先级计算
InferenceScheduler::SchedulePriority InferenceScheduler::taskPriority(
    InferenceTaskClass task_class) {
    switch (task_class) {
        case InferenceTaskClass::Person:
        case InferenceTaskClass::Ppe:
            return SchedulePriority::Fixed;
        case InferenceTaskClass::Specific:
            return SchedulePriority::Specific;
        case InferenceTaskClass::Maintenance:
            return SchedulePriority::Maintenance;
        default:
            return SchedulePriority::Maintenance;
    }
}

// SCH-014: flow 邮箱索引（用于 DRR 配额跟踪）
std::size_t InferenceScheduler::flowMailboxIndex(const InferenceJob& job) {
    return mailboxIndex(job);
}

// Mailbox 层：同路同类新任务替换未执行旧任务（SCH-012）
// 邮箱层作为 SCH-014 分级调度的基础设施
// 注意：此函数不移动 job，只读取
void InferenceScheduler::submitToMailboxLocked(
    const InferenceJob& job,
    std::int64_t /*now_mono_ns*/) {
    const auto mb_idx = mailboxIndex(job);
    if (mb_idx >= kMailboxCount) return;

    auto& mb = mailboxes_[mb_idx];
    if (mb.used) {
        // 同路同类已有任务：只接受更新 frame_id 的任务
        if (job.frame_id <= mb.job.frame_id) return;
        // SCH-012: 替换旧任务（使用 copy，因为 job 由调用方保留）
        mb.job = job;
        mb.submit_sequence = nextSequenceLocked();
        return;
    }

    // 新建邮箱条目
    mb.used = true;
    mb.job = job;
    mb.submit_sequence = nextSequenceLocked();
}

bool InferenceScheduler::sameFlow(
    const Slot& slot,
    const InferenceJob& job) {
    return slot.used &&
           slot.job.stream_id == job.stream_id &&
           slot.job.task_class == job.task_class;
}

InferenceScheduler::IdentityOrder InferenceScheduler::compareIdentity(
    const InferenceJob& candidate,
    const FlowHighWater& current) {
    const auto candidate_entry = candidate.model_handle.entry();
    if (!candidate_entry) return IdentityOrder::Older;
    if (candidate_entry->registration_order <
        current.registration_order) {
        return IdentityOrder::Older;
    }
    if (candidate_entry->registration_order >
        current.registration_order) {
        return IdentityOrder::Newer;
    }
    if (candidate.model_generation < current.model_generation) {
        return IdentityOrder::Older;
    }
    if (candidate.model_generation >
        current.model_generation) {
        return IdentityOrder::Newer;
    }
    return IdentityOrder::Same;
}

bool InferenceScheduler::newerFrame(
    const InferenceJob& candidate,
    const FlowHighWater& current) {
    return candidate.frame_id > current.frame_id &&
           candidate.capture_mono_ns > current.capture_mono_ns;
}

std::size_t InferenceScheduler::flowIndex(
    const InferenceJob& job) {
    const auto stream_index = streamIndex(job.stream_id);
    const auto task_value =
        static_cast<std::size_t>(job.task_class);
    if (!stream_index ||
        task_value == 0 ||
        task_value > kInferenceTaskClassesPerStream) {
        return kInferenceSchedulerMaxCapacity;
    }
    return *stream_index * kInferenceTaskClassesPerStream +
           (task_value - 1);
}

void InferenceScheduler::advanceHighWater(
    FlowHighWater& high_water,
    const InferenceJob& accepted) {
    const auto entry = accepted.model_handle.entry();
    if (!entry) return;
    high_water.initialized = true;
    high_water.registration_order = entry->registration_order;
    high_water.model_generation = accepted.model_generation;
    high_water.frame_id = accepted.frame_id;
    high_water.capture_mono_ns = accepted.capture_mono_ns;
}

std::size_t InferenceScheduler::purgeExpiredLocked(
    std::int64_t now_mono_ns,
    std::array<InferenceJob,
               kInferenceSchedulerMaxCapacity>& retired) {
    std::size_t retired_count = 0;
    for (auto& slot : slots_) {
        if (!slot.used || now_mono_ns <= slot.job.expire_ns) continue;
        const auto mb_idx = mailboxIndex(slot.job);
        if (mb_idx < kMailboxCount) {
            mailboxes_[mb_idx] = {};
        }
        retired[retired_count++] = std::move(slot.job);
        slot = {};
        --stats_.current_depth;
        ++stats_.expired;
    }
    return retired_count;
}

std::uint64_t InferenceScheduler::nextSequenceLocked() {
    if (next_submit_sequence_ ==
        std::numeric_limits<std::uint64_t>::max()) {
        std::array<std::size_t,
                   kInferenceSchedulerMaxCapacity> order{};
        std::size_t count = 0;
        for (std::size_t index = 0; index < slots_.size(); ++index) {
            if (slots_[index].used) order[count++] = index;
        }
        std::sort(
            order.begin(), order.begin() + count,
            [this](std::size_t lhs, std::size_t rhs) {
                return slots_[lhs].submit_sequence <
                       slots_[rhs].submit_sequence;
            });
        for (std::size_t index = 0; index < count; ++index) {
            slots_[order[index]].submit_sequence = index + 1;
        }
        next_submit_sequence_ = count + 1;
    }
    return next_submit_sequence_++;
}

void InferenceScheduler::clearLocked(
    std::array<InferenceJob,
               kInferenceSchedulerMaxCapacity>& retired) {
    std::size_t retired_count = 0;
    for (auto& slot : slots_) {
        if (slot.used) {
            retired[retired_count++] = std::move(slot.job);
        }
        slot = {};
    }
    // SCH-012: 同时清理邮箱层
    for (auto& mb : mailboxes_) {
        mb = {};
    }
    // SCH-014: 清理 DRR 配额
    flow_quotas_.fill({});
    last_taken_flow_index_ = kMailboxCount;
    last_estimated_cost_us_ = 0;
    stats_.current_depth = 0;
}

const char* schedulerSubmitStatusName(SchedulerSubmitStatus status) {
    switch (status) {
        case SchedulerSubmitStatus::Added: return "added";
        case SchedulerSubmitStatus::Replaced: return "replaced";
        case SchedulerSubmitStatus::RejectedStopped:
            return "rejected_stopped";
        case SchedulerSubmitStatus::RejectedInvalid:
            return "rejected_invalid";
        case SchedulerSubmitStatus::RejectedExpired:
            return "rejected_expired";
        case SchedulerSubmitStatus::RejectedStale:
            return "rejected_stale";
        case SchedulerSubmitStatus::RejectedCapacity:
            return "rejected_capacity";
        case SchedulerSubmitStatus::RejectedCapacityUtilization:
            return "rejected_capacity_utilization";
    }
    return "unknown";
}

const char* schedulerTakeStatusName(SchedulerTakeStatus status) {
    switch (status) {
        case SchedulerTakeStatus::Taken: return "taken";
        case SchedulerTakeStatus::Empty: return "empty";
        case SchedulerTakeStatus::NotReady: return "not_ready";
        case SchedulerTakeStatus::Stopped: return "stopped";
        case SchedulerTakeStatus::InvalidTime: return "invalid_time";
    }
    return "unknown";
}

}  // namespace pipeline
