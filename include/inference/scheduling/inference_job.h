/**
 * @file inference_job.h
 * @brief 推理任务定义
 *
 * 定义推理任务的类型、结构和校验逻辑。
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
 * 每个任务类型对应一个独立的模型实例，支持并行推理。
 *
 * 模型映射关系：
 * - Person -> CocoPerson 模型（人员检测）
 * - Ppe -> PPE 模型（安全帽、工装等）
 * - Specific -> 特定目标模型（火焰、烟雾等）
 * - Maintenance -> 维护检测模型
 */
enum class InferenceTaskClass : std::uint8_t {
    Invalid = 0,     ///< 无效类型，用于初始化和错误检测
    Person = 1,      ///< 人员检测任务，使用 CocoPerson 模型
    Ppe = 2,         ///< PPE 检测任务，安全帽/工装/护目镜等
    Specific = 3,    ///< 特定目标检测，火焰/烟雾/入侵等场景
    Maintenance = 4, ///< 维护类检测，设备状态/异常等
};

/**
 * @brief 校验任务类型是否有效
 * @param task_class 待校验的任务类型
 * @return true 表示有效（Person~Maintenance），false 表示无效
 *
 * 使用范围检查而非枚举值列表，便于后续扩展。
 */
constexpr bool isValidInferenceTaskClass(InferenceTaskClass task_class) {
    return task_class >= InferenceTaskClass::Person &&
           task_class <= InferenceTaskClass::Maintenance;
}

/**
 * @brief 获取任务类型的可读名称
 * @param task_class 任务类型
 * @return 任务类型名称字符串，用于日志和调试输出
 */
const char* inferenceTaskClassName(InferenceTaskClass task_class);

/**
 * @brief 推理像素格式枚举
 *
 * 定义 NPU 推理支持的像素格式。
 * NV 系列为半平面 YUV 格式，色度以交错 U/V 对存储。
 * RGB 系列为打包格式。
 *
 * 格式说明：
 * - NV12: YYYYYYYY UVUV (4:2:0) - 安防行业常用
 * - NV21: YYYYYYYY VUVU (4:2:0) - Camera YUV 输出常用
 * - NV16: YYYYYYYY UVUV (4:2:2) - 高质量视频
 * - Bgr888: BBBBBBBB GGGGGGGG RRRRRRRR (24bit) - OpenCV 默认
 * - Rgb888: RRRRRRRR GGGGGGGG BBBBBBBB (24bit) - 标准 RGB
 */
enum class InferencePixelFormat : std::uint8_t {
    Invalid = 0,  ///< 无效格式，用于初始化和错误检测
    Nv12,         ///< YUV 420 SP (NV12)，Y 平面 + UV 交错平面
    Nv21,         ///< YUV 420 SP (NV21)，Y 平面 + VU 交错平面
    Nv16,         ///< YUV 422 SP，Y 平面 + UV 交错平面（水平 2:1 亚采样）
    Bgr888,       ///< RGB BGR888 格式，BGR 排列（OpenCV 默认）
    Rgb888,       ///< RGB RGB888 格式，RGB 排列
};

/**
 * @brief 校验像素格式是否有效
 * @param pixel_format 待校验的像素格式
 * @return true 表示有效（Nv12~Rgb888），false 表示无效
 *
 * 使用范围检查，支持后续添加新格式。
 */
constexpr bool isValidInferencePixelFormat(InferencePixelFormat pixel_format) {
    return pixel_format >= InferencePixelFormat::Nv12 &&
           pixel_format <= InferencePixelFormat::Rgb888;
}

/**
 * @brief 推理帧引用
 *
 * 描述输入到 NPU 推理的帧数据。
 * 支持两种数据获取方式：
 * 1. DMA-BUF FD：零拷贝路径，数据直接在 NPU 和内存之间传输，效率最高
 * 2. 内存映射：传统方式，数据需要拷贝到模型输入缓冲区
 *
 * Lease 机制：
 * - 通过 shared_ptr<void> lease 管理 DMA 缓冲区的生命周期
 * - 推理期间必须持有 lease，防止缓冲区被回收
 * - 推理完成后自动释放，减少内存占用
 *
 * @note 宽度和高度使用 width/height，stride 使用 width_stride/height_stride
 *       以支持非对齐的 DMA 缓冲区访问
 */
struct InferenceFrameRef {
    int dma_fd = -1;                           ///< DMA-BUF 文件描述符，-1 表示未使用
                                                ///< 零拷贝路径：NPU 直接读取 DMA 缓冲区
    const void* mapped_data = nullptr;         ///< 内存映射数据指针，nullptr 表示未使用
                                                ///< 传统路径：直接访问内存中的图像数据
    std::size_t buffer_size = 0;               ///< 缓冲区总大小（字节），用于边界检查
    std::uint32_t width = 0;                   ///< 有效图像宽度（像素），即实际显示宽度
    std::uint32_t height = 0;                  ///< 有效图像高度（像素），即实际显示高度
    std::uint32_t width_stride = 0;            ///< 每行像素跨距（字节），可能大于 width
                                                ///< 用于处理对齐的 DMA 缓冲区
    std::uint32_t height_stride = 0;           ///< 高度方向步长（像素），用于非连续内存布局
    InferencePixelFormat pixel_format = InferencePixelFormat::Invalid;  ///< 像素格式
    std::uint16_t rotation = 0;                ///< 顺时针旋转角度（度），支持 0/90/180/270
                                                ///< 用于处理摄像头朝向问题
    std::shared_ptr<void> lease;               ///< DMA 缓冲区租约句柄，推理期间必须保持有效
                                                ///< 使用 shared_ptr 实现自动释放

