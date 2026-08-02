/**
 * @file inference_result_collection.h
 * @brief 推理结果收集
 *
 * 管理多路视频流的推理结果收集，按流和任务类型索引。
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "inference/postprocess/postprocess.h"
#include "inference/scheduling/inference_job.h"

namespace pipeline {

// Person + PPE + camera1..5/IMX415 六个 Specific 槽。结果使用 count
// 遍历，不再受 8-bit model mask 的位含义约束。
inline constexpr std::size_t kMaxCollectedInferenceResults = 8;  // 最大收集结果数
inline constexpr std::uint16_t kNoInferenceModelSlot =
    std::numeric_limits<std::uint16_t>::max();  // 无效模型槽位标记
inline constexpr std::uint16_t kCompatibleInferenceModelSlotCount = 4;  // 兼容模型槽位数量
inline constexpr std::uint16_t kPersonInferenceModelSlot = 0;  // Person 模型槽位索引
inline constexpr std::uint16_t kPpeInferenceModelSlot = 2;     // PPE 模型槽位索引

/**
 * @brief 单条收集的推理结果
 */
struct CollectedInferenceResult {
    StreamId stream_id = StreamId::Invalid;  // 流标识
    InferenceTaskClass task_class = InferenceTaskClass::Invalid;  // 任务类型
    std::uint16_t model_slot = kNoInferenceModelSlot;  // 模型槽位
    ModelHandle model_handle;  // 模型句柄
    ModelRegistry::EntryPtr model_entry;  // 模型条目指针
    std::uint32_t model_generation = 0;  // 模型代次
    detect_result_group_t detections{};  // 检测结果

    /**
     * @brief 检查是否匹配指定的流和任务类型
     * @param expected_stream 期望的流标识
     * @param expected_task 期望的任务类型
     * @return true: 匹配; false: 不匹配
     */
    bool matches(
        StreamId expected_stream,
        InferenceTaskClass expected_task) const {
        return stream_id == expected_stream && task_class == expected_task;
    }
};

/**
 * @brief 结果收集追加状态
 */
enum class ResultCollectionAppendStatus : std::uint8_t {
    Added = 0,           // 已成功添加
    RejectedInvalid,     // 无效数据被拒绝
    RejectedDuplicate,   // 重复数据被拒绝
    RejectedFull,       // 容量已满被拒绝
};

/**
 * @brief 推理结果收集器
 *
 * 收集并管理多路流的推理结果，支持按流/任务类型或模型槽位查找。
 */
class InferenceResultCollection {
public:
    /**
     * @brief 追加推理结果
     * @param stream_id 流标识
     * @param task_class 任务类型
     * @param model_slot 模型槽位
     * @param model_handle 模型句柄
     * @param model_generation 模型代次
     * @param detections 检测结果
     * @return 追加状态
     */
    ResultCollectionAppendStatus append(
        StreamId stream_id,
        InferenceTaskClass task_class,
        std::uint16_t model_slot,
        const ModelHandle& model_handle,
        std::uint32_t model_generation,
        const detect_result_group_t& detections);

    /**
     * @brief 按流和任务类型查找结果
     * @param stream_id 流标识
     * @param task_class 任务类型
     * @return 匹配的结果，未找到返回 nullptr
     */
    const CollectedInferenceResult* find(
        StreamId stream_id,
        InferenceTaskClass task_class) const;

    /**
     * @brief 按流和模型槽位查找结果
     * @param stream_id 流标识
     * @param model_slot 模型槽位
     * @return 匹配的结果，未找到返回 nullptr
     */
    const CollectedInferenceResult* findModelSlot(
        StreamId stream_id,
        std::uint16_t model_slot) const;

    const CollectedInferenceResult* begin() const {  // 起始迭代器
        return items_.data();
    }

    const CollectedInferenceResult* end() const {  // 结束迭代器
        return items_.data() + count_;
    }

    std::size_t size() const { return count_; }  // 当前结果数量
    constexpr std::size_t capacity() const {  // 最大容量
        return kMaxCollectedInferenceResults;
    }
    bool empty() const { return count_ == 0; }  // 是否为空
    bool full() const { return count_ == items_.size(); }  // 是否已满
    void clear();  // 清空所有结果

private:
    std::array<CollectedInferenceResult,
               kMaxCollectedInferenceResults> items_{};  // 结果数组
    std::size_t count_ = 0;  // 当前有效结果数量
};

/**
 * @brief 获取追加状态的字符串名称
 * @param status 追加状态
 * @return 状态名称字符串
 */
const char* resultCollectionAppendStatusName(
    ResultCollectionAppendStatus status);

}  // namespace pipeline
