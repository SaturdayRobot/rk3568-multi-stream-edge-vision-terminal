/**
 * @file inference_job.cpp
 * @brief 推理任务验证实现
 *
 * 实现 inference_job.h 中声明的验证函数。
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
namespace {

bool supportedRotation(std::uint16_t rotation) {
    return rotation == 0 || rotation == 90 ||
           rotation == 180 || rotation == 270;
}

bool multiplyOverflows(std::size_t lhs, std::size_t rhs) {
    constexpr std::size_t maximum = std::numeric_limits<std::size_t>::max();
    return rhs != 0 && lhs > maximum / rhs;
}

}  // namespace

/**
 * @brief 获取任务类型的可读名称
 * @param task_class 任务类型枚举值
 * @return 任务类型的字符串名称，用于日志输出
 *
 * @note 返回 "invalid" 用于 Invalid 类型和未知情况
 */
const char* inferenceTaskClassName(InferenceTaskClass task_class) {
    switch (task_class) {
        case InferenceTaskClass::Person: return "person";  // 人员检测任务
        case InferenceTaskClass::Ppe: return "ppe";       // PPE 检测任务
        case InferenceTaskClass::Specific: return "specific";  // 特定目标检测
        case InferenceTaskClass::Maintenance: return "maintenance";  // 维护检测任务
        case InferenceTaskClass::Invalid: return "invalid";  // 无效类型
    }
    return "invalid";  // 防御性编程：未知枚举值返回默认值
}

/**
 * @brief 校验帧引用是否有效
 * @return true 表示有效，false 表示无效
 *
 * 校验项目：
 * 1. 数据源有效性：dma_fd >= 0 或 mapped_data != nullptr（二者至少有一个）
 * 2. 尺寸有效性：width > 0, height > 0
 * 3. Stride 有效性：width_stride >= width, height_stride >= height
 * 4. 格式有效性：有效的像素格式枚举值
 * 5. 旋转有效性：仅支持 0/90/180/270 度
 * 6. 租约有效性：lease 不为空
 * 7. 缓冲区大小：足够容纳图像数据（根据格式计算所需空间）
 *
 * 内存计算规则：
 * - NV12/NV21: luma + chroma（420 亚采样，chroma 行数为 height/2 上取整）
 * - NV16: luma * 2（422 亚采样）
 * - RGB888: luma * 3（每个像素 3 字节）
 *
 * @note 奇数 stride 被拒绝，因为 RK MPP/RGA 的半平面 YUV 色度按交错 U/V 对存储
 *       无法由单一 width_stride 值同时准确描述 Y 与 UV 行
 */
