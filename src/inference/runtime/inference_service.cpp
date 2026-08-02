/**
 * @file inference_service.cpp
 * @brief AI 推理服务实现
 *
 * 该文件实现了 InferenceService 类，是整个系统的核心推理引擎。
 *
 * 主要职责：
 * 1. 管理多个 RKNN 模型（最多 kMaxInferenceModels 个）的生命周期
 * 2. 通过 executeJob() 执行单模型推理（实际调用路径）
 * 3. executeInferenceCore() 作为备用路径，支持 cv::Mat 和 FD 两种输入
 * 4. 支持同类过滤（policy_class_filter）：按配置策略过滤检测结果的类别
 * 5. 支持共享预处理缓冲区：同帧首个模型的 RGA 预处理结果后续模型可复用
 * 6. 提供推理性能统计：次数、平均耗时、最大耗时、最近耗时
 * 7. 支持 NPU 热管理（thermal_mgr_）：过热时自动跳帧
 *
 * 模型路由机制（policy_model_masks）：
 * - 六路使用稳定 StreamId；配置仍分 ExternalRtsp / Imx415 两类策略
 * - 掩码的每一位对应一个模型槽位（bit 0 → models_[0]）
 * - policy_models_per_frame 控制每帧执行该策略中的几个模型（仅 executeInferenceCore 使用）
 * - 每个 StreamId 使用独立 Round-Robin 状态（仅 executeInferenceCore 使用）
 *
 * 零拷贝推理路径（executeJob）：
 * - 从 MPP 硬件解码器获取 DMA-BUF FD
 * - RGA 从解码 FD 读取 NV12，直接写入 RKNN 绑定的 RGB DMA-BUF
 * - NPU 从绑定输入 DMA-BUF 读取，不经过中间 cv::Mat/rknn_inputs_set
 * - RGA 预处理由 RKNN 模型内部完成
 *
 * @note executeJob() 是实际使用的调用路径，直接执行指定模型，不经过轮转调度。
 *       executeInferenceCore() 保留作为备用路径，支持多模型轮转和 cv::Mat 输入。
 */
#include "inference/runtime/inference_service.h"

#include <algorithm>  // std::min, std::max, std::sort
#include <chrono>     // std::chrono
#include <exception>  // std::exception
#include <iostream>   // 控制台输出
#include <string>     // std::string
#include <utility>    // std::move
#include <vector>     // std::vector

#include "platform/rockchip/npu_thermal_manager.h" // NPU 热管理（过热保护）
#include "platform/rockchip/rknnPool.hpp"          // RKNN 模型池封装

