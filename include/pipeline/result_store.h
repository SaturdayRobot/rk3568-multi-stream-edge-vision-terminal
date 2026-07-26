#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <string_view>

#include "data_processing/postprocess.h"
#include "pipeline/inference_job.h"

namespace pipeline {

inline constexpr std::size_t kResultStoreCapacity = 64;

struct InferenceResultRecord {
    StreamId stream_id = StreamId::Invalid;
    InferenceTaskClass task_class = InferenceTaskClass::Invalid;
    ModelHandle model_handle;
    ModelRegistry::EntryPtr model_entry;
    std::uint32_t model_generation = 0;
    std::uint64_t frame_id = 0;
    std::int64_t capture_mono_ns = 0;
    std::int64_t completed_mono_ns = 0;
    detect_result_group_t detections{};

    std::string_view modelId() const {
        return model_entry ? std::string_view(
                                 model_entry->registration.model_id)
                           : std::string_view{};
    }

    std::string_view modelVersion() const {
        return model_entry ? std::string_view(
                                 model_entry->registration.version)
                           : std::string_view{};
    }
};

enum class ResultPublishStatus : std::uint8_t {
    Published = 0,
    ReplacedLatest,
    RejectedInvalid,
    RejectedStale,
    RejectedExpired,
};

struct ResultStoreStats {
    std::uint64_t published = 0;
    std::uint64_t replacements = 0;
    std::uint64_t invalid_rejections = 0;
    std::uint64_t stale_rejections = 0;
    std::uint64_t expired_rejections = 0;
    std::uint64_t evictions = 0;
    std::size_t current = 0;
    std::size_t capacity = kResultStoreCapacity;
};

class ResultStore {
public:
    ResultStore() = default;
    ResultStore(const ResultStore&) = delete;
    ResultStore& operator=(const ResultStore&) = delete;

    ResultPublishStatus publish(
        const InferenceJob& job,
        const detect_result_group_t& detections,
        std::int64_t completed_mono_ns);

    std::optional<InferenceResultRecord> latest(
        StreamId stream_id,
        InferenceTaskClass task_class,
        const ModelHandle& model_handle,
        std::uint32_t model_generation) const;

    std::size_t clearStream(StreamId stream_id);
    std::size_t clearModel(
        const ModelHandle& model_handle,
        std::uint32_t model_generation);
    void clear();

    std::size_t size() const;
    constexpr std::size_t capacity() const { return kResultStoreCapacity; }
    ResultStoreStats statsSnapshot() const;

private:
    struct Slot {
        bool used = false;
        std::uint64_t publish_sequence = 0;
        InferenceResultRecord record;
    };

    static bool sameFlow(
        const Slot& slot,
        const InferenceJob& job);
    static bool validPublishIdentity(
        const InferenceJob& job,
        const ModelRegistry::EntryPtr& entry,
        const detect_result_group_t& detections,
        std::int64_t completed_mono_ns);
    std::uint64_t nextSequenceLocked();

    mutable std::shared_mutex mutex_;
    std::array<Slot, kResultStoreCapacity> slots_{};
    std::uint64_t next_publish_sequence_ = 1;
    ResultStoreStats stats_{};
};

const char* resultPublishStatusName(ResultPublishStatus status);

}  // namespace pipeline
