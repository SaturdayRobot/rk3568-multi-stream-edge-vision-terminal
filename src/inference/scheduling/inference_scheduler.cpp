/**
 * @file inference_scheduler.cpp
 * @brief 推理任务调度器实现
 *
 * 核心职责：将来自多路视频的推理请求高效、公平地分发给 NPU Worker 执行
 *
 * 调度算法（三层混合）：
 * 1. 优先级调度：Fixed(Person/PPE) > Specific > Maintenance
 * 2. DRR (Deficit Round Robin)：同优先级内按流量分配带宽
 * 3. EDF (Earliest Deadline First)：同流内按截止时间选任务
 *
 * 关键设计：
 * - Slot 数组：有界任务队列，容量可配置（默认 64）
 * - Mailbox 机制：每路流每个任务类对应一个邮箱，新任务自动合并旧任务
 * - FlowHighWater：记录每路流最新的任务标识，用于 stale 检测
 * - 利用率控制：预估执行时间总和不能超过服务窗口的 max_utilization
 *
 * 拒绝策略：
 * - Invalid: 参数校验失败
 * - Expired: 任务已过期（超过 expire_ns）
 * - Stale: 同路有更新的任务（frame_id 更小）
 * - Capacity: 队列已满
 * - Utilization: 预估利用率超限（Specific 超过 80%，Maintenance 超过 70%）
 */

#include "inference/scheduling/inference_scheduler.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace pipeline {

/**
 * @brief 析构函数，确保调度器已停止
 */
InferenceScheduler::~InferenceScheduler() {
    stop();
}

/**
 * @brief 启动调度器
 * @param config 调度器配置（容量、利用率阈值等）
 * @return true 启动成功；false 配置无效（容量为0或超过上限）
 *
 * 初始化流程：
 * 1. 校验容量配置合法性
 * 2. 重置流高水位标记和 DRR 配额
 * 3. 初始化统计信息
 * 4. 设置 running_ 标志
 */
bool InferenceScheduler::start(const InferenceSchedulerConfig& config) {
    if (config.capacity == 0 ||
        config.capacity > kInferenceSchedulerMaxCapacity) {
        return false;
    }

    std::array<InferenceJob, kInferenceSchedulerMaxCapacity> retired{};
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) return configured_capacity_ == config.capacity;
    clearLocked(retired);                     // 清空旧任务
    flow_high_water_.fill({});                // 重置流高水位
    flow_quotas_.fill({});                    // 重置 DRR 配额
    last_taken_flow_index_ = kMailboxCount;   // 无最近服务流
    last_estimated_cost_us_ = 0;              // 重置预估时间
    max_utilization_ = config.max_utilization;
    short_term_utilization_ = config.short_term_utilization;
    current_utilization_ = 0.0;               // 利用率归零
    utilization_window_start_ns_ = 0;         // 重置统计窗口
    utilization_window_busy_us_ = 0;          // 重置窗口忙碌时间
    last_utilization_update_ns_ = 0;          // 上次更新时间
    stats_ = {};
    stats_.capacity = config.capacity;        // 记录容量
    configured_capacity_ = config.capacity;
    next_submit_sequence_ = 1;                // 序列号从1开始
    running_ = true;
    return true;
}

/**
 * @brief 更新调度器利用率统计
 * @param now_mono_ns 当前单调时间戳（纳秒）
 * @param execution_us 刚完成任务预估执行时间（微秒）
 *
 * 利用率计算公式：ρ = 最近1秒内 worker 实际执行时间 / 1,000,000us
 * 这个指标描述应用侧 NPU worker 忙碌程度，不等同于系统 devfreq 的 NPU 占用率。
 */
void InferenceScheduler::updateUtilizationLocked(
    std::int64_t now_mono_ns,
    std::uint64_t execution_us) {
    constexpr std::int64_t kWindowNs = 1'000'000'000LL;  // 1秒窗口
    if (now_mono_ns <= 0) return;

    if (utilization_window_start_ns_ <= 0 ||
        now_mono_ns <= utilization_window_start_ns_ ||
        now_mono_ns - utilization_window_start_ns_ >= kWindowNs) {
        utilization_window_start_ns_ = now_mono_ns;
        utilization_window_busy_us_ = execution_us;
        last_utilization_update_ns_ = now_mono_ns;
    } else {
        utilization_window_busy_us_ += execution_us;
        last_utilization_update_ns_ = now_mono_ns;
    }
    current_utilization_ =
        std::min(static_cast<double>(utilization_window_busy_us_) / 1'000'000.0, 1.0);
    stats_.current_utilization = current_utilization_;
}

