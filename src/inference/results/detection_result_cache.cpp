/**
 * @file detection_result_cache.cpp
 * @brief 检测结果缓存实现
 *
 * 负责管理单个帧的检测结果缓存，支持：
 * - 多模型槽位的结果聚合（Person/PPE/Specific 模型各自独立缓存）
 * - 模型代次验证：拒绝过期模型的检测结果
 * - 检测结果稳定化：通过 DetectionStabilizer 对结果进行时序滤波
 * - 槽位失效：当模型身份推进时清空所有缓存的检测负载
 */

#include "inference/results/detection_result_cache.h"

#include "inference/postprocess/detection_stabilizer.h"  // 检测结果稳定器（时序滤波）

namespace pipeline {

// ============================================================================
// DetectionResultCache::update: 更新检测结果缓存
// @param expected_stream 期望的流 ID（校验输入合法性）
// @param result 新检测结果
// @param capture_mono_ns 采集时间戳（单调时钟，纳秒）
// @return 更新状态：成功/拒绝（无效/过期代次/过期身份）
//
// 更新逻辑：
// 1. 校验输入参数合法性（流ID、模型槽位、代次等）
// 2. 检查模型身份是否推进（句柄或代次变化）
// 3. 如果身份推进，清空所有缓存（避免旧模型结果残留）
// 4. 应用检测结果稳定化
// 5. 更新缓存数据
// ============================================================================
DetectionCacheUpdateStatus DetectionResultCache::update(
    StreamId expected_stream,                     // 期望的流 ID
    const CollectedInferenceResult& result,       // 新的检测结果
    std::int64_t capture_mono_ns) {              // 采集时间戳（单调时钟）
    // ---- 1. 输入合法性校验 ----
    // 检查流 ID、模型槽位、模型句柄、代次等关键字段
    if (!isValidStreamId(expected_stream) ||              // 流 ID 有效性
        result.stream_id != expected_stream ||              // 流 ID 匹配
        result.model_slot == kNoInferenceModelSlot ||     // 模型槽位有效
        result.model_slot >= detections_.size() ||         // 模型槽位范围
        !result.model_handle ||                           // 模型句柄存在
        !result.model_entry ||                             // 模型条目存在
        result.model_generation == 0 ||                    // 代次非零
        result.model_entry->generation != result.model_generation ||  // 代次匹配
        result.model_entry->registration_order == 0 ||      // 注册顺序有效
        result.detections.count < 0 ||                    // 检测数量有效
        result.detections.count > OBJ_NUMB_MAX_SIZE ||   // 检测数量范围
        capture_mono_ns <= 0) {                          // 时间戳有效
        return DetectionCacheUpdateStatus::RejectedInvalid;  // 拒绝：无效输入
    }

    const std::size_t slot = result.model_slot;  // 模型槽位索引
    // ---- 2. 检查模型身份是否推进 ----
    const bool same_identity =
        model_handles_[slot] == result.model_handle &&  // 句柄相同
        generations_[slot] == result.model_generation;    // 代次相同
    if (model_handles_[slot] && !same_identity) {       // 句柄存在但身份不同
        const auto previous = model_handles_[slot].entry();  // 获取旧的模型条目
        if (previous) {
            // 检查是否为同模型的新代次
            const bool same_model_id =
                previous->registration.model_id ==
                result.model_entry->registration.model_id;
            if (same_model_id &&
                result.model_generation <= generations_[slot]) {
                // 同模型但代次更旧，拒绝
                return DetectionCacheUpdateStatus::RejectedStaleGeneration;
            }
            if (!same_model_id &&
                result.model_entry->registration_order <=
                    previous->registration_order) {
                // 不同模型但注册顺序更旧，拒绝
                return DetectionCacheUpdateStatus::RejectedStaleIdentity;
            }
        }

        // 模型身份推进时使所有旧检测负载失效，但保留每槽身份和 generation
        // 高水位。这样另一模型的迟到旧结果无法把缓存降回旧代。
        clearPayloads();  // 清空所有缓存的检测负载
    }

    // ---- 3. 应用检测结果稳定化 ----
    detect_result_group_t stabilized = result.detections;  // 复制原始结果
    if (same_identity && payload_present_[slot]) {        // 同一模型且有旧结果
        // 调用 DetectionStabilizer 对结果进行时序滤波
        // 作用：减少检测框抖动，使结果更平滑
        stabilizeDetections(detections_[slot], stabilized);
    }

    // ---- 4. 更新缓存数据 ----
    detections_[slot] = stabilized;          // 存储稳定化后的检测结果
    timestamps_[slot] = capture_mono_ns;      // 记录采集时间戳
    model_handles_[slot] = result.model_handle;  // 保存模型句柄
    generations_[slot] = result.model_generation;  // 保存模型代次
    payload_present_[slot] = true;             // 标记该槽位有有效数据
    valid_ = true;                           // 标记缓存整体有效
    return DetectionCacheUpdateStatus::Applied;  // 返回：已应用
}

// ============================================================================
// DetectionResultCache::clear: 清空所有缓存数据
// 包括检测结果、时间戳、模型句柄和代次
// ============================================================================
void DetectionResultCache::clear() {
    clearPayloads();                           // 清空检测结果和时间戳
    model_handles_.fill({});                  // 清空模型句柄数组
    generations_.fill(0);                     // 重置模型代次数组
}

// ============================================================================
// DetectionResultCache::clearPayloads: 清空检测结果负载
// 仅清空检测结果和时间戳，保留模型句柄和代次信息
// ============================================================================
void DetectionResultCache::clearPayloads() {
    detections_.fill({});                      // 重置所有检测结果
    timestamps_.fill(0);                       // 重置所有时间戳
    payload_present_.fill(false);              // 标记所有槽位无数据
    valid_ = false;                           // 标记缓存整体无效
}

// ============================================================================
// DetectionResultCache::hasPayload: 检查指定槽位是否有有效数据
// @param slot 模型槽位索引
// @return true=有有效数据, false=无数据或索引越界
// ============================================================================
bool DetectionResultCache::hasPayload(std::size_t slot) const {
    return slot < payload_present_.size() && payload_present_[slot];
}

// ============================================================================
// DetectionResultCache::generation: 获取指定槽位的模型代次
// @param slot 模型槽位索引
// @return 模型代次，索引越界返回 0
// ============================================================================
std::uint32_t DetectionResultCache::generation(std::size_t slot) const {
    return slot < generations_.size() ? generations_[slot] : 0;
}

// ============================================================================
// detectionCacheUpdateStatusName: 获取更新状态的字符串表示
// @param status 更新状态枚举值
// @return 状态名称字符串
// ============================================================================
const char* detectionCacheUpdateStatusName(
    DetectionCacheUpdateStatus status) {
    switch (status) {
        case DetectionCacheUpdateStatus::Applied:
            return "applied";              // 已应用
        case DetectionCacheUpdateStatus::RejectedInvalid:
            return "rejected_invalid";     // 拒绝：无效输入
        case DetectionCacheUpdateStatus::RejectedStaleGeneration:
            return "rejected_stale_generation";  // 拒绝：过期代次
        case DetectionCacheUpdateStatus::RejectedStaleIdentity:
            return "rejected_stale_identity";    // 拒绝：过期身份
    }
    return "unknown";                     // 未知状态
}

}  // namespace pipeline
