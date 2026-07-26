#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "data_processing/postprocess.h"
#include "pipeline/inference_job.h"

namespace pipeline {

// Person + PPE + camera1..5/IMX415 六个 Specific 槽。结果使用 count
// 遍历，不再受 8-bit model mask 的位含义约束。
inline constexpr std::size_t kMaxCollectedInferenceResults = 8;
inline constexpr std::uint16_t kNoInferenceModelSlot =
    std::numeric_limits<std::uint16_t>::max();
inline constexpr std::uint16_t kCompatibleInferenceModelSlotCount = 4;
inline constexpr std::uint16_t kPersonInferenceModelSlot = 0;
inline constexpr std::uint16_t kPpeInferenceModelSlot = 2;

struct CollectedInferenceResult {
    StreamId stream_id = StreamId::Invalid;
    InferenceTaskClass task_class = InferenceTaskClass::Invalid;
    std::uint16_t model_slot = kNoInferenceModelSlot;
    ModelHandle model_handle;
    ModelRegistry::EntryPtr model_entry;
    std::uint32_t model_generation = 0;
    detect_result_group_t detections{};

    bool matches(
        StreamId expected_stream,
        InferenceTaskClass expected_task) const {
        return stream_id == expected_stream && task_class == expected_task;
    }
};

enum class ResultCollectionAppendStatus : std::uint8_t {
    Added = 0,
    RejectedInvalid,
    RejectedDuplicate,
    RejectedFull,
};

class InferenceResultCollection {
public:
    ResultCollectionAppendStatus append(
        StreamId stream_id,
        InferenceTaskClass task_class,
        std::uint16_t model_slot,
        const ModelHandle& model_handle,
        std::uint32_t model_generation,
        const detect_result_group_t& detections);

    const CollectedInferenceResult* find(
        StreamId stream_id,
        InferenceTaskClass task_class) const;

    const CollectedInferenceResult* findModelSlot(
        StreamId stream_id,
        std::uint16_t model_slot) const;

    const CollectedInferenceResult* begin() const {
        return items_.data();
    }

    const CollectedInferenceResult* end() const {
        return items_.data() + count_;
    }

    std::size_t size() const { return count_; }
    constexpr std::size_t capacity() const {
        return kMaxCollectedInferenceResults;
    }
    bool empty() const { return count_ == 0; }
    bool full() const { return count_ == items_.size(); }
    void clear();

private:
    std::array<CollectedInferenceResult,
               kMaxCollectedInferenceResults> items_{};
    std::size_t count_ = 0;
};

const char* resultCollectionAppendStatusName(
    ResultCollectionAppendStatus status);

}  // namespace pipeline
