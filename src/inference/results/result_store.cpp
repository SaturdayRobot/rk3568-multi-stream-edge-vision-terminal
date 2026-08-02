/**
 * @file result_store.cpp
 * @brief 推理结果存储实现
 *
 * 负责存储和检索最新帧的推理结果，支持：
 * - 同一流同类任务的最新结果覆盖旧结果
 * - 模型代次验证：确保结果与当前模型版本一致
 * - 发布序列追踪：按 FIFO 顺序管理结果生命周期
 */

#include "inference/results/result_store.h"

#include <algorithm>
#include <limits>
#include <mutex>

namespace pipeline {
namespace {

/**
 * @brief 复制并预处理检测结果
 * @param source 源检测结果
 * @param task_class 任务类型
 * @return 复制并过滤后的结果
 *
 * 按任务类型设置模型槽位，然后调用 sanitize_detection_group_for_model_slot
 * 过滤无效类别。
 */
detect_result_group_t copyDetections(
    const detect_result_group_t& source,
    InferenceTaskClass task_class) {
    detect_result_group_t target{};
    target.id = source.id;
    target.count = std::clamp(source.count, 0, OBJ_NUMB_MAX_SIZE);
    for (int index = 0; index < target.count; ++index) {
        target.results[index] = source.results[index];
    }
    int model_slot = -1;
    if (task_class == InferenceTaskClass::Person) {
        model_slot = 0;
    } else if (task_class == InferenceTaskClass::Ppe) {
        model_slot = 2;
    }
    sanitize_detection_group_for_model_slot(model_slot, &target);
    return target;
}

}  // namespace

/**
 * @brief 判断槽位是否与推理任务属于同一流
 * @param slot 结果存储槽位
 * @param job 推理任务
 * @return 是否为同一流
 *
 * 同一流的判断标准：流ID、任务类型、模型句柄、模型代次都相同
 */
bool ResultStore::sameFlow(
    const Slot& slot,
    const InferenceJob& job) {
    return slot.used &&
           slot.record.stream_id == job.stream_id &&
           slot.record.task_class == job.task_class &&
           slot.record.model_handle == job.model_handle &&
           slot.record.model_generation == job.model_generation;
}

/**
 * @brief 校验发布结果的合法性
 * @param job 推理任务
 * @param entry 模型注册条目
 * @param detections 检测结果
 * @param completed_mono_ns 完成时间戳
 * @return 是否合法
 *
 * 校验内容：
 * - 流ID、帧ID、时间戳有效性
 * - 模型代次一致性
 * - 时间约束：capture < release < deadline < expire
 * - 检测数量范围
 */
bool ResultStore::validPublishIdentity(
    const InferenceJob& job,
    const ModelRegistry::EntryPtr& entry,
    const detect_result_group_t& detections,
    std::int64_t completed_mono_ns) {
    const bool model_can_have_result =
        entry &&
        (entry->context_state == ModelContextState::Ready ||
         entry->context_state == ModelContextState::Retired);
    return isValidStreamId(job.stream_id) &&
           job.frame_id > 0 &&
           job.capture_mono_ns > 0 &&
           job.model_handle &&
           job.model_generation > 0 &&
           model_can_have_result &&
           entry->generation == job.model_generation &&
           isValidInferenceTaskClass(job.task_class) &&
           job.release_ns >= job.capture_mono_ns &&
           job.deadline_ns > job.release_ns &&
           job.expire_ns >= job.deadline_ns &&
           completed_mono_ns >= job.release_ns &&
           detections.count >= 0 &&
           detections.count <= OBJ_NUMB_MAX_SIZE;
}

/**
 * @brief 分配下一个发布序列号（原子递增）
 *
 * 当序列号达到最大值时，重置并重新分配：
 * 1. 遍历所有已用槽位，按序列号排序
 * 2. 重新分配 1~count 的连续序列号
 * 3. 返回 max + 1 作为下一个序列号
 */
std::uint64_t ResultStore::nextSequenceLocked() {
    if (next_publish_sequence_ !=
        std::numeric_limits<std::uint64_t>::max()) {
        return next_publish_sequence_++;
    }

    std::array<std::size_t, kResultStoreCapacity> order{};
    std::size_t count = 0;
    for (std::size_t index = 0; index < slots_.size(); ++index) {
        if (slots_[index].used) order[count++] = index;
    }
    std::sort(order.begin(), order.begin() + count,
              [this](std::size_t lhs, std::size_t rhs) {
                  return slots_[lhs].publish_sequence <
                         slots_[rhs].publish_sequence;
              });
    for (std::size_t rank = 0; rank < count; ++rank) {
        slots_[order[rank]].publish_sequence = rank + 1;
    }
    next_publish_sequence_ = count + 1;
    return next_publish_sequence_++;
}

/**
 * @brief 发布推理结果
 * @param job 推理任务
 * @param detections 检测结果
 * @param completed_mono_ns 完成时间戳
 * @return 发布状态
 *
 * 发布策略：
 * 1. 同流同类任务：用新结果替换旧结果
 * 2. 新流新任务：占用第一个空槽位
 * 3. 存储已满：驱逐最老的（序列号最小）结果
 *
 * 时间有效性：completion_time 必须在 release_ns 之后，否则拒绝
 */
ResultPublishStatus ResultStore::publish(
    const InferenceJob& job,
    const detect_result_group_t& detections,
    std::int64_t completed_mono_ns) {
    const auto entry = job.model_handle.entry();
    if (!validPublishIdentity(job, entry, detections, completed_mono_ns)) {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        ++stats_.invalid_rejections;
        return ResultPublishStatus::RejectedInvalid;
    }
    if (completed_mono_ns > job.expire_ns) {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        ++stats_.expired_rejections;
        return ResultPublishStatus::RejectedExpired;
    }

    InferenceResultRecord replacement;
    replacement.stream_id = job.stream_id;
    replacement.task_class = job.task_class;
    replacement.model_handle = job.model_handle;
    replacement.model_entry = entry;
    replacement.model_generation = job.model_generation;
    replacement.frame_id = job.frame_id;
    replacement.capture_mono_ns = job.capture_mono_ns;
    replacement.completed_mono_ns = completed_mono_ns;
    replacement.detections = copyDetections(detections, job.task_class);

    InferenceResultRecord retired;
    ResultPublishStatus status = ResultPublishStatus::Published;
    {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        std::size_t target = slots_.size();
        std::size_t first_empty = slots_.size();
        std::size_t oldest = slots_.size();
        for (std::size_t index = 0; index < slots_.size(); ++index) {
            const auto& slot = slots_[index];
            if (sameFlow(slot, job)) {
                target = index;
                break;
            }
            if (!slot.used && first_empty == slots_.size()) {
                first_empty = index;
            }
            if (slot.used &&
                (oldest == slots_.size() ||
                 slot.publish_sequence < slots_[oldest].publish_sequence)) {
                oldest = index;
            }
        }

        if (target != slots_.size()) {
            const auto& current = slots_[target].record;
            if (job.capture_mono_ns <= current.capture_mono_ns ||
                job.frame_id <= current.frame_id) {
                ++stats_.stale_rejections;
                return ResultPublishStatus::RejectedStale;
            }
            retired = std::move(slots_[target].record);
            status = ResultPublishStatus::ReplacedLatest;
            ++stats_.replacements;
        } else if (first_empty != slots_.size()) {
            target = first_empty;
            ++stats_.current;
        } else {
            target = oldest;
            retired = std::move(slots_[target].record);
            ++stats_.evictions;
        }

        auto& slot = slots_[target];
        slot.used = true;
        slot.publish_sequence = nextSequenceLocked();
        slot.record = std::move(replacement);
        ++stats_.published;
    }
    return status;
}

/**
 * @brief 获取指定流的最新结果
 * @param stream_id 流标识
 * @param task_class 任务类型
 * @param model_handle 模型句柄
 * @param model_generation 模型代次
 * @return 最新结果，未找到返回空
 *
 * 按 流+任务+模型 组合精确查找
 */
std::optional<InferenceResultRecord> ResultStore::latest(
    StreamId stream_id,
    InferenceTaskClass task_class,
    const ModelHandle& model_handle,
    std::uint32_t model_generation) const {
    if (!isValidStreamId(stream_id) ||
        !isValidInferenceTaskClass(task_class) ||
        !model_handle ||
        model_generation == 0 ||
        model_handle.generation() != model_generation) {
        return std::nullopt;
    }

    std::shared_lock<std::shared_mutex> lock(mutex_);
    for (const auto& slot : slots_) {
        if (slot.used &&
            slot.record.stream_id == stream_id &&
            slot.record.task_class == task_class &&
            slot.record.model_handle == model_handle &&
            slot.record.model_generation == model_generation) {
            return slot.record;
        }
    }
    return std::nullopt;
}

/**
 * @brief 清空指定流的所有结果
 * @param stream_id 流标识
 * @return 清空的数量
 */
std::size_t ResultStore::clearStream(StreamId stream_id) {
    if (!isValidStreamId(stream_id)) return 0;
    std::size_t removed = 0;
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto& slot : slots_) {
        if (!slot.used || slot.record.stream_id != stream_id) continue;
        slot = {};
        ++removed;
    }
    stats_.current -= removed;
    return removed;
}

