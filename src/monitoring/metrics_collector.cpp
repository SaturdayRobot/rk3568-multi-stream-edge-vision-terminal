/**
 * @file metrics_collector.cpp
 * @brief 应用指标收集与输出实现
 */

#include "monitoring/metrics_collector.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>

namespace monitoring {

namespace {

void updateLatencyStats(LatencyStats& stats, std::int64_t latency_us) {
    stats.count.fetch_add(1, std::memory_order_relaxed);
    stats.last_us.store(latency_us, std::memory_order_relaxed);

    // 原子更新 min（需要循环）
    std::int64_t current_min = stats.min_us.load(std::memory_order_relaxed);
    while (latency_us < current_min) {
        if (stats.min_us.compare_exchange_weak(current_min, latency_us,
                std::memory_order_relaxed, std::memory_order_relaxed)) {
            break;
        }
    }

    // 原子更新 max
    std::int64_t current_max = stats.max_us.load(std::memory_order_relaxed);
    while (latency_us > current_max) {
        if (stats.max_us.compare_exchange_weak(current_max, latency_us,
                std::memory_order_relaxed, std::memory_order_relaxed)) {
            break;
        }
    }

    stats.total_us.fetch_add(latency_us, std::memory_order_relaxed);
}

}  // anonymous namespace

MetricsCollector::MetricsCollector() {
    // 初始化流状态
    const char* stream_names[] = {"Camera1", "Camera2", "Camera3", "Camera4", "Camera5", "IMX415"};
    for (std::size_t i = 0; i < kStreamCount; ++i) {
        streams_[i].status = stream_names[i];
    }
}

MetricsCollector::~MetricsCollector() {
    flush();
}

void MetricsCollector::recordPersonInference(
    std::size_t stream_index,
    bool success,
    std::int64_t latency_us,
    std::int64_t /*capture_mono_ns*/,
    std::int64_t /*inference_done_ns*/) {

    if (stream_index >= kStreamCount) return;

    streams_[stream_index].person_count.fetch_add(1, std::memory_order_relaxed);
    if (success) {
        streams_[stream_index].person_success.fetch_add(1, std::memory_order_relaxed);
    }
    streams_[stream_index].person_last_latency_us.store(latency_us, std::memory_order_relaxed);

    // 记录到全局统计
    updateLatencyStats(inference_timing_.coco_latency, latency_us);
}

void MetricsCollector::recordPpeInference(
    std::size_t stream_index,
    bool success,
    std::int64_t latency_us,
    std::int64_t /*capture_mono_ns*/,
    std::int64_t /*inference_done_ns*/) {

    if (stream_index >= kStreamCount) return;

    streams_[stream_index].ppe_count.fetch_add(1, std::memory_order_relaxed);
    if (success) {
        streams_[stream_index].ppe_success.fetch_add(1, std::memory_order_relaxed);
    }
    streams_[stream_index].ppe_last_latency_us.store(latency_us, std::memory_order_relaxed);

    // 记录到全局统计
    updateLatencyStats(inference_timing_.ppe_latency, latency_us);
}

void MetricsCollector::recordCocoTiming(std::int64_t infer_us) {
    updateLatencyStats(inference_timing_.coco_latency, infer_us);
}

void MetricsCollector::recordPpeTiming(std::int64_t infer_us) {
    updateLatencyStats(inference_timing_.ppe_latency, infer_us);
}

void MetricsCollector::recordFireTiming(std::int64_t infer_us) {
    updateLatencyStats(inference_timing_.fire_latency, infer_us);
}

void MetricsCollector::recordDecodeLatency(std::int64_t latency_us) {
    updateLatencyStats(inference_timing_.decode_latency, latency_us);
}

void MetricsCollector::recordPreprocessLatency(std::int64_t latency_us) {
    updateLatencyStats(inference_timing_.preprocess_latency, latency_us);
}

void MetricsCollector::recordTotalLatency(std::int64_t latency_us) {
    updateLatencyStats(inference_timing_.total_latency, latency_us);
}

void MetricsCollector::updatePipelineLatency(
    std::int64_t source_enc_us,
    std::int64_t net_dec_us,
    std::int64_t dec_to_select_us,
    std::int64_t capture_to_select_us,
    std::int64_t select_to_render_us,
    std::int64_t total_pipeline_us) {

    if (source_enc_us > 0) updateLatencyStats(pipeline_latency_.source_enc, source_enc_us);
    if (net_dec_us > 0) updateLatencyStats(pipeline_latency_.net_dec, net_dec_us);
    if (dec_to_select_us > 0) updateLatencyStats(pipeline_latency_.dec_to_select, dec_to_select_us);
    if (capture_to_select_us > 0) updateLatencyStats(pipeline_latency_.capture_to_select, capture_to_select_us);
    if (select_to_render_us > 0) updateLatencyStats(pipeline_latency_.select_to_render, select_to_render_us);
    if (total_pipeline_us > 0) updateLatencyStats(pipeline_latency_.total_pipeline, total_pipeline_us);
}

void MetricsCollector::updateHealthSummary(
    std::uint8_t level,
    const std::string& message,
    const std::vector<std::string>& warnings,
    const std::vector<std::string>& criticals) {

    health_.level.store(level, std::memory_order_relaxed);
    health_.message = message;
    {
        std::lock_guard<std::mutex> lock(alerts_mutex_);
        health_.warnings = warnings;
        health_.criticals = criticals;
    }
}

void MetricsCollector::updateSchedulerStats(const SchedulerMetrics& stats) {
    scheduler_.accepted.store(stats.accepted.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
    scheduler_.replaced.store(stats.replaced.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
    scheduler_.taken.store(stats.taken.load(std::memory_order_relaxed),
                           std::memory_order_relaxed);
    scheduler_.expired.store(stats.expired.load(std::memory_order_relaxed),
                             std::memory_order_relaxed);
    scheduler_.capacity_rejects.store(stats.capacity_rejects.load(std::memory_order_relaxed),
                                       std::memory_order_relaxed);
    scheduler_.current_depth.store(stats.current_depth.load(std::memory_order_relaxed),
                                   std::memory_order_relaxed);
    scheduler_.capacity.store(stats.capacity.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
    scheduler_.utilization.store(stats.utilization.load(std::memory_order_relaxed),
                                 std::memory_order_relaxed);
}

void MetricsCollector::updateDecoderStats(const DecoderMetrics& stats) {
    decoder_.queue_depth.store(stats.queue_depth.load(std::memory_order_relaxed),
                               std::memory_order_relaxed);
    decoder_.queue_limit.store(stats.queue_limit.load(std::memory_order_relaxed),
                               std::memory_order_relaxed);
    decoder_.drop_total.store(stats.drop_total.load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
    decoder_.descriptor_in_use.store(stats.descriptor_in_use.load(std::memory_order_relaxed),
                                     std::memory_order_relaxed);
    decoder_.descriptor_capacity.store(stats.descriptor_capacity.load(std::memory_order_relaxed),
                                       std::memory_order_relaxed);
    decoder_.descriptor_peak.store(stats.descriptor_peak.load(std::memory_order_relaxed),
                                   std::memory_order_relaxed);
    decoder_.descriptor_exhausted.store(stats.descriptor_exhausted.load(std::memory_order_relaxed),
                                        std::memory_order_relaxed);
    decoder_.mpp_buffer_usage.store(stats.mpp_buffer_usage.load(std::memory_order_relaxed),
                                    std::memory_order_relaxed);
}

void MetricsCollector::updateStreamStats(
    std::size_t stream_index,
    double fps,
    double inference_fps,
    std::size_t queue_depth,
    std::size_t queue_limit,
    std::size_t dropped_frames,
    const std::string& status) {

    if (stream_index >= kStreamCount) return;

    streams_[stream_index].fps.store(fps, std::memory_order_relaxed);
    streams_[stream_index].inference_fps.store(inference_fps, std::memory_order_relaxed);
    streams_[stream_index].queue_depth.store(queue_depth, std::memory_order_relaxed);
    streams_[stream_index].queue_limit.store(queue_limit, std::memory_order_relaxed);
    streams_[stream_index].dropped_frames.store(dropped_frames, std::memory_order_relaxed);
    streams_[stream_index].status = status;
}

void MetricsCollector::updateFrameStats(
    std::uint64_t frames_in,
    std::uint64_t frames_processed,
    std::uint64_t frames_dropped,
    std::uint64_t frames_sent) {

    total_frames_in_.store(frames_in, std::memory_order_relaxed);
    total_frames_processed_.store(frames_processed, std::memory_order_relaxed);
    total_frames_dropped_.store(frames_dropped, std::memory_order_relaxed);
    total_frames_sent_.store(frames_sent, std::memory_order_relaxed);
}

void MetricsCollector::addAlert(const std::string& alert) {
    std::lock_guard<std::mutex> lock(alerts_mutex_);
    alerts_.push_back(alert);
    // 限制告警数量
    if (alerts_.size() > 10) {
        alerts_.erase(alerts_.begin());
    }
}

void MetricsCollector::reset() {
    // 重置推理计时统计
    auto resetLatencyStats = [](auto& s) {
        s.count.store(0);
        s.last_us.store(0);
        s.min_us.store(INT64_MAX);
        s.max_us.store(0);
        s.total_us.store(0);
    };
    resetLatencyStats(inference_timing_.coco_latency);
    resetLatencyStats(inference_timing_.ppe_latency);
    resetLatencyStats(inference_timing_.fire_latency);
    resetLatencyStats(inference_timing_.decode_latency);
    resetLatencyStats(inference_timing_.preprocess_latency);
    resetLatencyStats(inference_timing_.total_latency);

    // 重置调度器
    scheduler_.accepted.store(0);
    scheduler_.replaced.store(0);
    scheduler_.taken.store(0);
    scheduler_.expired.store(0);
    scheduler_.capacity_rejects.store(0);
    scheduler_.current_depth.store(0);
    scheduler_.capacity.store(0);
    scheduler_.utilization.store(0.0);

    // 重置解码器
    decoder_.queue_depth.store(0);
    decoder_.queue_limit.store(0);
    decoder_.drop_total.store(0);
    decoder_.descriptor_in_use.store(0);
    decoder_.descriptor_capacity.store(0);
    decoder_.descriptor_peak.store(0);
    decoder_.descriptor_exhausted.store(0);
    decoder_.mpp_buffer_usage.store(0);

    // 重置 T0~T4 管线延迟
    resetLatencyStats(pipeline_latency_.source_enc);
    resetLatencyStats(pipeline_latency_.net_dec);
    resetLatencyStats(pipeline_latency_.dec_to_select);
    resetLatencyStats(pipeline_latency_.capture_to_select);
    resetLatencyStats(pipeline_latency_.select_to_render);
    resetLatencyStats(pipeline_latency_.total_pipeline);

    // 重置健康状态
    health_.level.store(3);
    health_.message.clear();
    {
        std::lock_guard<std::mutex> lock(alerts_mutex_);
        health_.warnings.clear();
        health_.criticals.clear();
    }

    // 重置各路流统计
    for (auto& stream : streams_) {
        stream.frames_in.store(0);
        stream.frames_processed.store(0);
        stream.frames_dropped.store(0);
        stream.frames_sent.store(0);
        stream.person_count.store(0);
        stream.ppe_count.store(0);
        stream.person_success.store(0);
        stream.ppe_success.store(0);
        stream.person_last_latency_us.store(0);
        stream.ppe_last_latency_us.store(0);
        stream.fps.store(0.0);
        stream.inference_fps.store(0.0);
        stream.queue_depth.store(0);
        stream.queue_limit.store(0);
        stream.dropped_frames.store(0);
        stream.status = "unknown";
    }

    std::lock_guard<std::mutex> lock(alerts_mutex_);
    alerts_.clear();

    total_frames_in_.store(0);
    total_frames_processed_.store(0);
    total_frames_dropped_.store(0);
    total_frames_sent_.store(0);
}

std::string MetricsCollector::buildJson() const {
    std::ostringstream oss;
    oss << "{\n";

    // 时间戳
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    oss << "  \"timestamp_ms\": " << now_ms << ",\n";

    // 延迟统计
    oss << "  \"person_avg_latency_ms\": " << std::fixed << std::setprecision(2)
        << inference_timing_.coco_latency.average_ms() << ",\n";
    oss << "  \"person_p99_latency_ms\": " << inference_timing_.coco_latency.p99_us() / 1000.0 << ",\n";
    oss << "  \"ppe_avg_latency_ms\": " << inference_timing_.ppe_latency.average_ms() << ",\n";
    oss << "  \"ppe_p99_latency_ms\": " << inference_timing_.ppe_latency.p99_us() / 1000.0 << ",\n";
    oss << "  \"decode_avg_latency_ms\": " << inference_timing_.decode_latency.average_ms() << ",\n";
    oss << "  \"preprocess_avg_latency_ms\": " << inference_timing_.preprocess_latency.average_ms() << ",\n";
    oss << "  \"total_avg_latency_ms\": " << inference_timing_.total_latency.average_ms() << ",\n";

    // 模型推理次数
    oss << "  \"person_count\": " << inference_timing_.coco_latency.count.load() << ",\n";
    oss << "  \"ppe_count\": " << inference_timing_.ppe_latency.count.load() << ",\n";

    // 推理 FPS（基于平均延迟计算）
    {
        const auto person_avg = inference_timing_.coco_latency.average_us();
        const double person_fps = person_avg > 0 ? 1000000.0 / person_avg : 0.0;
        oss << "  \"person_fps\": " << std::fixed << std::setprecision(2) << person_fps << ",\n";
    }
    {
        const auto ppe_avg = inference_timing_.ppe_latency.average_us();
        const double ppe_fps = ppe_avg > 0 ? 1000000.0 / ppe_avg : 0.0;
        oss << "  \"ppe_fps\": " << std::fixed << std::setprecision(2) << ppe_fps << ",\n";
    }

    // 成功率
    {
        std::uint64_t total_person = 0, success_person = 0;
        for (const auto& s : streams_) {
            total_person += s.person_count.load();
            success_person += s.person_success.load();
        }
        const double person_rate = total_person > 0 ? 100.0 * success_person / total_person : 100.0;
        oss << "  \"person_success_rate\": " << std::fixed << std::setprecision(1) << person_rate << ",\n";
    }
    {
        std::uint64_t total_ppe = 0, success_ppe = 0;
        for (const auto& s : streams_) {
            total_ppe += s.ppe_count.load();
            success_ppe += s.ppe_success.load();
        }
        const double ppe_rate = total_ppe > 0 ? 100.0 * success_ppe / total_ppe : 100.0;
        oss << "  \"ppe_success_rate\": " << std::fixed << std::setprecision(1) << ppe_rate << ",\n";
    }

    // 模型耗时（最后一次值）
    oss << "  \"person_infer_us\": " << inference_timing_.coco_latency.last_us.load() << ",\n";
    oss << "  \"ppe_infer_us\": " << inference_timing_.ppe_latency.last_us.load() << ",\n";
    oss << "  \"coco_avg_us\": " << std::fixed << std::setprecision(0)
        << inference_timing_.coco_latency.average_us() << ",\n";
    oss << "  \"coco_max_us\": " << inference_timing_.coco_latency.max_us.load() << ",\n";
    oss << "  \"ppe_avg_us\": " << inference_timing_.ppe_latency.average_us() << ",\n";
    oss << "  \"ppe_max_us\": " << inference_timing_.ppe_latency.max_us.load() << ",\n";
    oss << "  \"fire_infer_us\": " << inference_timing_.fire_latency.last_us.load() << ",\n";

    // 调度器状态
    oss << "  \"scheduler_depth\": " << scheduler_.current_depth.load() << ",\n";
    oss << "  \"scheduler_capacity\": " << scheduler_.capacity.load() << ",\n";
    oss << "  \"scheduler_utilization\": " << std::fixed << std::setprecision(1)
        << (100.0 * scheduler_.utilization.load()) << ",\n";
    oss << "  \"scheduler_accepted\": " << scheduler_.accepted.load() << ",\n";
    oss << "  \"scheduler_taken\": " << scheduler_.taken.load() << ",\n";
    oss << "  \"scheduler_expired\": " << scheduler_.expired.load() << ",\n";
    oss << "  \"scheduler_replaced\": " << scheduler_.replaced.load() << ",\n";
    oss << "  \"scheduler_capacity_rejects\": " << scheduler_.capacity_rejects.load() << ",\n";

    // 帧统计
    oss << "  \"frames_in\": " << total_frames_in_.load() << ",\n";
    oss << "  \"frames_processed\": " << total_frames_processed_.load() << ",\n";
    oss << "  \"frames_dropped\": " << total_frames_dropped_.load() << ",\n";
    oss << "  \"frames_sent\": " << total_frames_sent_.load() << ",\n";

    // T0~T4 管线阶段延迟（来自 FrameHub）
    oss << "  \"source_enc_avg_ms\": " << std::fixed << std::setprecision(2)
        << pipeline_latency_.source_enc.average_ms() << ",\n";
    oss << "  \"source_enc_max_ms\": " << pipeline_latency_.source_enc.max_us.load() / 1000.0 << ",\n";
    oss << "  \"net_dec_avg_ms\": " << std::fixed << std::setprecision(2)
        << pipeline_latency_.net_dec.average_ms() << ",\n";
    oss << "  \"net_dec_max_ms\": " << pipeline_latency_.net_dec.max_us.load() / 1000.0 << ",\n";
    oss << "  \"dec_to_select_avg_ms\": " << std::fixed << std::setprecision(2)
        << pipeline_latency_.dec_to_select.average_ms() << ",\n";
    oss << "  \"dec_to_select_max_ms\": " << pipeline_latency_.dec_to_select.max_us.load() / 1000.0 << ",\n";
    oss << "  \"capture_to_select_avg_ms\": " << std::fixed << std::setprecision(2)
        << pipeline_latency_.capture_to_select.average_ms() << ",\n";
    oss << "  \"capture_to_select_max_ms\": " << pipeline_latency_.capture_to_select.max_us.load() / 1000.0 << ",\n";
    oss << "  \"select_to_render_avg_ms\": " << std::fixed << std::setprecision(2)
        << pipeline_latency_.select_to_render.average_ms() << ",\n";
    oss << "  \"select_to_render_max_ms\": " << pipeline_latency_.select_to_render.max_us.load() / 1000.0 << ",\n";
    oss << "  \"total_e2e_avg_ms\": " << std::fixed << std::setprecision(2)
        << pipeline_latency_.total_pipeline.average_ms() << ",\n";
    oss << "  \"total_e2e_max_ms\": " << pipeline_latency_.total_pipeline.max_us.load() / 1000.0 << ",\n";

    // 解码器状态
    oss << "  \"decode_queue_depth\": " << decoder_.queue_depth.load() << ",\n";
    oss << "  \"decode_queue_limit\": " << decoder_.queue_limit.load() << ",\n";
    oss << "  \"decode_drop_total\": " << decoder_.drop_total.load() << ",\n";
    oss << "  \"descriptor_in_use\": " << decoder_.descriptor_in_use.load() << ",\n";
    oss << "  \"descriptor_peak\": " << decoder_.descriptor_peak.load() << ",\n";
    oss << "  \"descriptor_exhausted\": " << decoder_.descriptor_exhausted.load() << ",\n";
    oss << "  \"mpp_buffer_usage\": " << decoder_.mpp_buffer_usage.load() << ",\n";

    // 健康状态摘要（来自 HealthSupervisor）
    {
        const char* level_str[] = {"healthy", "warning", "critical", "unknown"};
        const auto lvl = health_.level.load();
        oss << "  \"health_level\": \"" << level_str[std::min(lvl, std::uint8_t(3))] << "\",\n";
        oss << "  \"health_message\": \"" << health_.message << "\",\n";

        // Warnings
        oss << "  \"health_warnings\": [";
        {
            std::lock_guard<std::mutex> lock(alerts_mutex_);
            for (size_t i = 0; i < health_.warnings.size(); ++i) {
                oss << "\"" << health_.warnings[i] << "\"";
                if (i < health_.warnings.size() - 1) oss << ", ";
            }
        }
        oss << "],\n";

        // Criticals
        oss << "  \"health_criticals\": [";
        {
            std::lock_guard<std::mutex> lock(alerts_mutex_);
            for (size_t i = 0; i < health_.criticals.size(); ++i) {
                oss << "\"" << health_.criticals[i] << "\"";
                if (i < health_.criticals.size() - 1) oss << ", ";
            }
        }
        oss << "],\n";
    }

    // 六路流状态
    oss << "  \"streams\": {\n";
    const char* stream_names[] = {"Camera1", "Camera2", "Camera3", "Camera4", "Camera5", "IMX415"};
    for (std::size_t i = 0; i < kStreamCount; ++i) {
        const auto& s = streams_[i];
        oss << "    \"" << stream_names[i] << "\": {";
        oss << "\"fps\": " << std::fixed << std::setprecision(2) << s.fps.load() << ", ";
        oss << "\"infer_fps\": " << s.inference_fps.load() << ", ";
        oss << "\"queue\": " << s.queue_depth.load() << ", ";
        oss << "\"dropped\": " << s.dropped_frames.load() << ", ";
        oss << "\"person\": " << s.person_count.load() << ", ";
        oss << "\"ppe\": " << s.ppe_count.load() << ", ";
        oss << "\"status\": \"" << s.status << "\"";
        oss << "}";
        if (i < kStreamCount - 1) oss << ",";
        oss << "\n";
    }
    oss << "  },\n";

    // 简化版流状态（用于脚本解析）
    for (std::size_t i = 0; i < kStreamCount; ++i) {
        const auto& s = streams_[i];
        oss << "  \"stream_" << (i + 1) << "_fps\": " << std::fixed << std::setprecision(2) << s.fps.load() << ",\n";
        oss << "  \"stream_" << (i + 1) << "_infer_fps\": " << s.inference_fps.load() << ",\n";
        oss << "  \"stream_" << (i + 1) << "_queue\": " << s.queue_depth.load() << ",\n";
        oss << "  \"stream_" << (i + 1) << "_dropped\": " << s.dropped_frames.load() << ",\n";
        oss << "  \"stream_" << (i + 1) << "_person\": " << s.person_count.load() << ",\n";
        oss << "  \"stream_" << (i + 1) << "_ppe\": " << s.ppe_count.load() << ",\n";
        oss << "  \"stream_" << (i + 1) << "_status\": \"" << s.status << "\"";
        if (i < kStreamCount - 1) oss << ",";
        oss << "\n";
    }

    // 告警
    if (!alerts_.empty()) {
        oss << "  ,\"alerts\": [";
        std::lock_guard<std::mutex> lock(alerts_mutex_);
        for (std::size_t i = 0; i < alerts_.size(); ++i) {
            oss << "\"" << alerts_[i] << "\"";
            if (i < alerts_.size() - 1) oss << ", ";
        }
        oss << "]\n";
    }

    oss << "}\n";
    return oss.str();
}

bool MetricsCollector::writeJsonFile(const std::string& json) {
    // 使用临时文件 + 原子移动确保写入一致性
    static const char* temp_path = "/tmp/rk3568_app_metrics.json.tmp";

    std::ofstream ofs(temp_path, std::ios::out | std::ios::trunc);
    if (!ofs) {
        return false;
    }
    ofs << json;
    ofs.close();

    if (ofs.fail()) {
        return false;
    }

    // 原子移动到目标位置
    if (std::rename(temp_path, kMetricsFilePath) != 0) {
        // 如果移动失败，尝试直接复制
        std::ifstream src(temp_path, std::ios::binary);
        std::ofstream dst(kMetricsFilePath, std::ios::binary | std::ios::trunc);
        if (src && dst) {
            dst << json;
            dst.close();
            src.close();
            std::remove(temp_path);
        }
    }

    return true;
}

void MetricsCollector::flush() {
    const auto json = buildJson();
    if (!writeJsonFile(json)) {
        std::cerr << "[MetricsCollector] Failed to write metrics file" << std::endl;
    }
}

}  // namespace monitoring