namespace pipeline {

namespace {

// invalidStreamResult: 返回"无效流 ID"的跳过结果
// 用于流 ID 无效时快速返回，无需访问任何模型资源
InferenceResult invalidStreamResult() {
    InferenceResult result;
    result.skipped = true;
    result.skip_reason = "invalid_stream_id";
    return result;
}

// taskClassForModelSlot: 将模型槽位索引映射为任务分类
// Coco(0) -> Person, Ppe(1) -> Ppe, 其他 -> Specific
InferenceTaskClass taskClassForModelSlot(std::size_t index) {
    if (index == static_cast<std::size_t>(InferenceModelId::Coco)) {
        return InferenceTaskClass::Person;
    }
    if (index == static_cast<std::size_t>(InferenceModelId::Ppe)) {
        return InferenceTaskClass::Ppe;
    }
    return InferenceTaskClass::Specific;
}

// copyTensorDescriptor: 深拷贝 RKNN tensor 属性描述符
// 将 rknn_tensor_attr 结构转换为内部 TensorDescriptor 格式
TensorDescriptor copyTensorDescriptor(const rknn_tensor_attr& source) {
    TensorDescriptor target;
    target.index = source.index;
    // 查找 name 字符串结束位置（遇到 '\0' 停止）
    const auto name_end = std::find(
        source.name, source.name + RKNN_MAX_NAME_LEN, '\0');
    target.name.assign(source.name, name_end);
    // 复制维度信息（限制最大维度数避免越界）
    const auto dimension_count = std::min<std::size_t>(
        source.n_dims, RKNN_MAX_DIMS);
    target.dimensions.assign(
        source.dims, source.dims + dimension_count);
    target.element_count = source.n_elems;       // 元素总数
    target.size_bytes = source.size;             // 原始大小
    target.size_with_stride = source.size_with_stride;  // 带步长的实际大小
    target.width_stride = source.w_stride;       // 宽度步长
    target.height_stride = source.h_stride;      // 高度步长
    target.format = static_cast<std::int32_t>(source.fmt);      // 像素格式
    target.data_type = static_cast<std::int32_t>(source.type);  // 数据类型
    target.quantization_type = static_cast<std::int32_t>(source.qnt_type);  // 量化类型
    target.fractional_length = source.fl;        // 小数位长度
    target.zero_point = source.zp;               // 零偏移
    target.scale = source.scale;                 // 缩放因子
    target.pass_through = source.pass_through != 0;  // 直通标志
    return target;
}

// toRgaPixelFormat: 将内部像素格式枚举转换为 RGA 库格式
RgaPixelFormat toRgaPixelFormat(InferencePixelFormat pixel_format) {
    switch (pixel_format) {
        case InferencePixelFormat::Nv12: return RgaPixelFormat::NV12;
        case InferencePixelFormat::Nv21: return RgaPixelFormat::NV21;
        case InferencePixelFormat::Nv16: return RgaPixelFormat::NV16;
        case InferencePixelFormat::Bgr888: return RgaPixelFormat::BGR888;
        case InferencePixelFormat::Rgb888: return RgaPixelFormat::RGB888;
        case InferencePixelFormat::Invalid: break;  // 无效格式
    }
    return RgaPixelFormat::NV12;  // 默认 NV12
}

// copyTensorDescriptors: 批量深拷贝多个 tensor 属性描述符
std::vector<TensorDescriptor> copyTensorDescriptors(
    const std::vector<rknn_tensor_attr>& sources) {
    std::vector<TensorDescriptor> targets;
    targets.reserve(sources.size());
    for (const auto& source : sources) {
        targets.push_back(copyTensorDescriptor(source));
    }
    return targets;
}

// applyPolicyClassFilter: 按策略配置的类别过滤器过滤检测结果
// @param model_slot  模型槽位索引
// @param class_filter 白名单类别集合（空=不过滤）
// @param detections  输入输出参数，检测结果会被就地过滤
void applyPolicyClassFilter(
    std::size_t model_slot,
    const std::set<int>& class_filter,
    detect_result_group_t& detections) {
    // 限制有效检测数量在安全范围内
    const int valid_count =
        std::clamp(detections.count, 0, OBJ_NUMB_MAX_SIZE);
    if (class_filter.empty()) {
        // 无过滤器：直接限制数量后返回
        detections.count = valid_count;
        sanitize_detection_group_for_model_slot(
            static_cast<int>(model_slot), &detections);
        return;
    }

    // 类别过滤：将不在白名单的结果移除
    int kept = 0;
    for (int item = 0; item < valid_count; ++item) {
        if (class_filter.count(detections.results[item].class_id) == 0) {
            continue;  // 不在白名单，跳过
        }
        if (kept != item) {
            detections.results[kept] = detections.results[item];  // 压缩数组
        }
        ++kept;
    }
    detections.count = kept;
    sanitize_detection_group_for_model_slot(
        static_cast<int>(model_slot), &detections);
}

}  // namespace

// ============================================================================
// 构造/析构
// ============================================================================
InferenceService::InferenceService() = default;      // 默认构造
InferenceService::~InferenceService() { shutdown(); } // 析构时自动关闭

// ============================================================================
// initialize: 初始化推理服务，加载所有已配置的 RKNN 模型
// @param config 推理服务配置（模型列表、路由掩码、每帧模型数等）
// @return       true 表示路由需要的所有模型均加载成功
//
// 加载流程：
// 1. 合并所有配置策略的模型掩码，只加载实际被路由的槽位
// 2. 注册不可变模型元数据并推进 Registered -> Loading
// 3. 使用 rknn_lite 构造器加载模型并深拷贝 RKNN tensor 描述
// 4. 全部成功后推进到 Ready；任一失败则整组回滚
// 5. 输出路由配置
// ============================================================================
bool InferenceService::initialize(const InferenceServiceConfig& config) {
    std::unique_lock<std::shared_mutex> lifecycle_lock(lifecycle_mutex_);
    if (initialized_.load(std::memory_order_acquire)) return true; // 已初始化，幂等返回

    constexpr std::uint8_t valid_model_mask =
        static_cast<std::uint8_t>((1u << kMaxInferenceModels) - 1u);
    constexpr std::uint8_t required_core_model_mask =
        static_cast<std::uint8_t>(
            (1u << static_cast<unsigned>(InferenceModelId::Coco)) |
            (1u << static_cast<unsigned>(InferenceModelId::Ppe)));
    std::uint8_t required_model_mask = 0;
    for (std::size_t policy = 0;
         policy < config.policy_model_masks.size(); ++policy) {
        const auto route_mask = config.policy_model_masks[policy];
        // 检查路由掩码是否包含不支持的模型槽位（超过 kMaxInferenceModels 位）
        if ((route_mask & static_cast<std::uint8_t>(~valid_model_mask)) != 0) {
            std::cerr << "[InferenceService] route contains unsupported model slot: 0x"
                      << std::hex << static_cast<int>(route_mask) << std::dec
                      << '\n';
            return false;
        }
        // 检查每个策略是否同时包含 COCO 和 PPE 模型（COCO + PPE 是必需的组合）
        if ((route_mask & required_core_model_mask) !=
            required_core_model_mask) {
            std::cerr << "[InferenceService] policy=" << policy
                      << " must include both COCO/person and PPE models\n";
            return false;
        }
        // 检查是否有其他固定模型在 COCO/PPE 范围之外（当前只支持这两个）
        if ((route_mask &
             static_cast<std::uint8_t>(~required_core_model_mask)) != 0) {
            std::cerr << "[InferenceService] policy=" << policy
                      << " selects a fixed model outside current COCO/PPE scope\n";
            return false;
        }
        // 合并所有策略的掩码，确定需要加载的模型集合
        required_model_mask =
            static_cast<std::uint8_t>(required_model_mask | route_mask);
    }

    // 清理可能残留的上次失败状态（持有写锁期间无推理进行）
    for (auto& model : models_) model.reset();
    for (auto& handle : model_handles_) handle = ModelHandle{};
    model_registry_.clear();
    config_ = config;  // 保存配置副本
    bool startup_ok = true;

    // 遍历所有模型槽位，只加载被路由掩码选中的模型
    for (size_t i = 0; i < models_.size(); ++i) {
        if ((required_model_mask & static_cast<std::uint8_t>(1u << i)) == 0) {
            continue;  // 该槽位未被任何策略使用，跳过
        }

        const auto& spec = config_.models[i];  // 获取模型规格
        // 构建模型注册信息（用于 ModelRegistry 追踪）
        ModelRegistration registration;
        registration.model_id = spec.name;
        registration.version = spec.version;
        registration.path = spec.path;
        registration.label_path = spec.label_path;
        registration.class_count = spec.class_count;
        registration.confidence_threshold = spec.confidence_threshold;
        registration.nms_threshold = spec.nms_threshold;

        // 向 ModelRegistry 注册模型元数据
        std::string registry_error;
        const auto handle =
            model_registry_.registerModel(registration, &registry_error);
        if (!handle) {
            startup_ok = false;
            std::cerr << "[InferenceService] model registration failed slot="
                      << i << ": " << registry_error << '\n';
            continue;
        }
        model_handles_[i] = *handle;
        // 更新注册表状态：Loading（开始加载）
        if (!model_registry_.updateContext(
                *handle, handle->generation(), ModelContextState::Loading,
                {}, {})) {
            startup_ok = false;
            std::cerr << "[InferenceService] cannot mark model loading: "
                      << spec.name << '\n';
            continue;
        }

        // 实际加载 RKNN 模型
        std::string load_error;
        try {
            // 创建 rknn_lite 实例（对应 .rknn 模型文件）
            models_[i] = std::make_unique<rknn_lite>(
                const_cast<char*>(spec.path.c_str()),  // 模型文件路径
                0,                                       // flags
                spec.class_count,                       // 类别数量
                static_cast<int>(i),                    // 模型槽位索引
                RKNN_NPU_CORE_AUTO,                     // 自动选择 NPU 核心
                spec.label_path,                        // 标签文件路径
                spec.confidence_threshold,              // 置信度阈值
                spec.nms_threshold);                    // NMS 阈值

            if (!models_[i]->isValid()) {
                load_error = "RKNN context is invalid";
            } else {
                // 获取模型输入输出 tensor 属性描述符
                std::vector<rknn_tensor_attr> raw_inputs;
                std::vector<rknn_tensor_attr> raw_outputs;
                if (!models_[i]->copyTensorAttributes(
                        raw_inputs, raw_outputs)) {
                    load_error = "RKNN tensor attributes are unavailable";
                } else {
                    // 执行一次哑推理（warm-up），确保 RKNN NPU 上下文真正可用
                    cv::Mat dummy_frame = cv::Mat::zeros(640, 640, CV_8UC3);
                    models_[i]->ori_img = dummy_frame;
                    detect_result_group_t dummy_results{};
                    if (models_[i]->interf(dummy_results, false, &npu_mutex_) != 0) {
                        load_error = "RKNN NPU context warm-up failed";
                    } else {
                        // 深拷贝 tensor 属性到注册表
                        auto inputs = copyTensorDescriptors(raw_inputs);
                        auto outputs = copyTensorDescriptors(raw_outputs);
                        // 更新注册表状态：Ready（加载成功）
                        if (!model_registry_.updateContext(
                                *handle, handle->generation(),
                                ModelContextState::Ready,
                                std::move(inputs), std::move(outputs))) {
                            load_error = "cannot publish Ready registry entry";
                        }
                    }
                }
            }
        } catch (const std::exception& error) {
            load_error = error.what();  // 捕获并记录异常信息
        } catch (...) {
            load_error = "unknown model loading exception";
        }

        // 加载失败处理
        if (!load_error.empty()) {
            startup_ok = false;
            model_registry_.updateContext(
                *handle, handle->generation(), ModelContextState::Failed,
                {}, {}, load_error);  // 更新注册表状态：Failed
            models_[i].reset();  // 释放模型对象
            std::cerr << "[InferenceService] load failed " << spec.name
                      << ": " << load_error << '\n';
            continue;
        }

        // 加载成功日志
        std::cout << "[InferenceService] loaded model=" << spec.name
                  << " version=" << spec.version
                  << " labels=" << spec.label_path
                  << " classes=" << spec.class_count
                  << " slot=" << i << '\n';
    }

    // 启动失败处理：回滚所有模型状态
    if (!startup_ok) {
        // 在销毁成功加载的上下文之前发布 Retired 状态，避免读者观察到 Ready 但对象不存在
        for (size_t i = 0; i < models_.size(); ++i) {
            const auto entry = model_registry_.get(model_handles_[i]);
            if (entry && entry->context_state == ModelContextState::Ready) {
                // 发布 Retired 状态（启动回滚）
                model_registry_.updateContext(
                    model_handles_[i], entry->generation,
                    ModelContextState::Retired,
                    entry->inputs, entry->outputs,
                    "startup transaction rolled back");
            } else if (entry &&
                       entry->context_state == ModelContextState::Loading) {
                // 发布 Failed 状态（加载未完成）
                model_registry_.updateContext(
                    model_handles_[i], entry->generation,
                    ModelContextState::Failed, {}, {},
                    "startup transaction did not complete");
            }
        }
        for (auto& model : models_) model.reset();  // 释放所有模型
        initialized_.store(false, std::memory_order_release);
        return false;
    }

    // 输出路由配置摘要
    for (size_t policy = 0; policy < config_.policy_model_masks.size(); ++policy) {
        std::cout << "[InferenceService] route policy=" << policy
                  << " mask=0x" << std::hex << static_cast<int>(
                         config_.policy_model_masks[policy])
                  << std::dec << " models_per_frame="
                  << config_.policy_models_per_frame[policy] << '\n';
    }

    initialized_.store(true, std::memory_order_release);  // 标记初始化完成
    return true;
}

// ============================================================================
// modelSlotForHandle: 通过 ModelHandle 查找对应的固定槽位索引
// ============================================================================
int InferenceService::modelSlotForHandle(const ModelHandle& handle) const {
    for (size_t i = 0; i < model_handles_.size(); ++i) {
        if (model_handles_[i] == handle) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// ============================================================================
// executeJob: 执行单个推理任务（供 NpuInferenceWorker 调用）
// @param job    推理任务（包含模型句柄、流 ID、帧描述符等）
// @param output 输出参数，检测结果填充到此结构
// @return       true=推理成功，false=失败
//
// 执行流程：
// 1. 基础检查（服务就绪、热管理）
// 2. 通过 ModelHandle 定位模型槽位
// 3. 检查输入帧有效性
// 4. RGA 准备输入（DMA-BUF -> RKNN 输入缓冲区）
// 5. 执行 RKNN 推理
// 6. 类别过滤和性能统计
// ============================================================================
bool InferenceService::executeJob(InferenceJob& job,
                                  detect_result_group_t& output) {
    output = detect_result_group_t{};  // 初始化为空结果

    // 1. 基础检查：服务是否已初始化
    if (!initialized_.load(std::memory_order_acquire)) {
        return false;  // 服务未就绪
    }
    // 检查 NPU 温度是否过热
    if (thermal_mgr_ && thermal_mgr_->shouldSkipInference()) {
        return false;  // 热节流，跳过推理
    }

    // 2. 通过 ModelHandle 定位模型槽位
    const int slot = modelSlotForHandle(job.model_handle);
    if (slot < 0) {
        return false;  // 无效句柄
    }
    // 获取该流 ID 对应的策略索引
    const auto policy = inferencePolicyIndex(job.stream_id);
    if (!policy) {
        return false;  // 流 ID 无对应策略
    }

    std::shared_lock<std::shared_mutex> lifecycle_lock(lifecycle_mutex_);
    auto& model = models_[slot];
    if (!model || !model->isValid()) {
        return false;  // 模型无效
    }

    // 3. 检查输入帧有效性
    const auto& frame = job.frame;
    if (!frame.valid()) {
        return false;  // 帧无效
    }

    // 4. 准备推理输入：使用 RGA 将 DMA-BUF 转换为 RKNN 输入格式
    const auto started = std::chrono::steady_clock::now();
    const auto prepared = model->prepareFromFd(
        frame.dma_fd,                           // DMA-BUF 文件描述符
        static_cast<int>(frame.width),          // 帧宽度
        static_cast<int>(frame.height),         // 帧高度
        static_cast<int>(frame.width_stride),   // 宽度步长（对齐）
        static_cast<int>(frame.height_stride),  // 高度步长（对齐）
        frame.buffer_size,                      // 缓冲区大小
        toRgaPixelFormat(frame.pixel_format),   // 像素格式（NV12/NV21）
        static_cast<int>(frame.rotation),       // 旋转角度
        RgaColorSpace::Bt709Limited);           // 色彩空间

    if (prepared != 0) {
        return false;  // RGA 准备失败
    }

    // RGA 同步完成后，NPU 不再访问解码 DMA-BUF，可立即归还
    job.frame.lease.reset();

    // 5. 执行 RKNN 推理
    const auto infer_result = model->inferPrepared(output, &npu_mutex_);
    if (infer_result != 0) {
        return false;  // 推理执行失败
    }

    // 6. 类别过滤：按策略配置的 class_filter 过滤检测结果
    const auto slot_index = static_cast<std::size_t>(slot);
    applyPolicyClassFilter(
        slot_index,
        config_.models[slot_index].policy_class_filter[*policy],
        output);

    // 7. 性能统计：使用统一的 InferenceStats
    const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - started).count();
    model_stats_[slot_index].latency.record(elapsed_us);  // 记录延迟

    if (infer_result == 0) {
        model_stats_[slot_index].success_rate.record_success();  // 成功
    } else {
        model_stats_[slot_index].success_rate.record_failure();  // 失败
    }
    model_stats_[slot_index].total_inferences.inc();  // 总推理次数 +1

    return true;
}

// ============================================================================
// shutdown: 关闭推理服务，释放所有模型资源
// 加锁保护 model 数组的释放操作，防止与正在执行的推理产生竞态。
// ============================================================================
void InferenceService::shutdown() {
    std::unique_lock<std::shared_mutex> lifecycle_lock(lifecycle_mutex_);
    initialized_.store(false, std::memory_order_release); // 首先阻止新的推理提交
    std::array<std::unique_lock<std::mutex>, kMaxInferenceModels> model_locks{
        std::unique_lock<std::mutex>(model_mutex_[0]),
        std::unique_lock<std::mutex>(model_mutex_[1]),
        std::unique_lock<std::mutex>(model_mutex_[2]),
        std::unique_lock<std::mutex>(model_mutex_[3])};
    std::lock_guard<std::mutex> lock(npu_mutex_); // 锁顺序固定为 model -> NPU
    for (const auto& handle : model_handles_) {
        const auto entry = model_registry_.get(handle);
        if (entry && entry->context_state == ModelContextState::Ready) {
            model_registry_.updateContext(
                handle, entry->generation, ModelContextState::Retired,
                entry->inputs, entry->outputs, "inference service stopped");
        }
    }
    for (auto& model : models_) model.reset();    // 逐一释放所有模型
}

// ============================================================================
// infer: 执行推理（cv::Mat 输入路径，备用）
// @param frame     输入 BGR888 图像
// @param stream_id 稳定六路身份
// @return          推理结果（包含带流、任务和模型代际身份的结果集合）
//
// @deprecated 推荐使用 executeJob()，此函数保留作为备用路径
// ============================================================================
InferenceResult InferenceService::infer(const cv::Mat& frame, StreamId stream_id) {
    if (!isValidStreamId(stream_id)) return invalidStreamResult();  // 流 ID 无效
    if (frame.empty()) {
        // 空帧处理：返回跳过状态
        InferenceResult result;
        result.skipped = true;
        result.skip_reason = "empty_frame";
        return result;
    }
    return executeInferenceCore(&frame, nullptr, stream_id); // 委托给核心实现
}

// ============================================================================
// inferFromFd: 执行推理（DMA-BUF FD 输入路径，零拷贝，备用）
// @param desc 帧描述符（包含 DMA-BUF FD、尺寸、stride 等）
// @return     推理结果
//
// @deprecated 推荐使用 executeJob()，此函数保留作为备用路径
// ============================================================================
InferenceResult InferenceService::inferFromFd(InferenceFrameDesc desc) {
    if (!isValidStreamId(desc.stream_id)) return invalidStreamResult();  // 流 ID 无效
    if (!desc.valid()) {
        // 无效描述符：返回跳过状态
        InferenceResult result;
        result.skipped = true;
        result.skip_reason = "invalid_frame_desc";
        return result;
    }
    return executeInferenceCore(nullptr, &desc, desc.stream_id); // 委托给核心实现
}

// ============================================================================
// executeInferenceCore: 推理核心实现（统一处理 cv::Mat 和 FD 两种输入路径）
// @param frame     cv::Mat 帧指针（cv::Mat 路径使用，FD 路径为 nullptr）
// @param desc      帧描述符指针（FD 路径使用，cv::Mat 路径为 nullptr）
// @param stream_id 稳定六路身份
// @return          推理结果
//
// 完整推理流程：
// 1. 前置检查：服务就绪、热管理
// 2. 路由计算：根据 policy_model_masks 确定需要运行的模型列表
// 3. Round-Robin 选择：从活跃模型中轮转选取 run_count 个
// 4. 逐个模型推理（加锁保护每个模型的 RKNN 上下文）
// 5. 共享预处理缓冲区：同帧首模型的预处理结果后续模型可复用
// 6. 类别过滤：按 policy 的 policy_class_filter 过滤结果
// 7. 性能统计：记录耗时、次数、最大值等
//
// 注意：此函数目前未被实际调用（实际使用 executeJob），保留作为备用路径。
// ============================================================================
InferenceResult InferenceService::executeInferenceCore(const cv::Mat* frame,
                                            InferenceFrameDesc* desc,
                                            StreamId stream_id) {
    InferenceResult result;

    // 流 ID 检查：必须在访问策略数组、轮转状态、RGA/RKNN 之前完成
    const auto runtime_source = streamIndex(stream_id);     // 运行时身份（用于轮转计数）
    const auto policy_source = inferencePolicyIndex(stream_id);  // 策略索引（用于路由掩码）
    if (!runtime_source || !policy_source) return invalidStreamResult();

    std::shared_lock<std::shared_mutex> lifecycle_lock(lifecycle_mutex_);  // 共享锁，允许并发读

    // ---- 1. 前置检查 ----
    if (!initialized_.load(std::memory_order_acquire)) {
        result.skipped = true;
        result.skip_reason = "service_not_ready"; // 服务未就绪
        return result;
    }

    // 热管理：NPU 过热时跳过推理
    if (thermal_mgr_ && thermal_mgr_->shouldSkipInference()) {
        result.skipped = true;
        result.skip_reason = "thermal_throttle"; // 热节流
        return result;
    }

    // ---- 2. 路由计算 ----
    // 六路运行时身份映射到两类配置策略
    const size_t policy = *policy_source;  // 策略索引
    const uint8_t route_mask = config_.policy_model_masks[policy];  // 该策略启用的模型掩码

    // 收集活跃模型：检查每个模型槽位是否被路由掩码启用
    std::array<size_t, kMaxInferenceModels> active{};
    size_t active_count = 0;
    for (size_t i = 0; i < models_.size(); ++i) {
        // 检查：模型存在 + 掩码启用 + (FD路径要求支持FD输入)
        if (models_[i] && (route_mask & (1u << i)) &&
            (!desc || models_[i]->supportsFdInput())) {
            active[active_count++] = i;  // 记录活跃模型槽位
        }
    }
    if (active_count == 0) {
        result.skipped = true;
        result.skip_reason = desc ? "no_fd_model_for_source" : "no_model_for_source";
        return result;  // 无可用模型
    }

    // ---- 3. Round-Robin 轮转选择 ----
    // 每帧运行 run_count 个模型（由配置决定，不超过活跃模型总数）
    const size_t run_count = std::min(active_count, static_cast<size_t>(
        std::max(1, config_.policy_models_per_frame[policy])));
    // 原子递增轮转计数（每路独立计数），计算本轮起始索引
    const size_t start =
        source_round_robin_[*runtime_source].fetch_add(run_count) % active_count;

    // 根据起始索引选择本轮要运行的模型
    std::array<size_t, kMaxInferenceModels> selected{};
    for (size_t offset = 0; offset < run_count; ++offset) {
        selected[offset] = active[(start + offset) % active_count];
    }

    // finish_model: 模型推理完成后的处理回调
    auto finish_model = [&](size_t index, bool ok, int64_t elapsed,
                            detect_result_group_t& detections) {
        // 更新性能统计：使用统一的 InferenceStats
        model_stats_[index].total_inferences.inc();  // 总推理次数 +1
        model_stats_[index].latency.record(elapsed);  // 记录延迟

        if (ok) {
            model_stats_[index].success_rate.record_success();  // 成功计数 +1
        } else {
            model_stats_[index].success_rate.record_failure();  // 失败计数 +1
            return;  // 推理失败，不处理结果
        }

        // 按策略配置的 class_filter 过滤检测结果
        applyPolicyClassFilter(
            index,
            config_.models[index].policy_class_filter[policy],
            detections);

        // 将结果追加到结果集合
        const auto append_status = result.results.append(
            stream_id,
            taskClassForModelSlot(index),
            static_cast<std::uint16_t>(index),
            model_handles_[index],
            model_handles_[index].generation(),
            detections);
        if (append_status == ResultCollectionAppendStatus::Added) {
            result.success = true; // 至少一个带完整身份的模型结果
        }
    };

    // ---- 4. FD 路径：批量准备 + 批量推理 ----
    if (desc) {
        // 按稳定顺序获取所有模型的锁，防止死锁
        std::array<size_t, kMaxInferenceModels> lock_order = selected;
        std::sort(lock_order.begin(), lock_order.begin() + run_count);
        std::array<std::unique_lock<std::mutex>, kMaxInferenceModels> model_locks;
        for (size_t slot = 0; slot < run_count; ++slot) {
            model_locks[slot] = std::unique_lock<std::mutex>(
                model_mutex_[lock_order[slot]]);
        }

        // 批量准备：所有模型同时准备输入（RGA 转换）
        std::array<bool, kMaxInferenceModels> prepared{};
        std::array<int64_t, kMaxInferenceModels> elapsed_us{};
        for (size_t slot = 0; slot < run_count; ++slot) {
            const size_t index = selected[slot];
            const auto started = std::chrono::steady_clock::now();
            prepared[index] = models_[index]->prepareFromFd(
                desc->dma_fd, desc->width, desc->height,
                desc->width_stride, desc->height_stride, desc->buffer_size,
                desc->pixel_format, desc->rotation, desc->color_space) == 0;
            elapsed_us[index] += std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - started).count();
        }

        // RGA 同步完成后，解码器可以回收 DMA-BUF（不再被任何模型访问）
        desc->frame_hold.reset();

        // 批量推理：执行已准备好的模型的 RKNN 推理
        for (size_t slot = 0; slot < run_count; ++slot) {
            const size_t index = selected[slot];
            bool ok = false;
            detect_result_group_t detections{};
            if (prepared[index]) {
                const auto started = std::chrono::steady_clock::now();
                ok = models_[index]->inferPrepared(
                    detections, &npu_mutex_) == 0;
                elapsed_us[index] += std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - started).count();
            }
            finish_model(index, ok, elapsed_us[index], detections);
            // 解锁：找到对应的锁索引并释放
            const auto lock_end = lock_order.begin() + run_count;
            const auto lock_it = std::lower_bound(lock_order.begin(), lock_end, index);
            if (lock_it != lock_end && *lock_it == index) {
                model_locks[static_cast<size_t>(lock_it - lock_order.begin())].unlock();
            }
        }
        return result;
    }

