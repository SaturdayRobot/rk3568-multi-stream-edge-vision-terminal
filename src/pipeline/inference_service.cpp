/**
 * @file inference_service.cpp
 * @brief AI 推理服务实现
 *
 * 该文件实现了 InferenceService 类，是整个系统的核心推理引擎。
 *
 * 主要职责：
 * 1. 管理多个 RKNN 模型（最多 kMaxInferenceModels 个）的生命周期
 * 2. 提供统一的推理接口：infer()（cv::Mat 路径）和 inferFromFd()（DMA-BUF FD 路径）
 * 3. 实现模型轮转调度（Round-Robin）：多模型按源类型路由，每帧轮转执行部分模型
 * 4. 支持同类过滤（policy_class_filter）：按配置策略过滤检测结果的类别
 * 5. 支持共享预处理缓冲区：同帧首个模型的 RGA 预处理结果可复用，减少重复计算
 * 6. 提供推理性能统计：次数、平均耗时、最大耗时、最近耗时
 * 7. 支持 NPU 热管理（thermal_mgr_）：过热时自动跳帧
 *
 * 模型路由机制（policy_model_masks）：
 * - 六路使用稳定 StreamId；配置仍分 ExternalRtsp / Imx415 两类策略
 * - 掩码的每一位对应一个模型槽位（bit 0 → models_[0]）
 * - policy_models_per_frame 控制每帧执行该策略中的几个模型
 * - 每个 StreamId 使用独立 Round-Robin 状态
 *
 * 零拷贝推理路径（inferFromFd）：
 * - 从 MPP 硬件解码器获取 DMA-BUF FD
 * - RGA 从解码 FD 读取 NV12，直接写入 RKNN 绑定的 RGB DMA-BUF
 * - NPU 从绑定输入 DMA-BUF 读取，不经过中间 cv::Mat/rknn_inputs_set
 * - RGA 预处理由 RKNN 模型内部完成
 */
#include "pipeline/inference_service.h"

#include <algorithm>  // std::min, std::max, std::sort
#include <chrono>     // std::chrono
#include <exception>  // std::exception
#include <iostream>   // 控制台输出
#include <string>     // std::string
#include <utility>    // std::move
#include <vector>     // std::vector

#include "utils/npu_thermal_manager.h" // NPU 热管理（过热保护）
#include "utils/rknnPool.hpp"          // RKNN 模型池封装

