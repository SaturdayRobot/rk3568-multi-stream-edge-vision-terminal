/**
 * @file result_store.h
 * @brief 推理结果存储
 *
 * 管理推理结果的存储和查询，支持同流同类结果覆盖和模型代次验证。
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <string_view>

#include "inference/postprocess/postprocess.h"
#include "inference/scheduling/inference_job.h"

namespace pipeline {

inline constexpr std::size_t kResultStoreCapacity = 64;  // 结果存储容量

/**
 * @brief 推理结果记录
 *
 * 存储一条完整的推理结果，包含元数据和检测结果。
 */
struct InferenceResultRecord {
    StreamId stream_id = StreamId::Invalid;         // 流标识
    InferenceTaskClass task_class = InferenceTaskClass::Invalid;  // 任务类型
    ModelHandle model_handle;                        // 模型句柄
    ModelRegistry::EntryPtr model_entry;             // 模型条目（快照）
    std::uint32_t model_generation = 0;             // 模型代次
    std::uint64_t frame_id = 0;                     // 帧序号
    std::int64_t capture_mono_ns = 0;               // 采集时刻
    std::int64_t completed_mono_ns = 0;             // 完成时刻
    detect_result_group_t detections{};             // 检测结果

    std::string_view modelId() const {  // 获取模型ID
        return model_entry ? std::string_view(
                                 model_entry->registration.model_id)
                           : std::string_view{};
    }

    std::string_view modelVersion() const {  // 获取模型版本
        return model_entry ? std::string_view(
                                 model_entry->registration.version)
                           : std::string_view{};
    }
};

/**
 * @brief 结果发布状态枚举
 */
enum class ResultPublishStatus : std::uint8_t {
    Published = 0,      // 成功发布
    ReplacedLatest,     // 替换同流同类最新结果
    RejectedInvalid,    // 拒绝：参数无效
    RejectedStale,      // 拒绝：帧过时
    RejectedExpired,    // 拒绝：已过期
};

/**
 * @brief 结果存储统计
 */
struct ResultStoreStats {
    std::uint64_t published = 0;           // 成功发布数
    std::uint64_t replacements = 0;        // 替换数
    std::uint64_t invalid_rejections = 0;  // 无效拒绝数
    std::uint64_t stale_rejections = 0;    // 过时拒绝数
    std::uint64_t expired_rejections = 0;  // 过期拒绝数
    std::uint64_t evictions = 0;           // 驱逐数
    std::size_t current = 0;               // 当前存储数
    std::size_t capacity = kResultStoreCapacity;  // 容量
};

/**
 * @brief 推理结果存储
 *
 * 核心职责：
 * - 存储最新帧的推理结果
 * - 支持同流同类结果覆盖
 * - 模型代次验证
 * - 发布序列追踪（FIFO）
 */
class ResultStore {
public:
    ResultStore() = default;
    ResultStore(const ResultStore&) = delete;  // 禁用拷贝
    ResultStore& operator=(const ResultStore&) = delete;

    // 发布推理结果
    ResultPublishStatus publish(
        const InferenceJob& job,
        const detect_result_group_t& detections,
        std::int64_t completed_mono_ns);

    // 获取最新结果
    std::optional<InferenceResultRecord> latest(
        StreamId stream_id,
        InferenceTaskClass task_class,
        const ModelHandle& model_handle,
        std::uint32_t model_generation) const;

    // 清空指定流的结果
    std::size_t clearStream(StreamId stream_id);
    // 清空指定模型的结果
    std::size_t clearModel(
        const ModelHandle& model_handle,
        std::uint32_t model_generation);
    // 清空所有结果
    void clear();

    std::size_t size() const;  // 获取当前存储数
    constexpr std::size_t capacity() const { return kResultStoreCapacity; }  // 获取容量
    ResultStoreStats statsSnapshot() const;  // 获取统计快照

private:
    // 存储槽位
    struct Slot {
        bool used = false;                    // 是否已使用
        std::uint64_t publish_sequence = 0;   // 发布序列号
        InferenceResultRecord record;         // 结果记录
    };

    static bool sameFlow(  // 判断是否同流
        const Slot& slot,
        const InferenceJob& job);
    static bool validPublishIdentity(  // 校验发布身份
        const InferenceJob& job,
        const ModelRegistry::EntryPtr& entry,
        const detect_result_group_t& detections,
        std::int64_t completed_mono_ns);
    std::uint64_t nextSequenceLocked();  // 获取下一个序列号

    mutable std::shared_mutex mutex_;  // 读写锁
    std::array<Slot, kResultStoreCapacity> slots_{};  // 存储槽位数组
    std::uint64_t next_publish_sequence_ = 1;  // 下一个发布序列号
    ResultStoreStats stats_{};  // 统计信息
};

const char* resultPublishStatusName(ResultPublishStatus status);  // 获取状态名称

}  // namespace pipeline