    // ---- 5. cv::Mat 路径：共享预处理 + 逐个推理 ----
    cv::Mat shared_preproc;  // 共享预处理缓冲区
    for (size_t slot = 0; slot < run_count; ++slot) {
        const size_t index = selected[slot];
        std::lock_guard<std::mutex> model_lock(model_mutex_[index]);
        const auto started = std::chrono::steady_clock::now();
        // 复用前一个模型的预处理结果（如果有）
        if (!shared_preproc.empty()) models_[index]->setSharedPreproc(shared_preproc);
        models_[index]->ori_img = *frame;
        detect_result_group_t detections{};
        const bool ok = models_[index]->interf(
            detections, false, &npu_mutex_) == 0;
        // 第一个成功的模型保存预处理结果供后续使用
        if (shared_preproc.empty() && ok) {
            shared_preproc = models_[index]->getPreprocessedBuf();
        }
        const int64_t elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - started).count();
        finish_model(index, ok, elapsed, detections);
    }
    return result;
}

// ============================================================================
// modelEntry: 固定启动槽位到动态 Registry entry 的只读适配。
// Registry 不参与 executeInferenceCore 逐帧热路径。
// ============================================================================
ModelRegistry::EntryPtr InferenceService::modelEntry(
    InferenceModelId model_id) const {
    const auto index = static_cast<std::size_t>(model_id);
    if (index >= model_handles_.size()) return {};
    std::shared_lock<std::shared_mutex> lifecycle_lock(lifecycle_mutex_);
    return model_registry_.get(model_handles_[index]);
}

