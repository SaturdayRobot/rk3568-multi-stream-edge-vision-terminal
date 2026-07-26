#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "pipeline/inference_result_collection.h"

namespace pipeline {

enum class DetectionCacheUpdateStatus : std::uint8_t {
    Applied = 0,
    RejectedInvalid,
    RejectedStaleGeneration,
    RejectedStaleIdentity,
};

class DetectionResultCache {
public:
    DetectionCacheUpdateStatus update(
        StreamId expected_stream,
        const CollectedInferenceResult& result,
        std::int64_t capture_mono_ns);

    void clear();
    void clearPayloads();

    bool valid() const { return valid_; }
    bool hasPayload(std::size_t slot) const;
    std::uint32_t generation(std::size_t slot) const;

    const std::array<detect_result_group_t,
                     kCompatibleInferenceModelSlotCount>&
    detections() const {
        return detections_;
    }

    const std::array<std::int64_t,
                     kCompatibleInferenceModelSlotCount>&
    timestamps() const {
        return timestamps_;
    }

private:
    std::array<detect_result_group_t,
               kCompatibleInferenceModelSlotCount> detections_{};
    std::array<std::int64_t,
               kCompatibleInferenceModelSlotCount> timestamps_{};
    std::array<ModelHandle,
               kCompatibleInferenceModelSlotCount> model_handles_{};
    std::array<std::uint32_t,
               kCompatibleInferenceModelSlotCount> generations_{};
    std::array<bool,
               kCompatibleInferenceModelSlotCount> payload_present_{};
    bool valid_ = false;
};

const char* detectionCacheUpdateStatusName(
    DetectionCacheUpdateStatus status);

}  // namespace pipeline
