/**
 * @file inference_job.cpp
 * @brief 推理任务定义与验证实现
 *
 * 核心数据结构：
 * - InferenceJob: 包含帧数据、模型句柄、时间约束的推理任务单元
 * - InferenceFrameRef: 指向待推理帧的引用（支持 DMA-FD 或内存映射）
 *
 * 验证逻辑：
 * - 流 ID 有效性（必须在 kStreamCount 范围内）
 * - 帧 ID 非零
 * - 采集时间单调性
 * - 模型代次一致性（防止热切换后使用旧模型）
 * - 时间约束完整性（release < deadline < expire）
 * - 帧格式与缓冲区大小验证
 *
 * 设计要点：
 * - 任务包含预估执行时间，用于调度器做超时判断
 * - 支持 stale model 检测（模型切换后旧任务自动失效）
 * - 帧引用使用 Lease 模式管理生命周期
 */

#include "inference/scheduling/inference_job.h"

#include <limits>

namespace pipeline {

const char* inferenceTaskClassName(InferenceTaskClass task_class) {
    switch (task_class) {
        case InferenceTaskClass::Person: return "person";
        case InferenceTaskClass::Ppe: return "ppe";
        case InferenceTaskClass::Specific: return "specific";
        case InferenceTaskClass::Maintenance: return "maintenance";
        case InferenceTaskClass::Invalid: return "invalid";
    }
    return "invalid";
}

bool InferenceFrameRef::valid() const {
    const bool valid_rotation =
        rotation == 0 || rotation == 90 || rotation == 180 || rotation == 270;
    if ((dma_fd < 0 && mapped_data == nullptr) ||
        width == 0 || height == 0 ||
        width_stride < width || height_stride < height ||
        !isValidInferencePixelFormat(pixel_format) ||
        !valid_rotation || !lease) {
        return false;
    }

    constexpr std::size_t maximum = std::numeric_limits<std::size_t>::max();
    if (width_stride > maximum / height_stride) return false;
    const std::size_t luma_pixels =
        static_cast<std::size_t>(width_stride) * height_stride;
    std::size_t required_bytes = 0;
    switch (pixel_format) {
        case InferencePixelFormat::Nv12:
        case InferencePixelFormat::Nv21: {
            // RK MPP/RGA 的半平面 YUV 色度按交错 U/V 对存储。奇数 stride
            // 无法由一个 width_stride 值同时准确描述 Y 与 UV 行，关闭此输入。
            if (width_stride % 2 != 0) return false;
            const std::size_t chroma_rows =
                static_cast<std::size_t>(height_stride) / 2 +
                (height_stride % 2 == 0 ? 0 : 1);
            if (width_stride > maximum / chroma_rows) return false;
            const std::size_t chroma_bytes =
                static_cast<std::size_t>(width_stride) * chroma_rows;
            if (luma_pixels > maximum - chroma_bytes) return false;
            required_bytes = luma_pixels + chroma_bytes;
            break;
        }
        case InferencePixelFormat::Nv16:
            if (width_stride % 2 != 0) return false;
            if (luma_pixels > maximum / 2) return false;
            required_bytes = luma_pixels * 2;
            break;
        case InferencePixelFormat::Bgr888:
        case InferencePixelFormat::Rgb888:
            if (luma_pixels > maximum / 3) return false;
            required_bytes = luma_pixels * 3;
            break;
        case InferencePixelFormat::Invalid:
            return false;
    }
    return buffer_size >= required_bytes;
}

InferenceJobValidation validateInferenceJob(const InferenceJob& job) {
    if (!isValidStreamId(job.stream_id)) {
        return InferenceJobValidation::InvalidStream;
    }
    if (job.frame_id == 0) {
        return InferenceJobValidation::InvalidFrameId;
    }
    if (job.capture_mono_ns <= 0) {
        return InferenceJobValidation::InvalidCaptureTime;
    }
    if (!job.model_handle) {
        return InferenceJobValidation::InvalidModelHandle;
    }
    if (job.model_generation == 0) {
        return InferenceJobValidation::InvalidModelGeneration;
    }
    const auto model_entry = job.model_handle.entry();
    if (!model_entry || model_entry->generation != job.model_generation) {
        return InferenceJobValidation::StaleModelGeneration;
    }
    if (model_entry->context_state != ModelContextState::Ready) {
        return InferenceJobValidation::ModelNotReady;
    }
    if (!isValidInferenceTaskClass(job.task_class)) {
        return InferenceJobValidation::InvalidTaskClass;
    }
    if (job.release_ns < job.capture_mono_ns) {
        return InferenceJobValidation::InvalidReleaseTime;
    }
    if (job.deadline_ns <= job.release_ns) {
        return InferenceJobValidation::InvalidDeadline;
    }
    if (job.expire_ns < job.deadline_ns) {
        return InferenceJobValidation::InvalidExpiry;
    }
    if (job.estimated_cost_us == 0) {
        return InferenceJobValidation::InvalidEstimatedCost;
    }
    const std::int64_t estimated_cost_ns =
        static_cast<std::int64_t>(job.estimated_cost_us) * 1000;
    if (estimated_cost_ns > job.deadline_ns - job.release_ns) {
        return InferenceJobValidation::CostExceedsDeadline;
    }
    if (!job.frame.valid()) {
        return InferenceJobValidation::InvalidFrame;
    }
    return InferenceJobValidation::Valid;
}

const char* inferenceJobValidationName(InferenceJobValidation validation) {
    switch (validation) {
        case InferenceJobValidation::Valid: return "valid";
        case InferenceJobValidation::InvalidStream: return "invalid_stream";
        case InferenceJobValidation::InvalidFrameId: return "invalid_frame_id";
        case InferenceJobValidation::InvalidCaptureTime:
            return "invalid_capture_time";
        case InferenceJobValidation::InvalidModelHandle:
            return "invalid_model_handle";
        case InferenceJobValidation::InvalidModelGeneration:
            return "invalid_model_generation";
        case InferenceJobValidation::StaleModelGeneration:
            return "stale_model_generation";
        case InferenceJobValidation::ModelNotReady: return "model_not_ready";
        case InferenceJobValidation::InvalidTaskClass:
            return "invalid_task_class";
        case InferenceJobValidation::InvalidReleaseTime:
            return "invalid_release_time";
        case InferenceJobValidation::InvalidDeadline: return "invalid_deadline";
        case InferenceJobValidation::InvalidExpiry: return "invalid_expiry";
        case InferenceJobValidation::InvalidEstimatedCost:
            return "invalid_estimated_cost";
        case InferenceJobValidation::CostExceedsDeadline:
            return "cost_exceeds_deadline";
        case InferenceJobValidation::InvalidFrame: return "invalid_frame";
    }
    return "unknown";
}

}  // namespace pipeline