/**
 * @brief 检查任务加入后利用率是否超限
 * @param job 待提交任务
 * @return true 可接受；false 超出利用率阈值
 *
 * 准入策略：
 * - Person/PPE：可占满 100%（固定任务优先保障）
 * - Specific：不能超过 short_term_utilization_（默认80%）
 * - Maintenance：不能超过 max_utilization_（默认70%）
 */
bool InferenceScheduler::checkUtilizationLocked(const InferenceJob& job) {
    const double job_cost_fraction = static_cast<double>(job.estimated_cost_us) / 1'000'000.0;
    const double projected = current_utilization_ + job_cost_fraction;  // 预估加入后的利用率

    switch (job.task_class) {
        case InferenceTaskClass::Person:
        case InferenceTaskClass::Ppe:
            return true;  // 固定任务由容量和 latest-wins 保障，不按利用率拒绝
        case InferenceTaskClass::Specific:
            return projected <= short_term_utilization_;  // 扩展任务限制80%
        case InferenceTaskClass::Maintenance:
            return projected <= max_utilization_;  // 维护任务限制70%
        default:
            return projected <= max_utilization_;
    }
}

/**
 * @brief 获取当前过载等级
 * @return OverloadLevel 枚举值：Normal/Warning/Critical/Emergency
 *
 * 等级划分：
 * - Emergency: 利用率>80% 且 队列满
 * - Critical: 利用率>80%
 * - Warning: 利用率>70%
 * - Normal: 利用率≤70%
 */
InferenceScheduler::OverloadLevel InferenceScheduler::currentOverloadLevel() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool above_short_term = current_utilization_ > short_term_utilization_;
    const bool above_target = current_utilization_ > max_utilization_;
    const bool queue_full =
        configured_capacity_ > 0 && stats_.current_depth >= configured_capacity_;
    if (above_short_term && queue_full) {
        return OverloadLevel::Emergency;
    }
    if (above_short_term || queue_full) {
        return OverloadLevel::Critical;
    }
    if (above_target) {
        return OverloadLevel::Warning;
    }
    return OverloadLevel::Normal;
}

/**
 * @brief 降级所有 Specific 任务为过期
 * @param now_mono_ns 当前时间戳
 * @return degraded 降级任务数量
 *
 * 当系统过载时，将所有扩展任务立即标记为过期，
 * 等下次 tryTake/purgeExpired 时自动清理
 */
std::size_t InferenceScheduler::degradeSpecificTasks(std::int64_t now_mono_ns) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t degraded = 0;
    for (auto& slot : slots_) {
        if (slot.used &&
            slot.job.task_class == InferenceTaskClass::Specific) {
            slot.job.expire_ns = now_mono_ns - 1;  // 标记为已过期
            ++degraded;
        }
    }
    return degraded;
}

/**
 * @brief 记录任务执行时间，更新利用率和 DRR 配额
 * @param now_mono_ns 当前时间戳
 * @param execution_us 实际执行时间（微秒）
 * @param flow_index 任务所属流索引
 *
 * DRR 配额调整：
 * - 实际执行 < 预估时间：差额累加到 deficit（奖励快速执行）
 * - 实际执行 > 预估时间：差额从 deficit 扣除（惩罚超时）
 * - deficit 最小值为0
 */
void InferenceScheduler::recordExecutionTime(
    std::int64_t now_mono_ns,
    std::uint64_t execution_us,
    std::size_t flow_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    updateUtilizationLocked(now_mono_ns, execution_us);  // 更新利用率

    const std::size_t target_fidx = (flow_index < kMailboxCount) ? flow_index : last_taken_flow_index_;
    if (target_fidx < kMailboxCount) {
        auto& quota = flow_quotas_[target_fidx];
        const std::uint64_t est = last_estimated_cost_us_;  // 预估执行时间
        if (execution_us > est) {  // 执行超时，扣除配额
            const std::uint64_t diff = execution_us - est;
            quota.deficit = (quota.deficit >= diff) ? (quota.deficit - diff) : 0;
        } else if (execution_us < est) {  // 执行快速，奖励配额
            quota.deficit += static_cast<std::uint32_t>(est - execution_us);
        }
    }
}

