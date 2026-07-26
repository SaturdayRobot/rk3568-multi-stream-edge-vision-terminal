#include "pipeline/detection_result_cache.h"

#include "pipeline/detection_stabilizer.h"

namespace pipeline {

DetectionCacheUpdateStatus DetectionResultCache::update(
    StreamId expected_stream,
    const CollectedInferenceResult& result,
    std::int64_t capture_mono_ns) {
    if (!isValidStreamId(expected_stream) ||
        result.stream_id != expected_stream ||
        result.model_slot == kNoInferenceModelSlot ||
        result.model_slot >= detections_.size() ||
        !result.model_handle ||
        !result.model_entry ||
        result.model_generation == 0 ||
        result.model_entry->generation != result.model_generation ||
        result.model_entry->registration_order == 0 ||
        result.detections.count < 0 ||
        result.detections.count > OBJ_NUMB_MAX_SIZE ||
        capture_mono_ns <= 0) {
        return DetectionCacheUpdateStatus::RejectedInvalid;
    }

    const std::size_t slot = result.model_slot;
    const bool same_identity =
        model_handles_[slot] == result.model_handle &&
        generations_[slot] == result.model_generation;
    if (model_handles_[slot] && !same_identity) {
        const auto previous = model_handles_[slot].entry();
        if (previous) {
            const bool same_model_id =
                previous->registration.model_id ==
                result.model_entry->registration.model_id;
            if (same_model_id &&
                result.model_generation <= generations_[slot]) {
                return DetectionCacheUpdateStatus::RejectedStaleGeneration;
            }
            if (!same_model_id &&
                result.model_entry->registration_order <=
                    previous->registration_order) {
                return DetectionCacheUpdateStatus::RejectedStaleIdentity;
            }
        }

        // 模型身份推进时使所有旧检测负载失效，但保留每槽身份和 generation
        // 高水位。这样另一模型的迟到旧结果无法把缓存降回旧代。
        clearPayloads();
    }

    detect_result_group_t stabilized = result.detections;
    if (same_identity && payload_present_[slot]) {
        stabilizeDetections(detections_[slot], stabilized);
    }
    detections_[slot] = stabilized;
    timestamps_[slot] = capture_mono_ns;
    model_handles_[slot] = result.model_handle;
    generations_[slot] = result.model_generation;
    payload_present_[slot] = true;
    valid_ = true;
    return DetectionCacheUpdateStatus::Applied;
}

void DetectionResultCache::clear() {
    clearPayloads();
    model_handles_.fill({});
    generations_.fill(0);
}

void DetectionResultCache::clearPayloads() {
    detections_.fill({});
    timestamps_.fill(0);
    payload_present_.fill(false);
    valid_ = false;
}

bool DetectionResultCache::hasPayload(std::size_t slot) const {
    return slot < payload_present_.size() && payload_present_[slot];
}

std::uint32_t DetectionResultCache::generation(std::size_t slot) const {
    return slot < generations_.size() ? generations_[slot] : 0;
}

const char* detectionCacheUpdateStatusName(
    DetectionCacheUpdateStatus status) {
    switch (status) {
        case DetectionCacheUpdateStatus::Applied:
            return "applied";
        case DetectionCacheUpdateStatus::RejectedInvalid:
            return "rejected_invalid";
        case DetectionCacheUpdateStatus::RejectedStaleGeneration:
            return "rejected_stale_generation";
        case DetectionCacheUpdateStatus::RejectedStaleIdentity:
            return "rejected_stale_identity";
    }
    return "unknown";
}

}  // namespace pipeline
