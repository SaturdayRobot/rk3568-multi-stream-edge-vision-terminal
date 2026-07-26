/**
 * @file six_stream_inference_verifier.cpp
 * @brief 六路独立推理统计验证器实现
 */

#include "pipeline/six_stream_inference_verifier.h"

#include <sstream>
#include <chrono>

namespace pipeline {

VerificationResult SixStreamInferenceVerifier::verify() const {
    VerificationResult result;
    std::ostringstream details;

    const auto now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());

    bool all_healthy = true;
    uint32_t inactive_count = 0;
    uint32_t low_success_rate = 0;

    for (std::size_t i = 0; i < kStreamCount; ++i) {
        const auto& counters = counters_[i];
        const auto last_update = counters.last_update_ms.load(std::memory_order_relaxed);
        const auto person_total = counters.personTotal();
        const auto ppe_total = counters.ppeTotal();

        // 检查流是否活跃（30秒内有更新）
        const bool is_active = (last_update > 0) &&
            (now_ms - last_update < 30000);
        if (!is_active) {
            inactive_count++;
        }

        // 检查成功率
        const double person_rate = counters.personSuccessRate();
        const double ppe_rate = counters.ppeSuccessRate();

        // Person 成功率低于 50% 视为异常（除非从未运行）
        if (person_total > 100 && person_rate < 0.5) {
            low_success_rate++;
            all_healthy = false;
            details << streamName(static_cast<StreamId>(i + 1))
                    << " Person rate=" << static_cast<int>(person_rate * 100) << "% ";
        }

        // PPE 成功率低于 30% 视为异常（允许 PPE 更容易失败，因为依赖 Person 检测）
        if (ppe_total > 100 && ppe_rate < 0.3) {
            // PPE 允许更低阈值，但记录
            details << streamName(static_cast<StreamId>(i + 1))
                    << " PPE rate=" << static_cast<int>(ppe_rate * 100) << "% ";
        }

        // 检查计数一致性：同一帧应该 Person 和 PPE 推理数相近
        if (person_total > 0 && ppe_total > 0) {
            const int64_t diff = static_cast<int64_t>(person_total) -
                                 static_cast<int64_t>(ppe_total);
            // 允许 20% 的差异
            if (std::abs(diff) > person_total * 0.2) {
                details << streamName(static_cast<StreamId>(i + 1))
                       << " Person/PPE count mismatch diff=" << diff << " ";
            }
        }
    }

    // 全部流不活跃视为严重问题
    if (inactive_count == kStreamCount) {
        all_healthy = false;
        result.message = "All streams inactive for >30s";
    } else if (inactive_count > kStreamCount / 2) {
        result.message = std::to_string(inactive_count) + "/" +
                        std::to_string(kStreamCount) + " streams inactive";
        all_healthy = false;
    }

    result.healthy = all_healthy;
    if (!result.message.empty()) {
        result.details = details.str();
    } else if (low_success_rate > 0) {
        result.message = std::to_string(low_success_rate) + " streams with low success rate";
    } else if (inactive_count > 0) {
        result.message = std::to_string(inactive_count) + " streams inactive";
    } else {
        result.message = "All streams healthy";
    }

    return result;
}

std::string SixStreamInferenceVerifier::report() const {
    std::ostringstream oss;
    oss << "=== Six Stream Inference Verifier ===\n";

    uint64_t total_person_success = 0;
    uint64_t total_person_failed = 0;
    uint64_t total_ppe_success = 0;
    uint64_t total_ppe_failed = 0;

    const StreamId stream_ids[kStreamCount] = {
        StreamId::Camera1, StreamId::Camera2, StreamId::Camera3,
        StreamId::Camera4, StreamId::Camera5, StreamId::Imx415
    };

    for (std::size_t i = 0; i < kStreamCount; ++i) {
        const auto& counters = counters_[i];
        const auto name = streamName(stream_ids[i]);

        total_person_success += counters.person_success.load();
        total_person_failed += counters.person_failed.load();
        total_ppe_success += counters.ppe_success.load();
        total_ppe_failed += counters.ppe_failed.load();

        oss << name << ": "
            << "Person(success=" << counters.person_success.load()
            << ", failed=" << counters.person_failed.load()
            << ", rate=" << static_cast<int>(counters.personSuccessRate() * 100) << "%)"
            << " | PPE(success=" << counters.ppe_success.load()
            << ", failed=" << counters.ppe_failed.load()
            << ", rate=" << static_cast<int>(counters.ppeSuccessRate() * 100) << "%)\n";
    }

    oss << "---------------------------------\n";
    oss << "Total: Person=" << (total_person_success + total_person_failed)
        << "(s=" << total_person_success << ", f=" << total_person_failed << ")"
        << " | PPE=" << (total_ppe_success + total_ppe_failed)
        << "(s=" << total_ppe_success << ", f=" << total_ppe_failed << ")\n";

    const auto health = verify();
    oss << "Health: " << (health.healthy ? "OK" : "WARNING")
        << " - " << health.message;
    if (!health.details.empty()) {
        oss << "\nDetails: " << health.details;
    }

    return oss.str();
}

} // namespace pipeline
