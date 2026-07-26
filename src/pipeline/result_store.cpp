#include "pipeline/result_store.h"

#include <algorithm>
#include <limits>
#include <mutex>

namespace pipeline {
namespace {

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

bool ResultStore::sameFlow(
    const Slot& slot,
    const InferenceJob& job) {
    return slot.used &&
           slot.record.stream_id == job.stream_id &&
           slot.record.task_class == job.task_class &&
           slot.record.model_handle == job.model_handle &&
           slot.record.model_generation == job.model_generation;
}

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
