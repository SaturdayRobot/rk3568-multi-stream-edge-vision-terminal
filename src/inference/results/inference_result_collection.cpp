/**
 * @file inference_result_collection.cpp
 * @brief 推理结果收集器实现
 *
 * 负责收集和管理单帧多模型推理结果，支持：
 * - 六路流 × 三类任务（Person/PPE/Specific）的结果聚合
 * - 模型代次验证：拒绝过期模型的检测结果
 * - 槽位映射：确保各类任务使用正确的模型槽位
 */

#include "inference/results/inference_result_collection.h"

#include <algorithm>

namespace pipeline {
namespace {

/**
 * @brief 复制并预处理检测结果
 * @param source 源检测结果
 * @param model_slot 模型槽位编号
 * @return 复制并过滤后的检测结果
 *
 * 关键处理：
 * - 限制检测数量不超过 OBJ_NUMB_MAX_SIZE
 * - 按模型槽位过滤无效类别（如 Person 槽位只保留 person 类）
 */
detect_result_group_t copyDetections(
    const detect_result_group_t& source,
    std::uint16_t model_slot) {
    detect_result_group_t target{};
    target.id = source.id;
    target.count = std::clamp(source.count, 0, OBJ_NUMB_MAX_SIZE);
    for (int index = 0; index < target.count; ++index) {
        target.results[index] = source.results[index];
    }
    sanitize_detection_group_for_model_slot(
        model_slot == kNoInferenceModelSlot ? -1 : static_cast<int>(model_slot),
        &target);
    return target;
}

/**
 * @brief 校验模型槽位与任务类型的匹配关系
 * @param task_class 推理任务类型
 * @param model_slot 模型槽位编号
 * @return 是否有效
 *
 * 槽位分配规则：
 * - Person 任务只能使用 kPersonInferenceModelSlot (槽位 0)
 * - PPE 任务只能使用 kPpeInferenceModelSlot (槽位 2)
 * - Specific/Maintenance 任务可使用除 Person/PPE 外的任意槽位
 */
bool validCompatibleSlot(
    InferenceTaskClass task_class,
    std::uint16_t model_slot) {
    if (model_slot == kNoInferenceModelSlot) {
        return task_class == InferenceTaskClass::Specific ||
               task_class == InferenceTaskClass::Maintenance;
    }
    if (model_slot >= kCompatibleInferenceModelSlotCount) return false;
    switch (task_class) {
        case InferenceTaskClass::Person:
            return model_slot == kPersonInferenceModelSlot;
        case InferenceTaskClass::Ppe:
            return model_slot == kPpeInferenceModelSlot;
        case InferenceTaskClass::Specific:
            return model_slot != kPersonInferenceModelSlot &&
                   model_slot != kPpeInferenceModelSlot;
        case InferenceTaskClass::Maintenance:
        case InferenceTaskClass::Invalid:
            return false;
    }
    return false;
}

}  // namespace

/**
 * @brief 添加检测结果到收集器
 * @param stream_id 流标识
 * @param task_class 任务类型（Person/PPE/Specific）
 * @param model_slot 模型槽位
 * @param model_handle 模型句柄
 * @param model_generation 模型代次
 * @param detections 检测结果
 * @return 添加状态：成功/重复/已满/无效
 *
 * 验证步骤：
 * 1. 检查流ID、任务类型、模型句柄有效性
 * 2. 验证模型代次是否为最新
 * 3. 检查槽位与任务类型是否匹配
 * 4. 检测数量是否在有效范围内
 */
ResultCollectionAppendStatus InferenceResultCollection::append(
    StreamId stream_id,
    InferenceTaskClass task_class,
    std::uint16_t model_slot,
    const ModelHandle& model_handle,
    std::uint32_t model_generation,
    const detect_result_group_t& detections) {
    const auto entry = model_handle.entry();
    const bool valid_model =
        entry &&
        entry->generation == model_generation &&
        (entry->context_state == ModelContextState::Ready ||
         entry->context_state == ModelContextState::Retired);
    if (!isValidStreamId(stream_id) ||
        !isValidInferenceTaskClass(task_class) ||
        !model_handle ||
        model_generation == 0 ||
        !valid_model ||
        !validCompatibleSlot(task_class, model_slot) ||
        detections.count < 0 ||
        detections.count > OBJ_NUMB_MAX_SIZE) {
        return ResultCollectionAppendStatus::RejectedInvalid;
    }

    for (std::size_t index = 0; index < count_; ++index) {
        const auto& item = items_[index];
        if (item.stream_id == stream_id &&
            (item.task_class == task_class ||
             (model_slot != kNoInferenceModelSlot &&
              item.model_slot == model_slot))) {
            return ResultCollectionAppendStatus::RejectedDuplicate;
        }
    }
    if (full()) return ResultCollectionAppendStatus::RejectedFull;

    auto& item = items_[count_++];
    item.stream_id = stream_id;
    item.task_class = task_class;
    item.model_slot = model_slot;
    item.model_handle = model_handle;
    item.model_entry = entry;
    item.model_generation = model_generation;
    item.detections = copyDetections(detections, model_slot);
    return ResultCollectionAppendStatus::Added;
}

/**
 * @brief 查找指定流和任务的最新检测结果
 * @param stream_id 流标识
 * @param task_class 任务类型
 * @return 匹配的结果指针，未找到返回 nullptr
 *
 * 按 index 从后往前遍历，最新添加的结果排在后面
 */
const CollectedInferenceResult* InferenceResultCollection::find(
    StreamId stream_id,
    InferenceTaskClass task_class) const {
    for (std::size_t index = count_; index > 0; --index) {
        const auto& item = items_[index - 1];
        if (item.matches(stream_id, task_class)) return &item;
    }
    return nullptr;
}

/**
 * @brief 按模型槽位查找检测结果
 * @param stream_id 流标识
 * @param model_slot 模型槽位编号
 * @return 匹配的结果指针
 *
 * 用于直接定位特定模型槽位的结果（如查找 Person 模型的检测）
 */
const CollectedInferenceResult* InferenceResultCollection::findModelSlot(
    StreamId stream_id,
    std::uint16_t model_slot) const {
    if (model_slot == kNoInferenceModelSlot ||
        model_slot >= kCompatibleInferenceModelSlotCount) {
        return nullptr;
    }
    for (std::size_t index = count_; index > 0; --index) {
        const auto& item = items_[index - 1];
        if (item.stream_id == stream_id && item.model_slot == model_slot) {
            return &item;
        }
    }
    return nullptr;
}

/**
 * @brief 清空所有收集的结果
 *
 * 重置 count_ 并清空所有 items_ 数组项
 */
void InferenceResultCollection::clear() {
    for (std::size_t index = 0; index < count_; ++index) {
        items_[index] = {};
    }
    count_ = 0;
}

const char* resultCollectionAppendStatusName(
    ResultCollectionAppendStatus status) {
    switch (status) {
        case ResultCollectionAppendStatus::Added: return "added";
        case ResultCollectionAppendStatus::RejectedInvalid:
            return "rejected_invalid";
        case ResultCollectionAppendStatus::RejectedDuplicate:
            return "rejected_duplicate";
        case ResultCollectionAppendStatus::RejectedFull:
            return "rejected_full";
    }
    return "unknown";
}

}  // namespace pipeline
