#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "pipeline/model_registry.h"
#include "pipeline/stream_identity.h"

namespace pipeline {

enum class InferenceTaskClass : std::uint8_t {
    Invalid = 0,
    Person = 1,
    Ppe = 2,
    Specific = 3,
    Maintenance = 4,
};

constexpr bool isValidInferenceTaskClass(InferenceTaskClass task_class) {
    return task_class >= InferenceTaskClass::Person &&
           task_class <= InferenceTaskClass::Maintenance;
}

const char* inferenceTaskClassName(InferenceTaskClass task_class);

enum class InferencePixelFormat : std::uint8_t {
    Invalid = 0,
    Nv12,
    Nv21,
    Nv16,
    Bgr888,
    Rgb888,
};

constexpr bool isValidInferencePixelFormat(InferencePixelFormat pixel_format) {
    return pixel_format >= InferencePixelFormat::Nv12 &&
           pixel_format <= InferencePixelFormat::Rgb888;
}

struct InferenceFrameRef {
    int dma_fd = -1;
    const void* mapped_data = nullptr;
    std::size_t buffer_size = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t width_stride = 0;  // 每行像素跨度；RGB 同样按像素计
    std::uint32_t height_stride = 0;
    InferencePixelFormat pixel_format = InferencePixelFormat::Invalid;
    std::uint16_t rotation = 0;
    std::shared_ptr<void> lease;

    bool valid() const;
};

struct InferenceJob {
    StreamId stream_id = StreamId::Invalid;
    std::uint64_t frame_id = 0;
    std::int64_t capture_mono_ns = 0;
    ModelHandle model_handle;
    std::uint32_t model_generation = 0;
    InferenceTaskClass task_class = InferenceTaskClass::Invalid;
    std::int64_t release_ns = 0;
    std::int64_t deadline_ns = 0;
    std::int64_t expire_ns = 0;
    std::uint32_t estimated_cost_us = 0;
    InferenceFrameRef frame;
};

enum class InferenceJobValidation : std::uint8_t {
    Valid = 0,
    InvalidStream,
    InvalidFrameId,
    InvalidCaptureTime,
    InvalidModelHandle,
    InvalidModelGeneration,
    StaleModelGeneration,
    ModelNotReady,
    InvalidTaskClass,
    InvalidReleaseTime,
    InvalidDeadline,
    InvalidExpiry,
    InvalidEstimatedCost,
    CostExceedsDeadline,
    InvalidFrame,
};

InferenceJobValidation validateInferenceJob(const InferenceJob& job);
const char* inferenceJobValidationName(InferenceJobValidation validation);

}  // namespace pipeline