bool InferenceFrameRef::valid() const {
    // 校验旋转角度：仅支持 0/90/180/270 度
    const bool valid_rotation = supportedRotation(rotation);

    // 校验数据源和基本尺寸
    if ((dma_fd < 0 && mapped_data == nullptr) ||  // 必须有至少一种数据源（DMA-FD 或内存映射）
        width == 0 || height == 0 ||               // 尺寸必须大于 0
        width_stride < width || height_stride < height ||  // stride 必须覆盖有效尺寸
        !isValidInferencePixelFormat(pixel_format) ||      // 像素格式必须有效
        !valid_rotation ||                                // 旋转角度必须有效
        !lease) {                                         // 必须持有 DMA 缓冲区租约
        return false;
    }

    // 防止整数溢出：所有乘法必须先检查再计算
    if (multiplyOverflows(width_stride, height_stride)) return false;

    // 计算 Luma 平面总像素数（按 stride 计算以支持非对齐缓冲区）
    const std::size_t luma_pixels =
        static_cast<std::size_t>(width_stride) * height_stride;

    std::size_t required_bytes = 0;  // 根据像素格式计算所需最小缓冲区大小
    switch (pixel_format) {
        case InferencePixelFormat::Nv12:
        case InferencePixelFormat::Nv21: {
            // NV12/NV21: YYYYYYYY UVUV (4:2:0)
            // 色度区域宽度必须是偶数（U/V 交错存储，每两个 Y 共享一组 UV）
            if (width_stride % 2 != 0) return false;

            // 计算色度行数（向上取整）：奇数高度需要额外一行存储色度
            const std::size_t chroma_rows =
                static_cast<std::size_t>(height_stride) / 2 +
                (height_stride % 2 == 0 ? 0 : 1);
            if (multiplyOverflows(width_stride, chroma_rows)) return false;

            const std::size_t chroma_bytes =
                static_cast<std::size_t>(width_stride) * chroma_rows;
            // 检查 luma + chroma 是否溢出
            constexpr std::size_t maximum = std::numeric_limits<std::size_t>::max();
            if (luma_pixels > maximum - chroma_bytes) return false;
            required_bytes = luma_pixels + chroma_bytes;  // Y + UV 总大小
            break;
        }
        case InferencePixelFormat::Nv16:
            // NV16: YYYYYYYY UVUV (4:2:2)，色度宽度减半但高度不变
            if (width_stride % 2 != 0) return false;  // UV 平面宽度必须是偶数
            if (multiplyOverflows(luma_pixels, 2)) return false;
            required_bytes = luma_pixels * 2;  // Y + UV 总大小（422 是 420 的 2 倍）
            break;
        case InferencePixelFormat::Bgr888:
        case InferencePixelFormat::Rgb888:
            // RGB888/BGR888: 每个像素 3 字节（24 位）
            if (multiplyOverflows(luma_pixels, 3)) return false;
            required_bytes = luma_pixels * 3;  // RGB 总大小
            break;
        case InferencePixelFormat::Invalid:
            return false;  // 无效格式已在格式校验中拦截，此处为防御性检查
    }
    // 最终检查：提供的缓冲区必须足够大以容纳计算出的图像数据
    return buffer_size >= required_bytes;
}

/**
 * @brief 校验推理任务的有效性
 * @param job 待校验的推理任务
 * @return 校验结果枚举，Valid 表示通过，否则返回具体错误类型
 *
 * 校验顺序（按检查速度排列）：
 * 1. 流 ID：调度器相关，失败快速返回
 * 2. 帧 ID：基础标识符
 * 3. 采集时间：时间基准检查
 * 4. 模型句柄和代次：核心资源检查
 * 5. 模型状态：就绪状态检查
 * 6. 任务类型：类型有效性检查
 * 7. 时间约束：release < deadline < expire
 * 8. 预估耗时：与时间窗口比较
 * 9. 帧数据：最终数据完整性检查
 *
 * 模型代次校验：
 * - 获取 model_handle 关联的 model_entry
 * - 比较 entry->generation 与 job.model_generation
 * - 不一致表示模型已热切换，该任务应被拒绝
 *
 * 时间窗口校验：
 * - release_ns > capture_mono_ns：允许延迟执行
 * - deadline_ns > release_ns：必须有一定时间窗口
 * - expire_ns > deadline_ns：过期时间必须晚于截止时间
 * - estimated_cost_us * 1000 < deadline_ns - release_ns：预估必须能在窗口内完成
 */