    /**
     * @brief 校验帧引用是否有效
     * @return true 表示有效，false 表示无效
     *
     * 校验内容包括：
     * 1. 数据源：dma_fd >= 0 或 mapped_data != nullptr
     * 2. 尺寸：width/height > 0，stride >= 尺寸
     * 3. 格式：有效的像素格式
     * 4. 旋转：仅支持 0/90/180/270
     * 5. 租约：lease 不为空
     * 6. 缓冲区大小：足够容纳实际图像数据
     */
    bool valid() const;
};

/**
 * @brief 推理任务
 *
 * 封装一个完整的推理请求，包含输入帧、元数据和调度参数。
 *
 * 生命周期管理：
 * 1. release_ns：任务可以开始执行的时间点（允许调度器延迟执行）
 * 2. deadline_ns：任务必须完成的时间点（超过后结果无效）
 * 3. expire_ns：任务过期的绝对时间（超过后整个任务应丢弃）
 *
 * 模型代次机制：
 * - model_generation 用于检测模型热切换
 * - 每次模型更新时 generation 递增
 * - 旧任务使用旧 generation 会被拒绝，防止使用已卸载的模型
 *
 * 调度器行为：
 * - 调度器根据 release_ns 延迟任务执行
 * - 调度器根据 deadline_ns 决定是否跳过过期任务
 * - estimated_cost_us 用于预测执行时间，优化调度策略
 */
struct InferenceJob {
    StreamId stream_id = StreamId::Invalid;    ///< 流标识，对应摄像头通道（0~5）
    std::uint64_t frame_id = 0;                ///< 帧序号，用于结果关联和去重
    std::int64_t capture_mono_ns = 0;          ///< 帧采集时刻（单调时钟，纳秒）
                                                ///< 用于计算端到端延迟
    ModelHandle model_handle;                  ///< 模型句柄，指向已加载的 RKNN 模型
    std::uint32_t model_generation = 0;        ///< 模型代次，用于检测模型热切换
                                                ///< 每次模型更新时递增
    InferenceTaskClass task_class = InferenceTaskClass::Invalid;  ///< 任务类型
                                                ///< 决定使用哪个模型槽位
    std::int64_t release_ns = 0;               ///< 任务可执行时刻（单调时钟，纳秒）
                                                ///< 调度器在此之前不会执行任务
    std::int64_t deadline_ns = 0;              ///< 最迟完成时刻（单调时钟，纳秒）
                                                ///< 超过此时间结果可能已无意义
    std::int64_t expire_ns = 0;                ///< 过期时刻（单调时钟，纳秒）
                                                ///< 超过此时间任务应完全丢弃
    std::uint32_t estimated_cost_us = 0;       ///< 预估执行耗时（微秒）
                                                ///< 调度器用于判断是否能在 deadline 前完成
    InferenceFrameRef frame;                   ///< 输入帧引用，包含图像数据和元数据
};

/**
 * @brief 推理任务校验结果枚举
 *
 * 用于诊断推理任务被拒绝的原因。
 * 校验在任务提交到调度器前进行，提前发现无效任务。
 *
 * 错误分类：
 * - 标识错误：InvalidStream, InvalidFrameId, InvalidTaskClass
 * - 时间错误：InvalidCaptureTime, InvalidReleaseTime, InvalidDeadline, InvalidExpiry
 * - 模型错误：InvalidModelHandle, InvalidModelGeneration, StaleModelGeneration, ModelNotReady
 * - 资源错误：InvalidEstimatedCost, CostExceedsDeadline, InvalidFrame
 */
enum class InferenceJobValidation : std::uint8_t {
    Valid = 0,                    ///< 验证通过，任务有效
    InvalidStream,               ///< 流 ID 无效（不在有效范围内）
    InvalidFrameId,              ///< 帧 ID 为零（应该从 1 开始）
    InvalidCaptureTime,          ///< 采集时间无效（非正数或极端值）
    InvalidModelHandle,          ///< 模型句柄为空或无效
    InvalidModelGeneration,      ///< 模型代次为零（未初始化）
    StaleModelGeneration,        ///< 模型代次过期（模型已热切换）
    ModelNotReady,               ///< 模型未就绪（仍在加载中）
    InvalidTaskClass,            ///< 任务类型无效（不在 Person~Maintenance 范围内）
    InvalidReleaseTime,          ///< 释放时间早于采集时间（逻辑错误）
    InvalidDeadline,             ///< 截止时间不晚于释放时间（无法执行）
    InvalidExpiry,               ///< 过期时间不晚于截止时间（时间窗口无效）
    InvalidEstimatedCost,        ///< 预估耗时不合理（为零或极大值）
    CostExceedsDeadline,         ///< 预估耗时超过可用时间窗口
    InvalidFrame,                ///< 帧引用无效（格式/尺寸/租约等）
};

/**
 * @brief 校验推理任务的有效性
 * @param job 待校验的推理任务
 * @return 校验结果枚举，Valid 表示通过，否则返回具体错误类型
 *
 * 校验顺序经过优化：
 * 1. 先校验基本信息（流、帧、采集时间）—— 快速失败
 * 2. 再校验模型相关（句柄、代次、状态）—— 涉及共享资源
 * 3. 最后校验帧数据 —— 涉及内存访问
 *
 * @note 此函数在任务提交到调度器前调用，用于提前过滤无效任务
 */
InferenceJobValidation validateInferenceJob(const InferenceJob& job);

/**
 * @brief 获取校验结果的可读名称
 * @param validation 校验结果枚举值
 * @return 校验结果名称字符串，用于日志和调试输出
 */
const char* inferenceJobValidationName(InferenceJobValidation validation);

}  // namespace pipeline