/**
 * @brief 停止调度器
 *
 * 设置 running_=false，清空所有任务和邮箱，重置统计
 */
void InferenceScheduler::stop() {
    std::array<InferenceJob, kInferenceSchedulerMaxCapacity> retired{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;  // 停止接受新任务
        clearLocked(retired);  // 清空队列
        configured_capacity_ = 0;
        stats_.capacity = 0;
    }
}

void InferenceScheduler::clear() {
    std::array<InferenceJob, kInferenceSchedulerMaxCapacity> retired{};
    std::lock_guard<std::mutex> lock(mutex_);
    clearLocked(retired);
}

/**
 * @brief 提交推理任务到调度器
 * @param job 待提交任务
 * @param now_mono_ns 当前时间戳
 * @return 提交结果状态
 *
 * 提交流程：
 * 1. 参数校验（时间、任务有效性）
 * 2. 过期检查（expire_ns）
 * 3. Stale 检测（同路是否有更新任务）
 * 4. 同路替换（Mailbox 合并机制）
 * 5. 容量检查
 * 6. 利用率检查
 * 7. 插入空闲 Slot
 *
 * 返回值：
 * - Added：新任务成功加入
 * - Replaced：替换同路同类旧任务
 * - Rejected*：各类拒绝原因
 */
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
    if (now_mono_ns > job.expire_ns) {  // 任务已过期
        ++stats_.expired;
        return SchedulerSubmitStatus::RejectedExpired;
    }

    purgeExpiredLocked(now_mono_ns, expired_jobs);  // 清理过期任务
    const std::size_t flow_index = flowIndex(job);
    if (flow_index >= flow_high_water_.size()) {
        ++stats_.invalid_rejections;
        return SchedulerSubmitStatus::RejectedInvalid;
    }

    // Stale 检测：同路有更新任务则拒绝
    const auto& high_water = flow_high_water_[flow_index];
    if (high_water.initialized) {
        const IdentityOrder identity = compareIdentity(job, high_water);
        if (identity == IdentityOrder::Older ||
            (identity == IdentityOrder::Same && !newerFrame(job, high_water))) {
            ++stats_.stale_rejections;
            return SchedulerSubmitStatus::RejectedStale;
        }
    }

    // 同路替换：找到相同 (stream_id, task_class) 的 slot
    for (auto& slot : slots_) {
        if (!sameFlow(slot, job)) continue;
        retired_job = std::move(slot.job);
        slot.job = std::move(job);
        slot.submit_sequence = nextSequenceLocked();  // 更新序列号
        advanceHighWater(flow_high_water_[flow_index], slot.job);  // 更新流高水位
        updateMailboxLocked(slot.job, slot.submit_sequence);  // 更新邮箱元数据
        ++stats_.accepted;
        ++stats_.replacements;
        return SchedulerSubmitStatus::Replaced;
    }

    // 容量检查
    if (stats_.current_depth >= configured_capacity_) {
        ++stats_.capacity_rejections;
        return SchedulerSubmitStatus::RejectedCapacity;
    }

    // 利用率检查
    if (!checkUtilizationLocked(job)) {
        ++stats_.utilization_rejections;
        return SchedulerSubmitStatus::RejectedCapacityUtilization;
    }

    // 插入空闲 slot
    for (auto& slot : slots_) {
        if (slot.used) continue;
        slot.used = true;
        slot.submit_sequence = nextSequenceLocked();
        slot.job = std::move(job);
        advanceHighWater(flow_high_water_[flow_index], slot.job);
        updateMailboxLocked(slot.job, slot.submit_sequence);
        ++stats_.accepted;
        ++stats_.current_depth;
        stats_.peak_depth = std::max(stats_.peak_depth, stats_.current_depth);
        return SchedulerSubmitStatus::Added;
    }

    ++stats_.capacity_rejections;
    return SchedulerSubmitStatus::RejectedCapacity;
}

