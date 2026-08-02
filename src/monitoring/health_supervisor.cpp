/**
 * @file health_supervisor.cpp
 * @brief 统一健康监控系统实现
 */

#include "monitoring/health_supervisor.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <sstream>

namespace monitoring {

namespace {

std::string formatRate(double value) {
    std::ostringstream oss;
    oss.setf(std::ios::fixed);
    oss.precision(1);
    oss << value;
    return oss.str();
}

}  // namespace

std::string HealthReport::toString() const {
    std::ostringstream oss;

    oss << "=== Health Report ===" << std::endl;
    oss << "Timestamp: " << timestamp_ms << std::endl;
    oss << "Overall: ";
    switch (overall.level) {
        case HealthLevel::Healthy: oss << "HEALTHY"; break;
        case HealthLevel::Warning: oss << "WARNING"; break;
        case HealthLevel::Critical: oss << "CRITICAL"; break;
        default: oss << "UNKNOWN"; break;
    }
    if (!overall.message.empty()) {
        oss << " - " << overall.message;
    }
    oss << std::endl;

    oss << "--- System ---" << std::endl;
    oss << "NPU: " << system.npu_temperature << "°C (level=" << system.thermal_level
        << ", throttle=" << system.throttle_factor << ")" << std::endl;
    oss << "Memory: " << system.memory_usage_percent << "% ("
        << (system.memory_used_bytes / 1024 / 1024) << "MB used)" << std::endl;
    oss << "CPU: " << system.cpu_usage_percent << "%" << std::endl;

    oss << "--- Inference ---" << std::endl;
    oss << "FPS: " << inference.inference_fps << std::endl;
    oss << "Latency: avg=" << inference.average_latency_ms << "ms, max=" << inference.max_latency_ms << "ms" << std::endl;
    oss << "Success rate: " << (inference.success_rate * 100) << "%" << std::endl;

    oss << "--- Streams ---" << std::endl;
    const char* stream_names[] = {"Camera1", "Camera2", "Camera3", "Camera4", "Camera5", "IMX415"};
    for (std::size_t i = 0; i < 6; ++i) {
        const auto& s = streams[i];
        if (s.stream_id == pipeline::StreamId::Invalid && !s.active) continue;

        oss << stream_names[i] << ": "
            << "fps=" << s.fps << ", infer_fps=" << s.inference_fps
            << ", queue=" << s.queue_depth << "/" << s.queue_limit
            << ", dropped=" << s.dropped_frames
            << ", person=" << s.person_inferences
            << ", ppe=" << s.ppe_inferences
            << std::endl;
    }

    if (!overall.warnings.empty()) {
        oss << "--- Warnings ---" << std::endl;
        for (const auto& w : overall.warnings) {
            oss << "  " << w << std::endl;
        }
    }

    if (!overall.criticals.empty()) {
        oss << "--- Critical Issues ---" << std::endl;
        for (const auto& c : overall.criticals) {
            oss << "  " << c << std::endl;
        }
    }

    return oss.str();
}

HealthStatus HealthSupervisor::evaluateHealth() {
    HealthStatus status;

    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    status.timestamp_ms = now_ms;

    // 检查 NPU 温度
    if (system_metrics_.npu_temperature >= thresholds_.npu_temp_critical) {
        status.criticals.push_back("NPU temperature critical: " +
            std::to_string(static_cast<int>(system_metrics_.npu_temperature)) + "°C");
    } else if (system_metrics_.npu_temperature >= thresholds_.npu_temp_warning) {
        status.warnings.push_back("NPU temperature elevated: " +
            std::to_string(static_cast<int>(system_metrics_.npu_temperature)) + "°C");
    }

    // 检查内存
    if (system_metrics_.memory_usage_percent >= thresholds_.memory_critical) {
        status.criticals.push_back("Memory usage critical: " +
            std::to_string(static_cast<int>(system_metrics_.memory_usage_percent)) + "%");
    } else if (system_metrics_.memory_usage_percent >= thresholds_.memory_warning) {
        status.warnings.push_back("Memory usage high: " +
            std::to_string(static_cast<int>(system_metrics_.memory_usage_percent)) + "%");
    }

    // 检查推理延迟
    if (inference_metrics_.average_latency_ms >= thresholds_.latency_critical_ms) {
        status.criticals.push_back("Inference latency critical: " +
            std::to_string(static_cast<int>(inference_metrics_.average_latency_ms)) + "ms");
    } else if (inference_metrics_.average_latency_ms >= thresholds_.latency_warning_ms) {
        status.warnings.push_back("Inference latency elevated: " +
            std::to_string(static_cast<int>(inference_metrics_.average_latency_ms)) + "ms");
    }

    // 检查成功率；只有接入真实 NPU worker 计数后才解释该值。
    if (inference_metrics_.metrics_available &&
        inference_metrics_.total_inferences > 0 &&
        inference_metrics_.success_rate < thresholds_.success_rate_critical) {
        status.criticals.push_back("Inference success rate critical: " +
            std::to_string(static_cast<int>(inference_metrics_.success_rate * 100)) + "%");
    } else if (inference_metrics_.metrics_available &&
               inference_metrics_.total_inferences > 0 &&
               inference_metrics_.success_rate < thresholds_.success_rate_warning) {
        status.warnings.push_back("Inference success rate low: " +
            std::to_string(static_cast<int>(inference_metrics_.success_rate * 100)) + "%");
    }

    // 检查各路队列
    for (std::size_t i = 0; i < 6; ++i) {
        const auto& s = streams_[i];
        if (s.stream_id == pipeline::StreamId::Invalid) continue;

        if (s.queue_limit > 0) {
            const float queue_ratio = static_cast<float>(s.queue_depth) / s.queue_limit;
            if (queue_ratio >= thresholds_.queue_depth_critical) {
                status.criticals.push_back("Stream " + std::to_string(i + 1) +
                    " queue critical: " + std::to_string(s.queue_depth) + "/" +
                    std::to_string(s.queue_limit));
            } else if (queue_ratio >= thresholds_.queue_depth_warning) {
                status.warnings.push_back("Stream " + std::to_string(i + 1) +
                    " queue high: " + std::to_string(s.queue_depth) + "/" +
                    std::to_string(s.queue_limit));
            }
        }

        const double drop_rate =
            updateStreamDropRate(i, s.dropped_frames, now_ms);
        if (drop_rate >= thresholds_.stream_drop_rate_critical_fps) {
            status.criticals.push_back("Stream " + std::to_string(i + 1) +
                " frame drop rate critical: " + formatRate(drop_rate) +
                " fps (total=" + std::to_string(s.dropped_frames) + ")");
        } else if (drop_rate >= thresholds_.stream_drop_rate_warning_fps) {
            status.warnings.push_back("Stream " + std::to_string(i + 1) +
                " frame drop rate high: " + formatRate(drop_rate) +
                " fps (total=" + std::to_string(s.dropped_frames) + ")");
        }

        if (s.active) {
            if (s.person_inferences == 0) {
                status.warnings.push_back("Stream " + std::to_string(i + 1) +
                    " has no Person NPU completions");
            }
            if (s.ppe_inferences == 0) {
                status.warnings.push_back("Stream " + std::to_string(i + 1) +
                    " has no PPE NPU completions");
            }
        }
    }

    // 确定整体健康等级
    if (!status.criticals.empty()) {
        status.level = HealthLevel::Critical;
        status.message = std::to_string(status.criticals.size()) + " critical issues";
    } else if (!status.warnings.empty()) {
        status.level = HealthLevel::Warning;
        status.message = std::to_string(status.warnings.size()) + " warnings";
    } else {
        status.level = HealthLevel::Healthy;
        status.message = "All systems normal";
    }

    return status;
}

double HealthSupervisor::updateStreamDropRate(std::size_t index,
                                              std::uint64_t dropped_frames,
                                              std::int64_t now_ms) {
    if (index >= stream_drop_rate_states_.size()) return 0.0;
    auto& state = stream_drop_rate_states_[index];
    if (!state.initialized || dropped_frames < state.dropped_frames) {
        state.dropped_frames = dropped_frames;
        state.timestamp_ms = now_ms;
        state.initialized = true;
        return 0.0;
    }

    const std::int64_t elapsed_ms = now_ms - state.timestamp_ms;
    if (elapsed_ms < std::max<std::int64_t>(
            1, thresholds_.stream_drop_rate_min_window_ms)) {
        return 0.0;
    }

    const std::uint64_t delta = dropped_frames - state.dropped_frames;
    state.dropped_frames = dropped_frames;
    state.timestamp_ms = now_ms;
    return 1000.0 * static_cast<double>(delta) /
           static_cast<double>(elapsed_ms);
}

void HealthSupervisor::emitAlert(HealthLevel level, const std::string& message) {
    std::function<void(HealthLevel, const std::string&)> callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        // 恢复健康后重置告警状态，使后续的新异常能够再次上报。
        if (level == HealthLevel::Healthy) {
            last_alert_level_ = HealthLevel::Healthy;
            return;
        }

        const bool first_alert = last_alert_level_ == HealthLevel::Unknown;
        if (!first_alert && level <= last_alert_level_) {
            return;
        }

        last_alert_level_ = level;
        callback = alert_callback_;
    }

    // 回调可能访问其他模块，不能在持有内部互斥锁时调用。
    if (callback) {
        callback(level, message);
    }
}

HealthReport HealthSupervisor::check() {
    HealthReport report;

    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    {
        std::lock_guard<std::mutex> lock(mutex_);
        report.overall = evaluateHealth();
        report.system = system_metrics_;
        report.inference = inference_metrics_;
        report.streams = streams_;
        report.timestamp_ms = now_ms;
        last_report_ = report;
    }

    if (report.overall.isHealthy()) {
        emitAlert(HealthLevel::Healthy, {});
    } else {
        emitAlert(report.overall.level, report.overall.message);
    }

    return report;
}

} // namespace monitoring
