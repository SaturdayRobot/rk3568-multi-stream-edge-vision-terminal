/**
 * @file inference_job.h
 * @brief 推理任务定义
 *
 * 定义推理任务的类型、结构和校验逻辑。
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "inference/model/model_registry.h"
#include "core/stream_identity.h"

namespace pipeline {

/**
 * @brief 推理任务类型枚举
 *
 * 决定使用哪个模型槽位和如何过滤检测结果。
 */
enum class InferenceTaskClass : std::uint8_t {
    Invalid = 0,     // 无效类型
    Person = 1,      // 人员检测（使用 Coco 模型）
    Ppe = 2,        // PPE 检测（安全帽/工装）
    Specific = 3,   // 特定目标检测（火焰/烟雾等）
    Maintenance = 4, // 维护类检测
};

// 校验任务类型是否有效
constexpr bool isValidInferenceTaskClass(InferenceTaskClass task_class) {
    return task_class >= InferenceTaskClass::Person &&
           task_class <= InferenceTaskClass::Maintenance;
}

const char* inferenceTaskClassName(InferenceTaskClass task_class);  // 获取任务类型名称

/**
 * @brief 推理像素格式枚举
 *
 * 定义 NPU 推理支持的像素格式。
 */
enum class InferencePixelFormat : std::uint8_t {
    Invalid = 0,  // 无效格式
    Nv12,         // YUV 420 SP (NV12)
    Nv21,         // YUV 420 SP (NV21)
    Nv16,         // YUV 422 SP
    Bgr888,       // RGB BGR888
    Rgb888,       // RGB RGB888
};

// 校验像素格式是否有效
constexpr bool isValidInferencePixelFormat(InferencePixelFormat pixel_format) {
    return pixel_format >= InferencePixelFormat::Nv12 &&
           pixel_format <= InferencePixelFormat::Rgb888;
}

/**
 * @brief 推理帧引用
 *
 * 描述输入到 NPU 推理的帧数据，可以是 DMA-BUF FD 或内存映射数据。
 * 支持 RKNN 零拷贝推理路径（通过 DMA-BUF fd）。
 */
struct InferenceFrameRef {
    int dma_fd = -1;              // DMA-BUF 文件描述符（零拷贝路径）
    const void* mapped_data = nullptr;  // 内存映射数据指针
    std::size_t buffer_size = 0;  // 缓冲区大小（字节）
    std::uint32_t width = 0;      // 实际宽度（像素）
    std::uint32_t height = 0;     // 实际高度（像素）
    std::uint32_t width_stride = 0;  // 每行像素跨度
    std::uint32_t height_stride = 0;  // 高度方向步长
    InferencePixelFormat pixel_format = InferencePixelFormat::Invalid;  // 像素格式
    std::uint16_t rotation = 0;   // 旋转角度（0/90/180/270）
    std::shared_ptr<void> lease;   // DMA 缓冲区租约（防止推理期间回收）

    bool valid() const;  // 校验帧引用是否有效
};

/**
 * @brief 推理任务
 *
 * 封装一个完整的推理请求，包含输入帧、元数据和调度参数。
 */
struct InferenceJob {
    StreamId stream_id = StreamId::Invalid;  // 流标识
    std::uint64_t frame_id = 0;             // 帧序号
    std::int64_t capture_mono_ns = 0;      // 采集时刻（单调时钟，纳秒）
    ModelHandle model_handle;               // 模型句柄
    std::uint32_t model_generation = 0;    // 模型代次（用于校验）
    InferenceTaskClass task_class = InferenceTaskClass::Invalid;  // 任务类型
    std::int64_t release_ns = 0;           // 任务可执行时刻
    std::int64_t deadline_ns = 0;          // 最迟完成时刻
    std::int64_t expire_ns = 0;            // 过期时刻（超过此时间结果无效）
    std::uint32_t estimated_cost_us = 0;   // 预估耗时（微秒）
    InferenceFrameRef frame;                // 输入帧引用
};

/**
 * @brief 推理任务校验结果枚举
 *
 * 用于诊断推理任务被拒绝的原因。
 */
enum class InferenceJobValidation : std::uint8_t {
    Valid = 0,                    // 有效
    InvalidStream,               // 无效流ID
    InvalidFrameId,              // 无效帧ID
    InvalidCaptureTime,           // 无效采集时间
    InvalidModelHandle,          // 无效模型句柄
    InvalidModelGeneration,      // 无效模型代次
    StaleModelGeneration,        // 模型代次已过期
    ModelNotReady,               // 模型未就绪
    InvalidTaskClass,            // 无效任务类型
    InvalidReleaseTime,          // 无效释放时间
    InvalidDeadline,             // 无效截止时间
    InvalidExpiry,                // 无效过期时间
    InvalidEstimatedCost,        // 无效预估耗时
    CostExceedsDeadline,         // 预估耗时超过截止时间
    InvalidFrame,                // 无效帧数据
};

InferenceJobValidation validateInferenceJob(const InferenceJob& job);  // 校验推理任务
const char* inferenceJobValidationName(InferenceJobValidation validation);  // 获取校验结果名称

}  // namespace pipeline
