#include "pipeline/inference_result_collection.h"

#include <algorithm>

namespace pipeline {
namespace {

detect_result_group_t copyDetections(
    const detect_result_group_t& source,
    std::uint16_t model_slot) {
    detect_result_group_t target{};
    target.id = source.id;
    target.count = std::clamp(source.count, 0, OBJ_NUMB_MAX_SIZE);
    for (int index = 0; index < target.count; ++index) {
        target.results[index] = source.results[index];
    }
    sanitize_detection_group_for_model_slot(
        model_slot == kNoInferenceModelSlot ? -1 : static_cast<int>(model_slot),
        &target);
    return target;
}

bool validCompatibleSlot(
    InferenceTaskClass task_class,
    std::uint16_t model_slot) {
    if (model_slot == kNoInferenceModelSlot) {
        return task_class == InferenceTaskClass::Specific ||
               task_class == InferenceTaskClass::Maintenance;
    }
    if (model_slot >= kCompatibleInferenceModelSlotCount) return false;
    switch (task_class) {
        case InferenceTaskClass::Person:
            return model_slot == kPersonInferenceModelSlot;
        case InferenceTaskClass::Ppe:
            return model_slot == kPpeInferenceModelSlot;
        case InferenceTaskClass::Specific:
            return model_slot != kPersonInferenceModelSlot &&
                   model_slot != kPpeInferenceModelSlot;
        case InferenceTaskClass::Maintenance:
        case InferenceTaskClass::Invalid:
            return false;
    }
    return false;
}

}  // namespace

ResultCollectionAppendStatus InferenceResultCollection::append(
    StreamId stream_id,
    InferenceTaskClass task_class,
    std::uint16_t model_slot,
    const ModelHandle& model_handle,
    std::uint32_t model_generation,
    const detect_result_group_t& detections) {
    const auto entry = model_handle.entry();
    const bool valid_model =
        entry &&
        entry->generation == model_generation &&
        (entry->context_state == ModelContextState::Ready ||
         entry->context_state == ModelContextState::Retired);
    if (!isValidStreamId(stream_id) ||
        !isValidInferenceTaskClass(task_class) ||
        !model_handle ||
        model_generation == 0 ||
        !valid_model ||
        !validCompatibleSlot(task_class, model_slot) ||
        detections.count < 0 ||
        detections.count > OBJ_NUMB_MAX_SIZE) {
        return ResultCollectionAppendStatus::RejectedInvalid;
    }

    for (std::size_t index = 0; index < count_; ++index) {
        const auto& item = items_[index];
        if (item.stream_id == stream_id &&
            (item.task_class == task_class ||
             (model_slot != kNoInferenceModelSlot &&
              item.model_slot == model_slot))) {
            return ResultCollectionAppendStatus::RejectedDuplicate;
        }
    }
    if (full()) return ResultCollectionAppendStatus::RejectedFull;

    auto& item = items_[count_++];
    item.stream_id = stream_id;
    item.task_class = task_class;
    item.model_slot = model_slot;
    item.model_handle = model_handle;
    item.model_entry = entry;
    item.model_generation = model_generation;
    item.detections = copyDetections(detections, model_slot);
    return ResultCollectionAppendStatus::Added;
}

const CollectedInferenceResult* InferenceResultCollection::find(
    StreamId stream_id,
    InferenceTaskClass task_class) const {
    for (std::size_t index = count_; index > 0; --index) {
        const auto& item = items_[index - 1];
        if (item.matches(stream_id, task_class)) return &item;
    }
    return nullptr;
}

const CollectedInferenceResult* InferenceResultCollection::findModelSlot(
    StreamId stream_id,
    std::uint16_t model_slot) const {
    if (model_slot == kNoInferenceModelSlot ||
        model_slot >= kCompatibleInferenceModelSlotCount) {
        return nullptr;
    }
    for (std::size_t index = count_; index > 0; --index) {
        const auto& item = items_[index - 1];
        if (item.stream_id == stream_id && item.model_slot == model_slot) {
            return &item;
        }
    }
    return nullptr;
}

void InferenceResultCollection::clear() {
    for (std::size_t index = 0; index < count_; ++index) {
        items_[index] = {};
    }
    count_ = 0;
}

const char* resultCollectionAppendStatusName(
    ResultCollectionAppendStatus status) {
    switch (status) {
        case ResultCollectionAppendStatus::Added: return "added";
        case ResultCollectionAppendStatus::RejectedInvalid:
            return "rejected_invalid";
        case ResultCollectionAppendStatus::RejectedDuplicate:
            return "rejected_duplicate";
        case ResultCollectionAppendStatus::RejectedFull:
            return "rejected_full";
    }
    return "unknown";
}

}  // namespace pipeline