namespace pipeline {

namespace {

InferenceResult invalidStreamResult() {
    InferenceResult result;
    result.skipped = true;
    result.skip_reason = "invalid_stream_id";
    return result;
}

InferenceTaskClass taskClassForModelSlot(std::size_t index) {
    if (index == static_cast<std::size_t>(InferenceModelId::Coco)) {
        return InferenceTaskClass::Person;
    }
    if (index == static_cast<std::size_t>(InferenceModelId::Ppe)) {
        return InferenceTaskClass::Ppe;
    }
    return InferenceTaskClass::Specific;
}

TensorDescriptor copyTensorDescriptor(const rknn_tensor_attr& source) {
    TensorDescriptor target;
    target.index = source.index;
    const auto name_end = std::find(
        source.name, source.name + RKNN_MAX_NAME_LEN, '\0');
    target.name.assign(source.name, name_end);
    const auto dimension_count = std::min<std::size_t>(
        source.n_dims, RKNN_MAX_DIMS);
    target.dimensions.assign(
        source.dims, source.dims + dimension_count);
    target.element_count = source.n_elems;
    target.size_bytes = source.size;
    target.size_with_stride = source.size_with_stride;
    target.width_stride = source.w_stride;
    target.height_stride = source.h_stride;
    target.format = static_cast<std::int32_t>(source.fmt);
    target.data_type = static_cast<std::int32_t>(source.type);
    target.quantization_type = static_cast<std::int32_t>(source.qnt_type);
    target.fractional_length = source.fl;
    target.zero_point = source.zp;
    target.scale = source.scale;
    target.pass_through = source.pass_through != 0;
    return target;
}

RgaPixelFormat toRgaPixelFormat(InferencePixelFormat pixel_format) {
    switch (pixel_format) {
        case InferencePixelFormat::Nv12:
            return RgaPixelFormat::NV12;
        case InferencePixelFormat::Nv21:
            return RgaPixelFormat::NV21;
        case InferencePixelFormat::Nv16:
            return RgaPixelFormat::NV16;
        case InferencePixelFormat::Bgr888:
            return RgaPixelFormat::BGR888;
        case InferencePixelFormat::Rgb888:
            return RgaPixelFormat::RGB888;
        case InferencePixelFormat::Invalid:
            break;
    }
    return RgaPixelFormat::NV12;
}

std::vector<TensorDescriptor> copyTensorDescriptors(
    const std::vector<rknn_tensor_attr>& sources) {
    std::vector<TensorDescriptor> targets;
    targets.reserve(sources.size());
    for (const auto& source : sources) {
        targets.push_back(copyTensorDescriptor(source));
    }
    return targets;
}

void applyPolicyClassFilter(
    std::size_t model_slot,
    const std::set<int>& class_filter,
    detect_result_group_t& detections) {
    const int valid_count =
        std::clamp(detections.count, 0, OBJ_NUMB_MAX_SIZE);
    if (class_filter.empty()) {
        detections.count = valid_count;
        sanitize_detection_group_for_model_slot(
            static_cast<int>(model_slot), &detections);
        return;
    }

    int kept = 0;
    for (int item = 0; item < valid_count; ++item) {
        if (class_filter.count(detections.results[item].class_id) == 0) {
            continue;
        }
        if (kept != item) {
            detections.results[kept] = detections.results[item];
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
        if ((route_mask & static_cast<std::uint8_t>(~valid_model_mask)) != 0) {
            std::cerr << "[InferenceService] route contains unsupported model slot: 0x"
                      << std::hex << static_cast<int>(route_mask) << std::dec
                      << '\n';
            return false;
        }
        if ((route_mask & required_core_model_mask) !=
            required_core_model_mask) {
            std::cerr << "[InferenceService] policy=" << policy
                      << " must include both COCO/person and PPE models\n";
            return false;
        }
        if ((route_mask &
             static_cast<std::uint8_t>(~required_core_model_mask)) != 0) {
            std::cerr << "[InferenceService] policy=" << policy
                      << " selects a fixed model outside current COCO/PPE scope\n";
            return false;
        }
        required_model_mask =
            static_cast<std::uint8_t>(required_model_mask | route_mask);
    }

    // A previous failed initialization may leave diagnostic registry entries.
    // No inference can be active while the lifecycle writer lock is held.
    for (auto& model : models_) model.reset();
    for (auto& handle : model_handles_) handle = ModelHandle{};
    model_registry_.clear();
    config_ = config;
    bool startup_ok = true;

    // 只加载至少一个策略实际选择的模型。未路由的 Fire/Specific 不占 RKNN context。
    for (size_t i = 0; i < models_.size(); ++i) {
        if ((required_model_mask & static_cast<std::uint8_t>(1u << i)) == 0) {
            continue;
        }

        const auto& spec = config_.models[i];
        ModelRegistration registration;
        registration.model_id = spec.name;
        registration.version = spec.version;
        registration.path = spec.path;
        registration.label_path = spec.label_path;
        registration.class_count = spec.class_count;
        registration.confidence_threshold = spec.confidence_threshold;
        registration.nms_threshold = spec.nms_threshold;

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
        if (!model_registry_.updateContext(
                *handle, handle->generation(), ModelContextState::Loading,
                {}, {})) {
            startup_ok = false;
            std::cerr << "[InferenceService] cannot mark model loading: "
                      << spec.name << '\n';
            continue;
        }

        std::string load_error;
        try {
            models_[i] = std::make_unique<rknn_lite>(
                const_cast<char*>(spec.path.c_str()),
                0,
                spec.class_count,
                static_cast<int>(i),
                RKNN_NPU_CORE_AUTO,
                spec.label_path,
                spec.confidence_threshold,
                spec.nms_threshold);

            if (!models_[i]->isValid()) {
                load_error = "RKNN context is invalid";
            } else {
                std::vector<rknn_tensor_attr> raw_inputs;
                std::vector<rknn_tensor_attr> raw_outputs;
                if (!models_[i]->copyTensorAttributes(
                        raw_inputs, raw_outputs)) {
                    load_error = "RKNN tensor attributes are unavailable";
                } else {
                    // Perform 1 dummy inference step during context initialization to warm up RKNN NPU context
                    cv::Mat dummy_frame = cv::Mat::zeros(640, 640, CV_8UC3);
                    models_[i]->ori_img = dummy_frame;
                    detect_result_group_t dummy_results{};
                    if (models_[i]->interf(dummy_results, false, &npu_mutex_) != 0) {
                        load_error = "RKNN NPU context warm-up failed";
                    } else {
                        auto inputs = copyTensorDescriptors(raw_inputs);
                        auto outputs = copyTensorDescriptors(raw_outputs);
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
            load_error = error.what();
        } catch (...) {
            load_error = "unknown model loading exception";
        }

        if (!load_error.empty()) {
            startup_ok = false;
            model_registry_.updateContext(
                *handle, handle->generation(), ModelContextState::Failed,
                {}, {}, load_error);
            models_[i].reset();
            std::cerr << "[InferenceService] load failed " << spec.name
                      << ": " << load_error << '\n';
            continue;
        }

        std::cout << "[InferenceService] loaded model=" << spec.name
                  << " version=" << spec.version
                  << " labels=" << spec.label_path
                  << " classes=" << spec.class_count
                  << " slot=" << i << '\n';
    }

    if (!startup_ok) {
        // Publish Retired before destroying a successfully loaded context so a
        // reader never observes Ready metadata for an absent runtime model.
        for (size_t i = 0; i < models_.size(); ++i) {
            const auto entry = model_registry_.get(model_handles_[i]);
            if (entry && entry->context_state == ModelContextState::Ready) {
                model_registry_.updateContext(
                    model_handles_[i], entry->generation,
                    ModelContextState::Retired,
                    entry->inputs, entry->outputs,
                    "startup transaction rolled back");
            } else if (entry &&
                       entry->context_state == ModelContextState::Loading) {
                model_registry_.updateContext(
                    model_handles_[i], entry->generation,
                    ModelContextState::Failed, {}, {},
                    "startup transaction did not complete");
            }
        }
        for (auto& model : models_) model.reset();
        initialized_.store(false, std::memory_order_release);
        return false;
    }

    // 输出路由配置
    for (size_t policy = 0; policy < config_.policy_model_masks.size(); ++policy) {
        std::cout << "[InferenceService] route policy=" << policy
                  << " mask=0x" << std::hex << static_cast<int>(
                         config_.policy_model_masks[policy])
                  << std::dec << " models_per_frame="
                  << config_.policy_models_per_frame[policy] << '\n';
    }

    initialized_.store(true, std::memory_order_release);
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
// ============================================================================
bool InferenceService::executeJob(const InferenceJob& job,
                                  detect_result_group_t& output) {
    output = detect_result_group_t{};  // 初始化为空结果

    // 1. 基础检查
    if (!initialized_.load(std::memory_order_acquire)) {
        return false;
    }
    if (thermal_mgr_ && thermal_mgr_->shouldSkipInference()) {
        return false;
    }

    // 2. 通过 ModelHandle 定位模型槽位
    const int slot = modelSlotForHandle(job.model_handle);
    if (slot < 0) {
        return false;
    }
    const auto policy = inferencePolicyIndex(job.stream_id);
    if (!policy) {
        return false;
    }

    std::shared_lock<std::shared_mutex> lifecycle_lock(lifecycle_mutex_);
    auto& model = models_[slot];
    if (!model || !model->isValid()) {
        return false;
    }

    // 3. 检查输入格式
    const auto& frame = job.frame;
    if (!frame.valid()) {
        return false;
    }

    // 4. 准备推理输入（DMA-BUF 路径）
    const auto started = std::chrono::steady_clock::now();
    const auto prepared = model->prepareFromFd(
        frame.dma_fd,
        static_cast<int>(frame.width),
        static_cast<int>(frame.height),
        static_cast<int>(frame.width_stride),
        static_cast<int>(frame.height_stride),
        frame.buffer_size,
        toRgaPixelFormat(frame.pixel_format),
        static_cast<int>(frame.rotation),
        RgaColorSpace::Bt709Limited);

    if (prepared != 0) {
        return false;
    }

    // 5. 执行推理
    const auto infer_result = model->inferPrepared(output, &npu_mutex_);
    if (infer_result != 0) {
        return false;
    }

    const auto slot_index = static_cast<std::size_t>(slot);
    applyPolicyClassFilter(
        slot_index,
        config_.models[slot_index].policy_class_filter[*policy],
        output);

    const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - started).count();
    model_count_[slot_index].fetch_add(1);
    model_total_us_[slot_index].fetch_add(
        static_cast<std::uint64_t>(std::max<std::int64_t>(0, elapsed_us)));
    model_last_us_[slot_index].store(elapsed_us);
    auto current_max = model_max_us_[slot_index].load();
    while (elapsed_us > current_max &&
           !model_max_us_[slot_index].compare_exchange_weak(
               current_max, elapsed_us)) {}

    return true;
}

// ============================================================================
// shutdown: 关闭推理服务，释放所有模型资源
//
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
// infer: 执行推理（cv::Mat 输入路径）
// @param frame     输入 BGR888 图像
// @param stream_id 稳定六路身份
// @return          推理结果（包含带流、任务和模型代际身份的结果集合）
//
// 委托给 inferImpl() 统一执行。
// ============================================================================
InferenceResult InferenceService::infer(const cv::Mat& frame, StreamId stream_id) {
    if (!isValidStreamId(stream_id)) return invalidStreamResult();
    if (frame.empty()) {
        // 空帧处理：返回跳过状态
        InferenceResult result;
        result.skipped = true;
        result.skip_reason = "empty_frame";
        return result;
    }
    return inferImpl(&frame, nullptr, stream_id); // 委托实现
}

// ============================================================================
// inferFromFd: 执行推理（DMA-BUF FD 输入路径，零拷贝）
// @param desc 帧描述符（包含 DMA-BUF FD、尺寸、stride 等）
// @return     推理结果
//
// 委托给 inferImpl() 统一执行。RGA 将 NV12 FD 直接转换到 RKNN 输入 DMA-BUF，
// NPU 从绑定缓冲读取 RGB tensor，不经过中间 cv::Mat。
// ============================================================================
InferenceResult InferenceService::inferFromFd(InferenceFrameDesc desc) {
    if (!isValidStreamId(desc.stream_id)) return invalidStreamResult();
    if (!desc.valid()) {
        // 无效描述符：返回跳过状态
        InferenceResult result;
        result.skipped = true;
        result.skip_reason = "invalid_frame_desc";
        return result;
    }
    return inferImpl(nullptr, &desc, desc.stream_id); // 委托实现
}

// ============================================================================
// inferImpl: 推理核心实现（统一处理 cv::Mat 和 FD 两种输入路径）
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
// ============================================================================
InferenceResult InferenceService::inferImpl(const cv::Mat* frame,
                                            InferenceFrameDesc* desc,
                                            StreamId stream_id) {
    InferenceResult result;

    // Invalid/未知身份必须在策略数组、轮转状态、RGA/RKNN 和生命周期锁之前关闭。
    const auto runtime_source = streamIndex(stream_id);
    const auto policy_source = inferencePolicyIndex(stream_id);
    if (!runtime_source || !policy_source) return invalidStreamResult();

    std::shared_lock<std::shared_mutex> lifecycle_lock(lifecycle_mutex_);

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
    // 六路运行时身份映射到两类配置策略；非法值已在任何数组访问前返回。
    const size_t policy = *policy_source;
    const uint8_t route_mask = config_.policy_model_masks[policy];

    // 固定模型槽位上限为 kMaxInferenceModels，热路径使用栈上数组。
    std::array<size_t, kMaxInferenceModels> active{};
    size_t active_count = 0;
    for (size_t i = 0; i < models_.size(); ++i) {
        if (models_[i] && (route_mask & (1u << i)) &&
            (!desc || models_[i]->supportsFdInput())) {
            active[active_count++] = i;
        }
    }
    if (active_count == 0) {
        result.skipped = true;
        result.skip_reason = desc ? "no_fd_model_for_source" : "no_model_for_source";
        return result;
    }

    // ---- 3. Round-Robin 轮转选择 ----
    // 每帧运行 run_count 个模型（不超过活跃模型总数）
    const size_t run_count = std::min(active_count, static_cast<size_t>(
        std::max(1, config_.policy_models_per_frame[policy])));
    // 原子递增轮转计数并计算起始索引
    const size_t start =
        source_round_robin_[*runtime_source].fetch_add(run_count) % active_count;

    std::array<size_t, kMaxInferenceModels> selected{};
    for (size_t offset = 0; offset < run_count; ++offset) {
        selected[offset] = active[(start + offset) % active_count];
    }

    auto finish_model = [&](size_t index, bool ok, int64_t elapsed,
                            detect_result_group_t& detections) {
        model_count_[index].fetch_add(1);                            // 累计推理次数
        model_total_us_[index].fetch_add(static_cast<uint64_t>(elapsed)); // 累计总耗时
        model_last_us_[index].store(elapsed);                        // 最近一次耗时
        // 更新最大耗时（使用 CAS 循环保证原子性）
        auto current_max = model_max_us_[index].load();
        while (elapsed > current_max &&
               !model_max_us_[index].compare_exchange_weak(current_max, elapsed)) {}

        if (!ok) return;

        applyPolicyClassFilter(
            index,
            config_.models[index].policy_class_filter[policy],
            detections);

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

    if (desc) {
        // Acquire all per-model locks in stable index order. Holding them across the
        // prepare/run split prevents another source from overwriting a prepared input.
        std::array<size_t, kMaxInferenceModels> lock_order = selected;
        std::sort(lock_order.begin(), lock_order.begin() + run_count);
        std::array<std::unique_lock<std::mutex>, kMaxInferenceModels> model_locks;
        for (size_t slot = 0; slot < run_count; ++slot) {
            model_locks[slot] = std::unique_lock<std::mutex>(
                model_mutex_[lock_order[slot]]);
        }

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

        // Every synchronous RGA submission has returned. No selected model accesses
        // the decoder buffer beyond this point, so MPP may recycle it while NPU runs.
        desc->frame_hold.reset();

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
            const auto lock_end = lock_order.begin() + run_count;
            const auto lock_it = std::lower_bound(lock_order.begin(), lock_end, index);
            if (lock_it != lock_end && *lock_it == index) {
                model_locks[static_cast<size_t>(lock_it - lock_order.begin())].unlock();
            }
        }
        return result;
    }

    // cv::Mat path retains shared preprocessing and locks one model at a time.
    cv::Mat shared_preproc;
    for (size_t slot = 0; slot < run_count; ++slot) {
        const size_t index = selected[slot];
        std::lock_guard<std::mutex> model_lock(model_mutex_[index]);
        const auto started = std::chrono::steady_clock::now();
        if (!shared_preproc.empty()) models_[index]->setSharedPreproc(shared_preproc);
        models_[index]->ori_img = *frame;
        detect_result_group_t detections{};
        const bool ok = models_[index]->interf(
            detections, false, &npu_mutex_) == 0;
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
// Registry 不参与 inferImpl 逐帧热路径。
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
        stats.count[i] = model_count_[i].load();       // 累计次数
        stats.last_us[i] = model_last_us_[i].load();   // 最近耗时
        stats.max_us[i] = model_max_us_[i].load();     // 最大耗时
        const uint64_t total = model_total_us_[i].load(); // 累计总耗时
        stats.average_us[i] = stats.count[i] == 0 ? 0 :
            static_cast<int64_t>(total / stats.count[i]); // 平均耗时 = 总耗时 / 次数
    }
    return stats;
}

}  // namespace pipeline