/**
 * @brief 从调度器取出一个待执行任务
 * @param now_mono_ns 当前时间戳
 * @param output 输出参数，接收取出的任务
 * @return 取出状态
 *
 * 调度算法（三层混合）：
 * 1. 优先级层：Fixed(Person/PPE) > Specific > Maintenance
 * 2. DRR 层：同优先级内按 deficit 配额选流
 * 3. EDF 层：同流内按 deadline 选任务
 * 4. 平局：最久未服务 + 稳定 stream_id
 *
 * 调度步骤：
 * 1. 清理过期任务
 * 2. 第一遍：收集最高优先级内的所有就绪任务
 * 3. 第二遍：DRR 配额注入（若全为0则补充 quantum）
 * 4. 第三遍：选择 deficit 最大或最久未服务的流，deadline 作为平局条件
 * 5. 扣除 DRR 配额，更新 last_served_ns
 */
SchedulerTakeStatus InferenceScheduler::tryTake(
    std::int64_t now_mono_ns,
    InferenceJob& output) {
    if (now_mono_ns <= 0) return SchedulerTakeStatus::InvalidTime;

    InferenceJob retired_output;
    std::array<InferenceJob, kInferenceSchedulerMaxCapacity> expired_jobs{};
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) return SchedulerTakeStatus::Stopped;
    purgeExpiredLocked(now_mono_ns, expired_jobs);  // 清理过期任务
    if (stats_.current_depth == 0) return SchedulerTakeStatus::Empty;

    constexpr std::size_t kMaxCandidates = kInferenceSchedulerMaxCapacity;
    struct ReadyCandidate {
        std::size_t slot_index = kInferenceSchedulerMaxCapacity;
        std::size_t flow_index = kMailboxCount;
    };
    std::array<ReadyCandidate, kMaxCandidates> candidates{};
    std::size_t candidate_count = 0;
    SchedulePriority best_priority = SchedulePriority::Maintenance;
    bool have_best_priority = false;

    // 第一遍：收集最高优先级内的所有就绪任务。不能先用全局 EDF
    // 排除稍晚 deadline 的固定任务，否则 PPE 会在高频 Person 下长期饿死。
    const auto collectReadyCandidates = [&] {
        for (std::size_t index = 0; index < slots_.size(); ++index) {
            const auto& slot = slots_[index];
            if (!slot.used || slot.job.release_ns > now_mono_ns) continue;  // 未到释放时间
            if (now_mono_ns > slot.job.expire_ns) continue;  // 已过期

            const auto priority = taskPriority(slot.job.task_class);

            if (!have_best_priority || priority < best_priority) {
                // 更高优先级，清空候选
                best_priority = priority;
                candidate_count = 0;
                have_best_priority = true;
            } else if (priority > best_priority) {
                continue;  // 优先级更低，跳过
            }
            if (candidate_count < kMaxCandidates) {
                candidates[candidate_count++] =
                    ReadyCandidate{index, flowMailboxIndex(slot.job)};
            }
        }
    };
    collectReadyCandidates();

    if (candidate_count == 0) return SchedulerTakeStatus::NotReady;

    // 第二遍：DRR 配额注入
    const auto refillDrrIfNeeded = [&] {
        std::int64_t max_deficit = -1;
        for (std::size_t i = 0; i < candidate_count; ++i) {
            const auto fidx = candidates[i].flow_index;
            if (fidx < kMailboxCount) {
                max_deficit = std::max<std::int64_t>(
                    max_deficit,
                    static_cast<std::int64_t>(flow_quotas_[fidx].deficit));
            }
        }
        if (max_deficit > 0) return;

        // 全0，注入 quantum
        constexpr std::uint32_t kDrrQuantumUs = 1000;
        for (std::size_t i = 0; i < candidate_count; ++i) {
            const auto fidx = candidates[i].flow_index;
            if (fidx < kMailboxCount) {
                flow_quotas_[fidx].deficit += kDrrQuantumUs;
            }
        }
    };
    refillDrrIfNeeded();

    // 第三遍：DRR 选择。已过 deadline 的任务先按 EDF 抢救；普通固定任务
    // 先看配额和最久未服务，deadline 只作为公平性平局后的排序条件。
    auto betterCandidate = [&](const ReadyCandidate& candidate_meta,
                               const ReadyCandidate& incumbent_meta) {
        const auto& candidate = slots_[candidate_meta.slot_index];
        const auto& incumbent = slots_[incumbent_meta.slot_index];
        const auto candidate_fidx = candidate_meta.flow_index;
        const auto incumbent_fidx = incumbent_meta.flow_index;
        const bool candidate_urgent = candidate.job.deadline_ns <= now_mono_ns;
        const bool incumbent_urgent = incumbent.job.deadline_ns <= now_mono_ns;
        if (candidate_urgent != incumbent_urgent) return candidate_urgent;
        if (candidate_urgent &&
            candidate.job.deadline_ns != incumbent.job.deadline_ns) {
            return candidate.job.deadline_ns < incumbent.job.deadline_ns;
        }

        const auto candidate_deficit = candidate_fidx < kMailboxCount
            ? static_cast<std::int64_t>(flow_quotas_[candidate_fidx].deficit)
            : -1LL;
        const auto incumbent_deficit = incumbent_fidx < kMailboxCount
            ? static_cast<std::int64_t>(flow_quotas_[incumbent_fidx].deficit)
            : -1LL;
        if (candidate_deficit != incumbent_deficit) {
            return candidate_deficit > incumbent_deficit;
        }

        const auto candidate_last_served = candidate_fidx < kMailboxCount
            ? flow_quotas_[candidate_fidx].last_served_ns
            : std::numeric_limits<std::int64_t>::max();
        const auto incumbent_last_served = incumbent_fidx < kMailboxCount
            ? flow_quotas_[incumbent_fidx].last_served_ns
            : std::numeric_limits<std::int64_t>::max();
        if (candidate_last_served != incumbent_last_served) {
            return candidate_last_served < incumbent_last_served;
        }

        if (candidate.job.deadline_ns != incumbent.job.deadline_ns) {
            return candidate.job.deadline_ns < incumbent.job.deadline_ns;
        }
        if (candidate.submit_sequence != incumbent.submit_sequence) {
            return candidate.submit_sequence < incumbent.submit_sequence;
        }
        return mailboxIndex(candidate.job) < mailboxIndex(incumbent.job);
    };

    ReadyCandidate selected = candidates[0];
    for (std::size_t i = 1; i < candidate_count; ++i) {
        if (betterCandidate(candidates[i], selected)) {
            selected = candidates[i];
        }
    }

    auto& slot = slots_[selected.slot_index];
    const auto fidx = selected.flow_index;
    const std::uint64_t est_cost = slot.job.estimated_cost_us;
    if (fidx < kMailboxCount) {
        flow_quotas_[fidx].deficit = (flow_quotas_[fidx].deficit >= est_cost) ?
            (flow_quotas_[fidx].deficit - est_cost) : 0;  // 扣除配额
        flow_quotas_[fidx].last_served_ns = now_mono_ns;  // 更新服务时间
        last_taken_flow_index_ = fidx;  // 记录最近服务流
        last_estimated_cost_us_ = est_cost;  // 记录预估时间
    }

    // 清空对应邮箱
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

