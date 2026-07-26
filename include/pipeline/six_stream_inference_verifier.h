#pragma once

/**
 * @file six_stream_inference_verifier.h
 * @brief 六路独立推理统计验证器
 *
 * 独立跟踪并验证六路（Camer1~5 + IMX415）的 Person 和 PPE 推理计数，
 * 确保计数单调递增、无异常跳变、比例合理。
 */

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>

#include "pipeline/stream_identity.h"

namespace pipeline {

/**
 * @struct StreamInferenceCounters
 * @brief 单路推理计数（Person + PPE）
 */
struct StreamInferenceCounters {
    std::atomic<uint64_t> person_success{0};   // Person 推理成功次数
    std::atomic<uint64_t> person_failed{0};     // Person 推理失败次数
    std::atomic<uint64_t> ppe_success{0};       // PPE 推理成功次数
    std::atomic<uint64_t> ppe_failed{0};        // PPE 推理失败次数
    std::atomic<uint64_t> last_update_ms{0};    // 最后更新时间（毫秒）

    uint64_t personTotal() const { return person_success.load() + person_failed.load(); }
    uint64_t ppeTotal() const { return ppe_success.load() + ppe_failed.load(); }
    double personSuccessRate() const {
        const auto total = personTotal();
        return total > 0 ? static_cast<double>(person_success.load()) / total : 0.0;
    }
    double ppeSuccessRate() const {
        const auto total = ppeTotal();
        return total > 0 ? static_cast<double>(ppe_success.load()) / total : 0.0;
    }
};

/**
 * @struct VerificationResult
 * @brief 验证结果
 */
struct VerificationResult {
    bool healthy = true;                          // 整体健康状态
    std::string message;                           // 诊断信息
    std::string details;                           // 详细描述
};

/**
 * @class SixStreamInferenceVerifier
 * @brief 六路独立推理统计验证器
 *
 * 使用方法：
 * 1. 在推理完成回调中调用 recordPersonResult() / recordPpeResult()
 * 2. 定期调用 verify() 获取健康状态
 * 3. 调用 getStreamCounters() 获取各路统计
 */
class SixStreamInferenceVerifier {
public:
    static constexpr std::size_t kStreamCount = 6;  // Camera1~5 + IMX415

    SixStreamInferenceVerifier() = default;

    /**
     * @brief 记录 Person 推理结果
     * @param stream_id 流 ID
     * @param success 是否成功
     */
    void recordPersonResult(StreamId stream_id, bool success) {
        const auto idx = streamIndex(stream_id);
        if (!idx || *idx >= kStreamCount) return;
        auto& counters = counters_[*idx];
        if (success) {
            counters.person_success.fetch_add(1, std::memory_order_relaxed);
        } else {
            counters.person_failed.fetch_add(1, std::memory_order_relaxed);
        }
        updateTimestamp(counters);
    }

    /**
     * @brief 记录 PPE 推理结果
     * @param stream_id 流 ID
     * @param success 是否成功
     */
    void recordPpeResult(StreamId stream_id, bool success) {
        const auto idx = streamIndex(stream_id);
        if (!idx || *idx >= kStreamCount) return;
        auto& counters = counters_[*idx];
        if (success) {
            counters.ppe_success.fetch_add(1, std::memory_order_relaxed);
        } else {
            counters.ppe_failed.fetch_add(1, std::memory_order_relaxed);
        }
        updateTimestamp(counters);
    }

    /**
     * @brief 获取指定流的计数引用
     * @param stream_id 流 ID
     * @return 计数引用，若无效则返回 nullptr
     */
    const StreamInferenceCounters* getStreamCounters(StreamId stream_id) const {
        const auto idx = streamIndex(stream_id);
        if (!idx || *idx >= kStreamCount) return nullptr;
        return &counters_[*idx];
    }

    /**
     * @brief 获取所有流的计数引用
     */
    const std::array<StreamInferenceCounters, kStreamCount>& allCounters() const {
        return counters_;
    }

    /**
     * @brief 获取指定流的统计摘要
     * @param stream_id 流 ID
     * @return 格式化的统计字符串
     */
    std::string streamSummary(StreamId stream_id) const {
        const auto counters = getStreamCounters(stream_id);
        if (!counters) return "Invalid stream_id";

        std::ostringstream oss;
        oss << "Person: success=" << counters->person_success.load()
            << " failed=" << counters->person_failed.load()
            << " rate=" << static_cast<int>(counters->personSuccessRate() * 100) << "%"
            << " | PPE: success=" << counters->ppe_success.load()
            << " failed=" << counters->ppe_failed.load()
            << " rate=" << static_cast<int>(counters->ppeSuccessRate() * 100) << "%";
        return oss.str();
    }

    /**
     * @brief 执行健康验证
     * @return 验证结果
     */
    VerificationResult verify() const;

    /**
     * @brief 获取整体统计
     * @return 格式化的统计报告
     */
    std::string report() const;

    /**
     * @brief 重置所有统计
     */
    void reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& c : counters_) {
            c.person_success.store(0, std::memory_order_relaxed);
            c.person_failed.store(0, std::memory_order_relaxed);
            c.ppe_success.store(0, std::memory_order_relaxed);
            c.ppe_failed.store(0, std::memory_order_relaxed);
            c.last_update_ms.store(0, std::memory_order_relaxed);
        }
    }

private:
    void updateTimestamp(StreamInferenceCounters& counters) {
        const auto now_ms = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        counters.last_update_ms.store(now_ms, std::memory_order_relaxed);
    }

    static std::string streamName(StreamId stream_id) {
        switch (stream_id) {
            case StreamId::Camera1: return "Camera1";
            case StreamId::Camera2: return "Camera2";
            case StreamId::Camera3: return "Camera3";
            case StreamId::Camera4: return "Camera4";
            case StreamId::Camera5: return "Camera5";
            case StreamId::Imx415: return "IMX415";
            default: return "Unknown";
        }
    }

    mutable std::mutex mutex_;
    std::array<StreamInferenceCounters, kStreamCount> counters_{};
};

} // namespace pipeline