// ============================================================================
// setCoreMask: 设置所有模型的 NPU 核心掩码
// @param mask RKNN 核心掩码（控制使用哪些 NPU 核心）
//
// 运行时动态调整 NPU 核心分配策略。
// ============================================================================
void InferenceService::setCoreMask(rknn_core_mask mask) {
    std::shared_lock<std::shared_mutex> lifecycle_lock(lifecycle_mutex_);
    std::array<std::unique_lock<std::mutex>, kMaxInferenceModels> model_locks{
        std::unique_lock<std::mutex>(model_mutex_[0]),
        std::unique_lock<std::mutex>(model_mutex_[1]),
        std::unique_lock<std::mutex>(model_mutex_[2]),
        std::unique_lock<std::mutex>(model_mutex_[3])};
    std::lock_guard<std::mutex> lock(npu_mutex_); // 与推理保持一致的锁顺序，避免死锁
    for (auto& model : models_) if (model) model->setCoreMask(mask); // 逐一设置
}

// ============================================================================
// statsSnapshot: 获取推理性能统计快照（线程安全）
// @return ModelRuntimeStats 结构体，包含每模型的：
//         - count: 累计推理次数
//         - last_us: 最近一次推理耗时（微秒）
//         - max_us: 最大推理耗时（微秒）
//         - average_us: 平均推理耗时（微秒）
// ============================================================================
InferenceService::ModelRuntimeStats InferenceService::statsSnapshot() const {
    ModelRuntimeStats stats;
    for (size_t i = 0; i < stats.count.size(); ++i) {
        stats.count[i] = model_stats_[i].total_inferences.value();  // 总推理次数
        stats.last_us[i] = model_stats_[i].latency.last_us();      // 最近耗时
        stats.max_us[i] = model_stats_[i].latency.max_us();       // 最大耗时
        stats.average_us[i] = model_stats_[i].latency.average_us();  // 平均耗时
    }
    return stats;
}

}  // namespace pipeline