/**
 * @brief 查询调度器是否正在运行
 * @return true 运行中；false 已停止
 */
bool InferenceScheduler::running() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_;
}

/**
 * @brief 查询当前队列深度（待执行任务数）
 * @return 任务数量
 */
std::size_t InferenceScheduler::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_.current_depth;
}

/**
 * @brief 查询调度器容量配置
 * @return 最大可容纳任务数
 */
std::size_t InferenceScheduler::capacity() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return configured_capacity_;
}

/**
 * @brief 查询最近释放时间
 * @return 最近一个任务到达释放时间的时间戳，0表示无任务
 */
std::int64_t InferenceScheduler::nextReleaseNs() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) return 0;
    std::int64_t next_release = 0;
    for (const auto& slot : slots_) {
        if (!slot.used) continue;
        if (next_release == 0 || slot.job.release_ns < next_release) {
            next_release = slot.job.release_ns;
        }
    }
    return next_release;
}

/**
 * @brief 获取调度器统计快照
 * @return InferenceSchedulerStats 包含各类计数
 */
InferenceSchedulerStats InferenceScheduler::statsSnapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

/**
 * @brief 获取任务对应的邮箱索引
 * @param job 推理任务
 * @return 邮箱索引，超出范围返回 kMailboxCount
 */
std::size_t InferenceScheduler::mailboxIndex(const InferenceJob& job) {
    const auto idx = streamIndex(job.stream_id);
    if (!idx) return kMailboxCount;
    return mailboxIndex(*idx, job.task_class);
}