/**
 * @brief 清空指定模型的所有结果
 * @param model_handle 模型句柄
 * @param model_generation 模型代次
 * @return 清空的数量
 *
 * 用于模型热切换时清除旧代次的缓存结果
 */
std::size_t ResultStore::clearModel(
    const ModelHandle& model_handle,
    std::uint32_t model_generation) {
    if (!model_handle ||
        model_generation == 0 ||
        model_handle.generation() != model_generation) {
        return 0;
    }
    std::size_t removed = 0;
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto& slot : slots_) {
        if (!slot.used ||
            slot.record.model_handle != model_handle ||
            slot.record.model_generation != model_generation) {
            continue;
        }
        slot = {};
        ++removed;
    }
    stats_.current -= removed;
    return removed;
}

/**
 * @brief 清空所有结果并重置统计
 */
void ResultStore::clear() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    for (auto& slot : slots_) slot = {};
    stats_.current = 0;
}

std::size_t ResultStore::size() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return stats_.current;
}

ResultStoreStats ResultStore::statsSnapshot() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return stats_;
}

const char* resultPublishStatusName(ResultPublishStatus status) {
    switch (status) {
        case ResultPublishStatus::Published: return "published";
        case ResultPublishStatus::ReplacedLatest: return "replaced_latest";
        case ResultPublishStatus::RejectedInvalid: return "rejected_invalid";
        case ResultPublishStatus::RejectedStale: return "rejected_stale";
        case ResultPublishStatus::RejectedExpired: return "rejected_expired";
    }
    return "unknown";
}

}  // namespace pipeline