InferenceJobValidation validateInferenceJob(const InferenceJob& job) {
    // 1. 流 ID 校验：必须在有效范围内（0 ~ kStreamCount-1）
    if (!isValidStreamId(job.stream_id)) {
        return InferenceJobValidation::InvalidStream;
    }
    // 2. 帧 ID 校验：帧 ID 必须非零（帧 ID 从 1 开始编号）
    if (job.frame_id == 0) {
        return InferenceJobValidation::InvalidFrameId;
    }
    // 3. 采集时间校验：必须是正数（单调时钟，避免时间回绕问题）
    if (job.capture_mono_ns <= 0) {
        return InferenceJobValidation::InvalidCaptureTime;
    }
    // 4. 模型句柄校验：句柄必须有效（指向已注册的模型）
    if (!job.model_handle) {
        return InferenceJobValidation::InvalidModelHandle;
    }
    // 5. 模型代次校验：代次必须非零（零表示未初始化状态）
    if (job.model_generation == 0) {
        return InferenceJobValidation::InvalidModelGeneration;
    }
    // 6. 模型代次一致性校验：防止使用已热切换的旧模型
    //    获取 model_handle 关联的 model_entry，比较代次是否一致
    const auto model_entry = job.model_handle.entry();
    if (!model_entry || model_entry->generation != job.model_generation) {
        return InferenceJobValidation::StaleModelGeneration;
    }
    // 7. 模型状态校验：模型必须已就绪（已完成加载和初始化）
    if (model_entry->context_state != ModelContextState::Ready) {
        return InferenceJobValidation::ModelNotReady;
    }
    // 8. 任务类型校验：类型必须在有效范围内（Person ~ Maintenance）
    if (!isValidInferenceTaskClass(job.task_class)) {
        return InferenceJobValidation::InvalidTaskClass;
    }
    // 9. 释放时间校验：必须晚于采集时间（允许延迟执行）
    if (job.release_ns < job.capture_mono_ns) {
        return InferenceJobValidation::InvalidReleaseTime;
    }
    // 10. 截止时间校验：必须晚于释放时间（确保有执行时间窗口）
    if (job.deadline_ns <= job.release_ns) {
        return InferenceJobValidation::InvalidDeadline;
    }
    // 11. 过期时间校验：必须晚于截止时间（过期时间 > 截止时间 > 释放时间）
    if (job.expire_ns < job.deadline_ns) {
        return InferenceJobValidation::InvalidExpiry;
    }
    // 12. 预估耗时校验：必须非零（零表示未设置预估时间）
    if (job.estimated_cost_us == 0) {
        return InferenceJobValidation::InvalidEstimatedCost;
    }
    // 13. 时间窗口校验：预估耗时必须在窗口内完成
    //     将微秒转换为纳秒进行比较
    const std::int64_t estimated_cost_ns =
        static_cast<std::int64_t>(job.estimated_cost_us) * 1000;
    if (estimated_cost_ns > job.deadline_ns - job.release_ns) {
        return InferenceJobValidation::CostExceedsDeadline;
    }
    // 14. 帧数据校验：帧引用必须有效（格式、尺寸、租约等）
    if (!job.frame.valid()) {
        return InferenceJobValidation::InvalidFrame;
    }
    // 所有校验通过：任务有效，可以提交到调度器
    return InferenceJobValidation::Valid;
}

/**
 * @brief 获取校验结果的可读名称
 * @param validation 校验结果枚举值
 * @return 校验结果的字符串名称，用于日志输出
 *
 * @note 返回 "unknown" 用于未知枚举值（防御性编程）
 */
const char* inferenceJobValidationName(InferenceJobValidation validation) {
    switch (validation) {
        case InferenceJobValidation::Valid: return "valid";  // 验证通过
        case InferenceJobValidation::InvalidStream: return "invalid_stream";  // 流 ID 无效
        case InferenceJobValidation::InvalidFrameId: return "invalid_frame_id";  // 帧 ID 为零
        case InferenceJobValidation::InvalidCaptureTime:
            return "invalid_capture_time";  // 采集时间无效（非正数）
        case InferenceJobValidation::InvalidModelHandle:
            return "invalid_model_handle";  // 模型句柄为空
        case InferenceJobValidation::InvalidModelGeneration:
            return "invalid_model_generation";  // 模型代次为零
        case InferenceJobValidation::StaleModelGeneration:
            return "stale_model_generation";  // 模型已热切换
        case InferenceJobValidation::ModelNotReady: return "model_not_ready";  // 模型未就绪
        case InferenceJobValidation::InvalidTaskClass:
            return "invalid_task_class";  // 任务类型无效
        case InferenceJobValidation::InvalidReleaseTime:
            return "invalid_release_time";  // 释放时间早于采集时间
        case InferenceJobValidation::InvalidDeadline: return "invalid_deadline";  // 截止时间不合法
        case InferenceJobValidation::InvalidExpiry: return "invalid_expiry";  // 过期时间不合法
        case InferenceJobValidation::InvalidEstimatedCost:
            return "invalid_estimated_cost";  // 预估耗时不合理
        case InferenceJobValidation::CostExceedsDeadline:
            return "cost_exceeds_deadline";  // 预估耗时超过可用时间窗口
        case InferenceJobValidation::InvalidFrame: return "invalid_frame";  // 帧引用无效
    }
    return "unknown";  // 防御性编程：未知枚举值返回默认值
}

}  // namespace pipeline