/**
 * @brief 根据流索引和任务类型计算邮箱索引
 * @param stream_index 流索引 [0, kStreamCount)
 * @param task_class 任务类型
 * @return 邮箱索引，超出范围返回 kMailboxCount
 *
 * 邮箱布局：
 * - Person:   kPersonMailboxOffset + stream_index
 * - Ppe:      kPpeMailboxOffset + stream_index
 * - Specific: kSpecificMailboxOffset + stream_index
 */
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

/**
 * @brief 将任务类型映射为调度优先级
 * @param task_class 任务类型
 * @return SchedulePriority 枚举值
 *
 * 优先级顺序：Fixed(0) < Specific(1) < Maintenance(2)
 * - Person/PPE → Fixed（固定任务，最高优先级）
 * - Specific → Specific（扩展任务）
 * - Maintenance → Maintenance（维护任务）
 */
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

/**
 * @brief 获取任务对应的流邮箱索引（与 mailboxIndex 相同）
 */
std::size_t InferenceScheduler::flowMailboxIndex(const InferenceJob& job) {
    return mailboxIndex(job);
}

/**
 * @brief 更新邮箱元数据（Mailbox 层合并机制）
 * @param job 已接受任务
 * @param submit_sequence 已分配的提交序号
 *
 * 邮箱只记录同路同类是否已有最新任务，不持有完整 InferenceJob 副本；
 * 真实任务对象统一由 slots_ 管理，避免替换时复制模型句柄。
 */
void InferenceScheduler::updateMailboxLocked(
    const InferenceJob& job,
    std::uint64_t submit_sequence) {
    const auto mb_idx = mailboxIndex(job);
    if (mb_idx >= kMailboxCount) return;

    auto& mb = mailboxes_[mb_idx];
    mb.used = true;
    mb.submit_sequence = submit_sequence;
    mb.frame_id = job.frame_id;
    mb.capture_mono_ns = job.capture_mono_ns;
}

/**
 * @brief 检查 Slot 与 Job 是否属于同一流
 * @param slot 槽位
 * @param job 任务
 * @return true 同流（同 stream_id + 同 task_class）
 */
bool InferenceScheduler::sameFlow(
    const Slot& slot,
    const InferenceJob& job) {
    return slot.used &&
           slot.job.stream_id == job.stream_id &&
           slot.job.task_class == job.task_class;
}

/**
 * @brief 比较候选任务与当前流高水位的模型新旧程度
 * @param candidate 候选任务
 * @param current 当前高水位标记
 * @return IdentityOrder：Newer/Newer/Same
 *
 * 比较顺序：registration_order → model_generation
 */
InferenceScheduler::IdentityOrder InferenceScheduler::compareIdentity(
    const InferenceJob& candidate,
    const FlowHighWater& current) {
    const auto candidate_entry = candidate.model_handle.entry();
    if (!candidate_entry) return IdentityOrder::Older;
    if (candidate_entry->registration_order < current.registration_order) {
        return IdentityOrder::Older;
    }
    if (candidate_entry->registration_order > current.registration_order) {
        return IdentityOrder::Newer;
    }
    if (candidate.model_generation < current.model_generation) {
        return IdentityOrder::Older;
    }
    if (candidate.model_generation > current.model_generation) {
        return IdentityOrder::Newer;
    }
    return IdentityOrder::Same;
}

/**
 * @brief 比较候选任务的帧是否比当前高水位更新
 * @param candidate 候选任务
 * @param current 当前高水位标记
 * @return true 候选的 frame_id 和 capture_mono_ns 都更大
 *
 * 条件：frame_id ↑ 且 capture_mono_ns ↑
 */
bool InferenceScheduler::newerFrame(
    const InferenceJob& candidate,
    const FlowHighWater& current) {
    return candidate.frame_id > current.frame_id &&
           candidate.capture_mono_ns > current.capture_mono_ns;
}

/**
 * @brief 计算任务的流索引
 * @param job 推理任务
 * @return 流索引，超出范围返回 kInferenceSchedulerMaxCapacity
 *
 * 流索引 = stream_index * kInferenceTaskClassesPerStream + (task_value - 1)
 */
