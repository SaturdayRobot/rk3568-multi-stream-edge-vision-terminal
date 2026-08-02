/**
 * @file detection_result_cache.h
 * @brief 推理结果缓存
 *
 * 管理推理结果的缓存，支持代次（generation）验证和多槽位存储。
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "inference/results/inference_result_collection.h"

namespace pipeline {

/**
 * @brief 缓存更新状态
 */
enum class DetectionCacheUpdateStatus : std::uint8_t {
    Applied = 0,              // 已成功应用
    RejectedInvalid,          // 无效数据被拒绝
    RejectedStaleGeneration,  // 过时代次被拒绝
    RejectedStaleIdentity,    // 流标识不匹配被拒绝
};

/**
 * @brief 推理结果缓存
 *
 * 管理多个推理模型的检测结果，按槽位（slot）索引。
 * 支持代次验证确保使用最新模型的结果。
 */
class DetectionResultCache {
public:
    /**
     * @brief 更新缓存
     * @param expected_stream 期望的流标识
     * @param result 推理结果
     * @param capture_mono_ns 采集时间戳（单调时钟，纳秒）
     * @return 更新状态
     */
    DetectionCacheUpdateStatus update(
        StreamId expected_stream,
        const CollectedInferenceResult& result,
        std::int64_t capture_mono_ns);

    void clear();       // 清空所有缓存数据
    void clearPayloads();  // 仅清空 Payload 数据，保留检测结果

    bool valid() const { return valid_; }  // 缓存是否有效
    bool hasPayload(std::size_t slot) const;      // 指定槽位是否有 Payload
    std::uint32_t generation(std::size_t slot) const;  // 获取指定槽位的代次

    // 获取所有槽位的检测结果
    const std::array<detect_result_group_t,
                     kCompatibleInferenceModelSlotCount>&
    detections() const {
        return detections_;
    }

    // 获取所有槽位的时间戳
    const std::array<std::int64_t,
                     kCompatibleInferenceModelSlotCount>&
    timestamps() const {
        return timestamps_;
    }

private:
    std::array<detect_result_group_t,
               kCompatibleInferenceModelSlotCount> detections_{};  // 检测结果数组
    std::array<std::int64_t,
               kCompatibleInferenceModelSlotCount> timestamps_{};  // 时间戳数组
    std::array<ModelHandle,
               kCompatibleInferenceModelSlotCount> model_handles_{};  // 模型句柄数组
    std::array<std::uint32_t,
               kCompatibleInferenceModelSlotCount> generations_{};  // 代次数组
    std::array<bool,
               kCompatibleInferenceModelSlotCount> payload_present_{};  // Payload 存在标志
    bool valid_ = false;  // 缓存有效性标志
};

/**
 * @brief 获取更新状态的字符串名称
 * @param status 更新状态
 * @return 状态名称字符串
 */
const char* detectionCacheUpdateStatusName(
    DetectionCacheUpdateStatus status);

}  // namespace pipeline