std::size_t InferenceScheduler::flowIndex(const InferenceJob& job) {
    const auto stream_index = streamIndex(job.stream_id);
    const auto task_value = static_cast<std::size_t>(job.task_class);
    if (!stream_index || task_value == 0 || task_value > kInferenceTaskClassesPerStream) {
        return kInferenceSchedulerMaxCapacity;  // 无效
    }
    return *stream_index * kInferenceTaskClassesPerStream + (task_value - 1);
}

/**
 * @brief 更新流高水位标记
 * @param high_water 待更新的高水位引用
 * @param accepted 已接受的任务
 *
 * 记录最新任务的模型信息和帧信息，用于 Stale 检测
 */
void InferenceScheduler::advanceHighWater(
    FlowHighWater& high_water,
    const InferenceJob& accepted) {
    const auto entry = accepted.model_handle.entry();
    if (!entry) return;
    high_water.initialized = true;
    high_water.registration_order = entry->registration_order;  // 模型注册顺序
    high_water.model_generation = accepted.model_generation;     // 模型代数
    high_water.frame_id = accepted.frame_id;                       // 帧ID
    high_water.capture_mono_ns = accepted.capture_mono_ns;         // 捕获时间
}

/**
 * @brief 清理已过期任务（内部调用，需持有锁）
 * @param now_mono_ns 当前时间戳
 * @param retired 输出参数，接收被清理的任务
 * @return 清理的任务数量
 *
 * 遍历所有 Slot，将 expire_ns < now_mono_ns 的任务标记为过期
 */
std::size_t InferenceScheduler::purgeExpiredLocked(
    std::int64_t now_mono_ns,
    std::array<InferenceJob,
               kInferenceSchedulerMaxCapacity>& retired) {
    std::size_t retired_count = 0;
    for (auto& slot : slots_) {
        if (!slot.used || now_mono_ns <= slot.job.expire_ns) continue;
        const auto mb_idx = mailboxIndex(slot.job);
        if (mb_idx < kMailboxCount) {
            mailboxes_[mb_idx] = {};  // 清空对应邮箱
        }
        retired[retired_count++] = std::move(slot.job);
        slot = {};
        --stats_.current_depth;  // 减少计数
        ++stats_.expired;        // 过期统计
    }
    return retired_count;
}

/**
 * @brief 生成下一个提交序列号（内部调用，需持有锁）
 * @return 序列号
 *
 * 序列号溢出时（接近最大值），重新整理所有 Slot 的序列号，
 * 按提交顺序重排为 1, 2, 3, ...
 */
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
            slots_[order[index]].submit_sequence = index + 1;  // 重排为 1, 2, 3...
        }
        next_submit_sequence_ = count + 1;
    }
    return next_submit_sequence_++;
}

/**
 * @brief 清空所有任务（内部调用，需持有锁）
 * @param retired 输出参数，接收被清空的任务
 *
 * 重置：
 * - 所有 Slot 和 Mailbox
 * - DRR 配额
 * - 统计计数
 */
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
    for (auto& mb : mailboxes_) {
        mb = {};
    }
    flow_quotas_.fill({});                    // 重置 DRR 配额
    last_taken_flow_index_ = kMailboxCount;  // 重置最近服务流
    last_estimated_cost_us_ = 0;
    stats_.current_depth = 0;
}

/**
 * @brief 获取提交状态枚举值的字符串名称
 * @param status 提交状态
 * @return 状态名称字符串
 */
const char* schedulerSubmitStatusName(SchedulerSubmitStatus status) {
    switch (status) {
        case SchedulerSubmitStatus::Added: return "added";
        case SchedulerSubmitStatus::Replaced: return "replaced";
        case SchedulerSubmitStatus::RejectedStopped: return "rejected_stopped";
        case SchedulerSubmitStatus::RejectedInvalid: return "rejected_invalid";
        case SchedulerSubmitStatus::RejectedExpired: return "rejected_expired";
        case SchedulerSubmitStatus::RejectedStale: return "rejected_stale";
        case SchedulerSubmitStatus::RejectedCapacity: return "rejected_capacity";
        case SchedulerSubmitStatus::RejectedCapacityUtilization: return "rejected_capacity_utilization";
    }
    return "unknown";
}

/**
 * @brief 获取取出状态枚举值的字符串名称
 * @param status 取出状态
 * @return 状态名称字符串
 */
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
