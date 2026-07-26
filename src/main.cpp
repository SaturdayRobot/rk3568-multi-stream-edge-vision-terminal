/**
 * @file main.cpp
 * @brief RK3568巡检机器人边缘计算终端 — 主程序入口
 *
 * 职责：
 *  - 串联各子系统（推理、视频管线、存储、MQTT）的生命周期（初始化 / 运行 / 优雅退出）
 *  - 主循环中以 5s 为周期采集板端状态并输出运行时统计 JSON
 *  - 管理硬件看门狗（/dev/watchdog）防止系统死锁
 *  - 集成 systemd Type=notify 协议（sd_notify）实现服务状态与看门狗上报
 */

// =============================================================================
// C++ 标准库
// =============================================================================
#include <atomic>      // std::atomic<bool> — 无锁线程间停止信号
#include <algorithm>
#include <array>
#include <chrono>      // system_clock / steady_clock / duration_cast — 时间戳与超时
#include <cstdlib>
#include <cstdio>
#include <csignal>     // std::signal — 注册 SIGINT/SIGTERM/SIGPIPE 处理函数
#include <cstring>     // std::strerror — errno 可读化
#include <fstream>
#include <iomanip>
#include <sstream>     // std::ostringstream — 高效拼接 JSON 统计字符串
#include <thread>      // std::this_thread::sleep_for — 主循环定时休眠
#include <vector>

// =============================================================================
// POSIX / Linux 系统头文件
// =============================================================================
#include <fcntl.h>            // open() 的 O_WRONLY 等标志
#include <unistd.h>           // close() / write()
#include <sys/ioctl.h>        // ioctl() — 看门狗配置与喂狗
#include <linux/watchdog.h>   // WDIOC_SETTIMEOUT / WDIOC_KEEPALIVE 等 ioctl 命令码

// systemd sd_notify 集成（Type=notify 服务需要主动上报状态）
// __has_include 是 C++17 编译期特性，用于检测头文件是否存在
#if __has_include(<systemd/sd-daemon.h>)
#include <systemd/sd-daemon.h>   // sd_notify() — 上报 READY/WATCHDOG 状态
#define HAVE_SD_NOTIFY 1
#else
#define HAVE_SD_NOTIFY 0
#endif

// =============================================================================
// 项目内部头文件
// =============================================================================
#include "app/app_initializer.h"   // AppInitializer::initialize() / shutdown()
#include "config/ini_config.h"
#include "monitoring/board_status_collector.h"
#include "pipeline/six_stream_inference_verifier.h"
#include "monitoring/health_supervisor.h"

namespace { // 匿名命名空间 — 以下符号仅当前翻译单元可见

// -----------------------------------------------------------------------------
// 全局变量
// -----------------------------------------------------------------------------
std::atomic<bool> g_stop{false}; // 全局停止标志 — SIGINT/SIGTERM 触发时置 true，主循环轮询此标志
int g_watchdog_fd = -1;          // 硬件看门狗 fd，-1 = 未打开/不可用

// -----------------------------------------------------------------------------
// 信号处理 — 仅设置原子标志，不在信号上下文中做任何重操作
// -----------------------------------------------------------------------------
void handleSignal(int) {
    g_stop.store(true); // 原子写，通知主循环优雅退出
}

// -----------------------------------------------------------------------------
// 硬件看门狗管理 — /dev/watchdog 需要在超时前周期性写入，否则系统会被硬件复位
// -----------------------------------------------------------------------------

void closeWatchdog();

/** 打开看门狗设备并设置超时时间 */
bool openWatchdog(const char* device, int requested_timeout) {
    g_watchdog_fd = ::open(device, O_WRONLY);
    if (g_watchdog_fd < 0) {
        std::cerr << "[Watchdog] cannot open " << device << ": "
                  << std::strerror(errno) << std::endl;
        return false;
    }
    int timeout = std::max(5, requested_timeout);
    if (::ioctl(g_watchdog_fd, WDIOC_SETTIMEOUT, &timeout) < 0) {
        std::cerr << "[Watchdog] cannot set timeout: " << std::strerror(errno) << std::endl;
        closeWatchdog();
        return false;
    }
    std::cout << "[Watchdog] opened " << device << " timeout=" << timeout << "s" << std::endl;
    return true;
}

/** 喂狗 — 驱动内部倒计时归零，必须在超时前调用（当前每 5s 调用一次） */
void kickWatchdog() {
    if (g_watchdog_fd >= 0) {
        ::ioctl(g_watchdog_fd, WDIOC_KEEPALIVE, nullptr);
    }
}

/** 安全关闭看门狗 — 写入魔术字符 'V' 通知驱动这是正常关闭，避免意外复位 */
void closeWatchdog() {
    if (g_watchdog_fd >= 0) {
        ::write(g_watchdog_fd, "V", 1); // 'V' 字符告知驱动"这是正常关机"
        ::close(g_watchdog_fd);
        g_watchdog_fd = -1;
    }
}

// -----------------------------------------------------------------------------
// 时间工具
// -----------------------------------------------------------------------------

/** 将 time_point 转换为 Unix 毫秒时间戳 */
std::int64_t toUnixMs(std::chrono::system_clock::time_point tp) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               tp.time_since_epoch())
        .count();
}

struct TaskAggregate {
    std::uint64_t attempts = 0;
    std::uint64_t successes = 0;
    std::uint64_t failures = 0;
    std::uint64_t published = 0;
    std::uint64_t publish_rejections = 0;
};

struct NpuRateSnapshot {
    std::array<double, pipeline::kStreamCount> stream_ifps{};
    double person_fps = 0.0;
    double ppe_fps = 0.0;
    double total_fps = 0.0;
};

constexpr std::size_t invalidTaskStatsIndex() {
    return pipeline::kNpuInferenceTaskStatsCount;
}

std::size_t taskStatsIndex(
    std::size_t stream_index,
    pipeline::InferenceTaskClass task_class) {
    if (stream_index >= pipeline::kStreamCount ||
        !pipeline::isValidInferenceTaskClass(task_class)) {
        return invalidTaskStatsIndex();
    }
    const auto task_offset = static_cast<std::size_t>(task_class) - 1;
    if (task_offset >= pipeline::kInferenceTaskClassesPerStream) {
        return invalidTaskStatsIndex();
    }
    return stream_index * pipeline::kInferenceTaskClassesPerStream + task_offset;
}

const pipeline::NpuInferenceTaskStats& npuTaskStats(
    const pipeline::NpuInferenceWorkerStats& stats,
    std::size_t stream_index,
    pipeline::InferenceTaskClass task_class) {
    static const pipeline::NpuInferenceTaskStats empty{};
    const auto idx = taskStatsIndex(stream_index, task_class);
    if (idx >= stats.task_stats.size()) return empty;
    return stats.task_stats[idx];
}

TaskAggregate aggregateTask(
    const pipeline::NpuInferenceWorkerStats& stats,
    pipeline::InferenceTaskClass task_class) {
    TaskAggregate aggregate;
    for (std::size_t i = 0; i < pipeline::kStreamCount; ++i) {
        const auto& task = npuTaskStats(stats, i, task_class);
        aggregate.attempts += task.attempts;
        aggregate.successes += task.successes;
        aggregate.failures += task.failures;
        aggregate.published += task.published;
        aggregate.publish_rejections += task.publish_rejections;
    }
    return aggregate;
}

std::uint64_t fixedTaskSuccessesForStream(
    const pipeline::NpuInferenceWorkerStats& stats,
    std::size_t stream_index) {
    return npuTaskStats(
               stats, stream_index, pipeline::InferenceTaskClass::Person).successes +
           npuTaskStats(
               stats, stream_index, pipeline::InferenceTaskClass::Ppe).successes;
}

std::int64_t earliestFirstCompletedNsForStream(
    const pipeline::NpuInferenceWorkerStats& stats,
    std::size_t stream_index) {
    std::int64_t earliest = 0;
    for (const auto task_class : {pipeline::InferenceTaskClass::Person,
                                  pipeline::InferenceTaskClass::Ppe}) {
        const auto first =
            npuTaskStats(stats, stream_index, task_class).first_completed_ns;
        if (first <= 0) continue;
        earliest = earliest == 0 ? first : std::min(earliest, first);
    }
    return earliest;
}

std::int64_t earliestFirstCompletedNsForTask(
    const pipeline::NpuInferenceWorkerStats& stats,
    pipeline::InferenceTaskClass task_class) {
    std::int64_t earliest = 0;
    for (std::size_t i = 0; i < pipeline::kStreamCount; ++i) {
        const auto first = npuTaskStats(stats, i, task_class).first_completed_ns;
        if (first <= 0) continue;
        earliest = earliest == 0 ? first : std::min(earliest, first);
    }
    return earliest;
}

double cumulativeRateFromFirstCompletion(
    std::uint64_t count,
    std::int64_t first_completed_ns,
    std::int64_t now_ns) {
    if (count == 0 ||
        first_completed_ns <= 0 ||
        now_ns <= first_completed_ns) {
        return 0.0;
    }
    const double seconds =
        static_cast<double>(now_ns - first_completed_ns) / 1000000000.0;
    return seconds >= 0.5 ? static_cast<double>(count) / seconds : 0.0;
}

double latencyAvgMs(const pipeline::FrameHub::LatencyMetricStats& stats) {
    return stats.count > 0 ? stats.avg_us / 1000.0 : 0.0;
}

double latencyMaxMs(const pipeline::FrameHub::LatencyMetricStats& stats) {
    return stats.count > 0 ? stats.max_us / 1000.0 : 0.0;
}

double latencyLastMs(const pipeline::FrameHub::LatencyMetricStats& stats) {
    return stats.count > 0 ? stats.last_us / 1000.0 : 0.0;
}

void appendRuntimeLatencyMetric(
    std::ostringstream& oss,
    const char* key,
    const pipeline::FrameHub::LatencyMetricStats& stats,
    bool comma) {
    oss << "\"" << key << "\":{";
    oss << "\"avg_ms\":" << latencyAvgMs(stats) << ',';
    oss << "\"max_ms\":" << latencyMaxMs(stats) << ',';
    oss << "\"last_ms\":" << latencyLastMs(stats) << ',';
    oss << "\"count\":" << stats.count;
    oss << '}';
    if (comma) oss << ',';
}

double successRatePercent(std::uint64_t attempts, std::uint64_t successes) {
    return attempts > 0
        ? 100.0 * static_cast<double>(successes) / static_cast<double>(attempts)
        : 0.0;
}

float successRateFraction(std::uint64_t attempts, std::uint64_t successes) {
    return attempts > 0
        ? static_cast<float>(static_cast<double>(successes) /
                             static_cast<double>(attempts))
        : 1.0f;
}

NpuRateSnapshot calculateNpuRates(
    const pipeline::NpuInferenceWorkerStats& stats) {
    static std::array<std::uint64_t, pipeline::kStreamCount> previous_stream_success{};
    static std::uint64_t previous_person_success = 0;
    static std::uint64_t previous_ppe_success = 0;
    static std::int64_t previous_ns = 0;

    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const auto person = aggregateTask(stats, pipeline::InferenceTaskClass::Person);
    const auto ppe = aggregateTask(stats, pipeline::InferenceTaskClass::Ppe);

    NpuRateSnapshot snapshot;
    const bool has_previous_window = previous_ns > 0 && now_ns > previous_ns;
    if (has_previous_window) {
        const double seconds =
            static_cast<double>(now_ns - previous_ns) / 1000000000.0;
        if (seconds > 0.0) {
            for (std::size_t i = 0; i < pipeline::kStreamCount; ++i) {
                const auto current = fixedTaskSuccessesForStream(stats, i);
                snapshot.stream_ifps[i] =
                    current >= previous_stream_success[i]
                        ? static_cast<double>(current - previous_stream_success[i]) / seconds
                        : 0.0;
                snapshot.total_fps += snapshot.stream_ifps[i];
            }
            snapshot.person_fps = person.successes >= previous_person_success
                ? static_cast<double>(person.successes - previous_person_success) / seconds
                : 0.0;
            snapshot.ppe_fps = ppe.successes >= previous_ppe_success
                ? static_cast<double>(ppe.successes - previous_ppe_success) / seconds
                : 0.0;
        }
    } else {
        for (std::size_t i = 0; i < pipeline::kStreamCount; ++i) {
            snapshot.stream_ifps[i] = cumulativeRateFromFirstCompletion(
                fixedTaskSuccessesForStream(stats, i),
                earliestFirstCompletedNsForStream(stats, i),
                now_ns);
            snapshot.total_fps += snapshot.stream_ifps[i];
        }
        snapshot.person_fps = cumulativeRateFromFirstCompletion(
            person.successes,
            earliestFirstCompletedNsForTask(
                stats, pipeline::InferenceTaskClass::Person),
            now_ns);
        snapshot.ppe_fps = cumulativeRateFromFirstCompletion(
            ppe.successes,
            earliestFirstCompletedNsForTask(
                stats, pipeline::InferenceTaskClass::Ppe),
            now_ns);
    }

    for (std::size_t i = 0; i < pipeline::kStreamCount; ++i) {
        previous_stream_success[i] = fixedTaskSuccessesForStream(stats, i);
    }
    previous_person_success = person.successes;
    previous_ppe_success = ppe.successes;
    previous_ns = now_ns;
    return snapshot;
}

const char* healthLevelName(monitoring::HealthLevel level) {
    switch (level) {
        case monitoring::HealthLevel::Healthy: return "healthy";
        case monitoring::HealthLevel::Warning: return "warning";
        case monitoring::HealthLevel::Critical: return "critical";
        case monitoring::HealthLevel::Unknown:
        default: return "unknown";
    }
}

const char* streamDisplayName(std::size_t stream_index) {
    static constexpr std::array<const char*, pipeline::kStreamCount> kNames{{
        "Camera1", "Camera2", "Camera3", "Camera4", "Camera5", "IMX415"
    }};
    return stream_index < kNames.size() ? kNames[stream_index] : "Invalid";
}

std::string jsonEscape(const std::string& value) {
    std::ostringstream escaped;
    for (const char ch : value) {
        switch (ch) {
            case '\\': escaped << "\\\\"; break;
            case '"': escaped << "\\\""; break;
            case '\n': escaped << "\\n"; break;
            case '\r': escaped << "\\r"; break;
            case '\t': escaped << "\\t"; break;
            default: escaped << ch; break;
        }
    }
    return escaped.str();
}

void appendJsonStringArray(
    std::ostringstream& oss,
    const std::vector<std::string>& values) {
    oss << '[';
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i > 0) oss << ',';
        oss << '"' << jsonEscape(values[i]) << '"';
    }
    oss << ']';
}

pipeline::VerificationResult verifyNpuWorkerStats(
    const pipeline::NpuInferenceWorkerStats& stats) {
    pipeline::VerificationResult result;
    std::ostringstream details;
    bool all_healthy = true;
    std::size_t streams_without_fixed_success = 0;
    std::size_t low_success_tasks = 0;

    for (std::size_t i = 0; i < pipeline::kStreamCount; ++i) {
        const auto& person =
            npuTaskStats(stats, i, pipeline::InferenceTaskClass::Person);
        const auto& ppe =
            npuTaskStats(stats, i, pipeline::InferenceTaskClass::Ppe);
        if (person.successes == 0 || ppe.successes == 0) {
            ++streams_without_fixed_success;
            all_healthy = false;
            details << streamDisplayName(i) << " fixed_success(person="
                    << person.successes << ", ppe=" << ppe.successes << ") ";
        }
        if (person.attempts > 100 &&
            successRatePercent(person.attempts, person.successes) < 80.0) {
            ++low_success_tasks;
            all_healthy = false;
            details << streamDisplayName(i) << " person_success="
                    << static_cast<int>(
                           successRatePercent(person.attempts, person.successes))
                    << "% ";
        }
        if (ppe.attempts > 100 &&
            successRatePercent(ppe.attempts, ppe.successes) < 80.0) {
            ++low_success_tasks;
            all_healthy = false;
            details << streamDisplayName(i) << " ppe_success="
                    << static_cast<int>(
                           successRatePercent(ppe.attempts, ppe.successes))
                    << "% ";
        }
    }

    if (stats.executed == 0) {
        all_healthy = false;
        result.message = "No NPU worker executions observed";
    } else if (streams_without_fixed_success == pipeline::kStreamCount) {
        result.message = "No stream has both fixed-task NPU successes";
    } else if (streams_without_fixed_success > 0) {
        result.message = std::to_string(streams_without_fixed_success) +
            " streams missing fixed-task NPU successes";
    } else if (low_success_tasks > 0) {
        result.message = std::to_string(low_success_tasks) +
            " fixed tasks with low NPU success rate";
    } else {
        result.message = "All streams have Person/PPE NPU completions";
    }
    result.healthy = all_healthy;
    result.details = details.str();
    return result;
}

std::string npuWorkerVerifierReport(
    const pipeline::NpuInferenceWorkerStats& stats) {
    std::ostringstream oss;
    oss << "=== Six Stream NPU Worker Verifier ===\n";

    TaskAggregate person_total;
    TaskAggregate ppe_total;
    for (std::size_t i = 0; i < pipeline::kStreamCount; ++i) {
        const auto& person =
            npuTaskStats(stats, i, pipeline::InferenceTaskClass::Person);
        const auto& ppe =
            npuTaskStats(stats, i, pipeline::InferenceTaskClass::Ppe);

        person_total.attempts += person.attempts;
        person_total.successes += person.successes;
        person_total.failures += person.failures;
        person_total.published += person.published;
        person_total.publish_rejections += person.publish_rejections;
        ppe_total.attempts += ppe.attempts;
        ppe_total.successes += ppe.successes;
        ppe_total.failures += ppe.failures;
        ppe_total.published += ppe.published;
        ppe_total.publish_rejections += ppe.publish_rejections;

        oss << streamDisplayName(i) << ": "
            << "Person(attempts=" << person.attempts
            << ", success=" << person.successes
            << ", failed=" << person.failures
            << ", published=" << person.published
            << ", rate="
            << static_cast<int>(
                   successRatePercent(person.attempts, person.successes))
            << "%)"
            << " | PPE(attempts=" << ppe.attempts
            << ", success=" << ppe.successes
            << ", failed=" << ppe.failures
            << ", published=" << ppe.published
            << ", rate="
            << static_cast<int>(
                   successRatePercent(ppe.attempts, ppe.successes))
            << "%)\n";
    }

    oss << "---------------------------------\n";
    oss << "Total: Person=" << person_total.attempts
        << "(s=" << person_total.successes
        << ", f=" << person_total.failures
        << ", p=" << person_total.published << ")"
        << " | PPE=" << ppe_total.attempts
        << "(s=" << ppe_total.successes
        << ", f=" << ppe_total.failures
        << ", p=" << ppe_total.published << ")\n";

    const auto health = verifyNpuWorkerStats(stats);
    oss << "Health: " << (health.healthy ? "OK" : "WARNING")
        << " - " << health.message;
    if (!health.details.empty()) {
        oss << "\nDetails: " << health.details;
    }
    return oss.str();
}

// -----------------------------------------------------------------------------
// RTSP 管线运行时统计 — 将 VisibleRtspPipeline 指标序列化为 JSON 片段
// -----------------------------------------------------------------------------

/**
 * @param oss     输出 JSON 构建器（引用传递，直接追加）
 * @param name    管线名称（用作 JSON key）
 * @param pipeline 管线指针（nullptr 则跳过）
 * @param first   是否为第一个管道（用于控制 JSON 逗号分隔符），调用后会被置 false
 */
void appendRtspStats(std::ostringstream& oss,
                     const char* name,
                     const pipeline::VisibleRtspPipeline* pipeline,
                     std::size_t stream_index,
                     const pipeline::NpuInferenceWorkerStats& worker_stats,
                     const NpuRateSnapshot& npu_rates,
                     bool& first) {
    if (!pipeline) return;

    if (!first) oss << ',';     // 非首项追加逗号分隔符
    first = false;

    const auto& metrics = pipeline->metrics();
    oss << '"' << name << "\":{";
    oss << "\"fps\":" << metrics.fps() << ',';
    oss << "\"frames_in\":" << metrics.frames_in.load(std::memory_order_relaxed) << ',';
    oss << "\"frames_processed\":" << metrics.frames_processed.load(std::memory_order_relaxed) << ',';
    oss << "\"frames_dropped\":" << metrics.frames_dropped.load(std::memory_order_relaxed) << ',';
    oss << "\"frames_sent\":" << metrics.frames_sent.load(std::memory_order_relaxed) << ',';
    oss << "\"decode_queue_depth\":" << pipeline->decodedQueueDepth() << ',';
    oss << "\"decode_queue_limit\":" << pipeline->decodedQueueLimit() << ',';
    oss << "\"decode_drop_total\":" << pipeline->decodedDropTotal() << ',';
    oss << "\"decode_latency_drop_total\":" << pipeline->decodedLatencyDropTotal() << ',';
    oss << "\"decode_descriptor_capacity\":"
        << pipeline->decodedDescriptorCapacity() << ',';
    oss << "\"decode_descriptor_in_use\":"
        << pipeline->decodedDescriptorInUse() << ',';
    oss << "\"decode_descriptor_high_watermark\":"
        << pipeline->decodedDescriptorHighWatermark() << ',';
    oss << "\"decode_descriptor_exhausted_total\":"
        << pipeline->decodedDescriptorExhaustedTotal() << ',';
    oss << "\"mpp_buffer_usage_bytes\":" << pipeline->mppBufferUsageBytes() << ',';
    oss << "\"mpp_buffer_frame_size_bytes\":"
        << pipeline->mppBufferFrameSizeBytes() << ',';
    oss << "\"mpp_buffer_limit\":" << pipeline->mppBufferLimit() << ',';
    oss << "\"mpp_allocated_buffer_estimate\":"
        << pipeline->mppAllocatedBufferEstimate() << ',';
    oss << "\"decode_ready_age_ms\":" << pipeline->decodedReadyAgeMs() << ',';
    const auto& person =
        npuTaskStats(worker_stats, stream_index, pipeline::InferenceTaskClass::Person);
    const auto& ppe =
        npuTaskStats(worker_stats, stream_index, pipeline::InferenceTaskClass::Ppe);
    oss << "\"last_infer_us\":" << metrics.last_inference_us.load(std::memory_order_relaxed) << ',';
    oss << "\"inference_fps\":"
        << (stream_index < npu_rates.stream_ifps.size()
                ? npu_rates.stream_ifps[stream_index]
                : 0.0) << ',';
    oss << "\"person_inference_count\":" << person.successes << ',';
    oss << "\"person_attempts\":" << person.attempts << ',';
    oss << "\"person_failures\":" << person.failures << ',';
    oss << "\"person_published\":" << person.published << ',';
    oss << "\"person_publish_rejections\":"
        << person.publish_rejections << ',';
    oss << "\"ppe_inference_count\":" << ppe.successes << ',';
    oss << "\"ppe_attempts\":" << ppe.attempts << ',';
    oss << "\"ppe_failures\":" << ppe.failures << ',';
    oss << "\"ppe_published\":" << ppe.published << ',';
    oss << "\"ppe_publish_rejections\":"
        << ppe.publish_rejections << ',';
    oss << "\"last_total_us\":" << metrics.last_total_us.load(std::memory_order_relaxed);
    oss << '}';
}

bool writeTextAtomically(const char* path, const std::string& content) {
    std::string temp_path(path);
    temp_path += ".tmp";
    {
        std::ofstream out(temp_path, std::ios::out | std::ios::trunc);
        if (!out) return false;
        out << content;
        out.close();
        if (out.fail()) return false;
    }
    if (std::rename(temp_path.c_str(), path) != 0) {
        std::remove(temp_path.c_str());
        return false;
    }
    return true;
}

void writeBoardMetricsFile(
    const AppContext& context,
    const pipeline::InferenceService::ModelRuntimeStats& model_stats,
    const pipeline::NpuInferenceWorkerStats& worker_stats,
    const NpuRateSnapshot& npu_rates,
    const monitoring::BoardStatusSnapshot& board_status,
    const monitoring::HealthReport& health_report) {
    const auto scheduler_stats = context.inference_scheduler
        ? context.inference_scheduler->statsSnapshot()
        : pipeline::InferenceSchedulerStats{};
    const auto result_store_stats = context.result_store
        ? context.result_store->statsSnapshot()
        : pipeline::ResultStoreStats{};
    const auto person_total =
        aggregateTask(worker_stats, pipeline::InferenceTaskClass::Person);
    const auto ppe_total =
        aggregateTask(worker_stats, pipeline::InferenceTaskClass::Ppe);
    const double person_success_rate =
        successRatePercent(person_total.attempts, person_total.successes);
    const double ppe_success_rate =
        successRatePercent(ppe_total.attempts, ppe_total.successes);
    const auto latency_metrics = context.frame_hub
        ? context.frame_hub->getOverallLatencyMetrics()
        : pipeline::FrameHub::AggregateLatencyMetrics{};
    std::ostringstream oss;
    auto avg_ms = [](const pipeline::FrameHub::LatencyMetricStats& stats) {
        return stats.count > 0 ? stats.avg_us / 1000.0 : 0.0;
    };
    auto max_ms = [](const pipeline::FrameHub::LatencyMetricStats& stats) {
        return stats.count > 0 ? stats.max_us / 1000.0 : 0.0;
    };
    auto last_ms = [](const pipeline::FrameHub::LatencyMetricStats& stats) {
        return stats.count > 0 ? stats.last_us / 1000.0 : 0.0;
    };
    auto append_latency = [&](const char* key,
                              const pipeline::FrameHub::LatencyMetricStats& stats,
                              bool comma) {
        oss << "  \"" << key << "_avg_ms\": " << avg_ms(stats) << ",\n";
        oss << "  \"" << key << "_max_ms\": " << max_ms(stats) << ",\n";
        oss << "  \"" << key << "_last_ms\": " << last_ms(stats) << ",\n";
        oss << "  \"" << key << "_count\": " << stats.count;
        oss << (comma ? ",\n" : "\n");
    };

    std::uint64_t frames_in = 0;
    std::uint64_t frames_processed = 0;
    std::uint64_t frames_dropped = 0;
    std::uint64_t decode_drops = 0;
    std::size_t decode_queue_depth = 0;
    std::size_t decode_queue_limit = 0;
    std::size_t descriptor_in_use = 0;
    std::size_t descriptor_capacity = 0;
    std::size_t descriptor_peak = 0;
    std::uint64_t descriptor_exhausted = 0;
    std::uint64_t mpp_buffer_usage = 0;
    for (const auto& pipeline : context.external_rtsp_pipelines) {
        if (!pipeline) continue;
        const auto& metrics = pipeline->metrics();
        frames_in += metrics.frames_in.load(std::memory_order_relaxed);
        frames_processed += metrics.frames_processed.load(std::memory_order_relaxed);
        frames_dropped += metrics.frames_dropped.load(std::memory_order_relaxed);
        decode_drops += pipeline->decodedDropTotal();
        decode_queue_depth += pipeline->decodedQueueDepth();
        decode_queue_limit += pipeline->decodedQueueLimit();
        descriptor_in_use += pipeline->decodedDescriptorInUse();
        descriptor_capacity += pipeline->decodedDescriptorCapacity();
        descriptor_peak += pipeline->decodedDescriptorHighWatermark();
        descriptor_exhausted += pipeline->decodedDescriptorExhaustedTotal();
        mpp_buffer_usage += pipeline->mppBufferUsageBytes();
    }
    if (context.imx415_pipeline) {
        frames_in += context.imx415_pipeline->capturedFrames();
        frames_dropped += context.imx415_pipeline->droppedFrames();
    }
    const std::uint64_t frames_sent = context.mosaic_pipeline
        ? context.mosaic_pipeline->sentFrames()
        : 0;
    const double decode_queue_utilization =
        decode_queue_limit > 0
            ? 100.0 * static_cast<double>(decode_queue_depth) /
                  static_cast<double>(decode_queue_limit)
            : 0.0;
    const double descriptor_utilization =
        descriptor_capacity > 0
            ? 100.0 * static_cast<double>(descriptor_in_use) /
                  static_cast<double>(descriptor_capacity)
            : 0.0;
    const double mpp_buffer_mib =
        static_cast<double>(mpp_buffer_usage) / 1024.0 / 1024.0;

    oss << "{\n";
    oss << "  \"timestamp_ms\": "
        << std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count()
        << ",\n";
    oss << std::fixed << std::setprecision(2);
    oss << "  \"person_avg_latency_ms\": " << model_stats.average_us[0] / 1000.0 << ",\n";
    oss << "  \"person_p99_latency_ms\": " << model_stats.max_us[0] / 1000.0 << ",\n";
    oss << "  \"ppe_avg_latency_ms\": " << model_stats.average_us[2] / 1000.0 << ",\n";
    oss << "  \"ppe_p99_latency_ms\": " << model_stats.max_us[2] / 1000.0 << ",\n";
    oss << "  \"decode_avg_latency_ms\": 0.00,\n";
    oss << "  \"preprocess_avg_latency_ms\": 0.00,\n";
    oss << "  \"total_avg_latency_ms\": "
        << avg_ms(latency_metrics.total_pipeline) << ",\n";
    oss << "  \"person_count\": " << person_total.successes << ",\n";
    oss << "  \"ppe_count\": " << ppe_total.successes << ",\n";
    oss << "  \"person_fps\": " << npu_rates.person_fps << ",\n";
    oss << "  \"ppe_fps\": " << npu_rates.ppe_fps << ",\n";
    oss << "  \"npu_total_fps\": " << npu_rates.total_fps << ",\n";
    oss << std::setprecision(1);
    oss << "  \"person_success_rate\": " << person_success_rate << ",\n";
    oss << "  \"ppe_success_rate\": " << ppe_success_rate << ",\n";
    oss << std::setprecision(0);
    oss << "  \"person_infer_us\": " << model_stats.last_us[0] << ",\n";
    oss << "  \"coco_infer_us\": " << model_stats.last_us[0] << ",\n";
    oss << "  \"ppe_infer_us\": " << model_stats.last_us[2] << ",\n";
    oss << "  \"coco_avg_us\": " << model_stats.average_us[0] << ",\n";
    oss << "  \"coco_max_us\": " << model_stats.max_us[0] << ",\n";
    oss << "  \"ppe_avg_us\": " << model_stats.average_us[2] << ",\n";
    oss << "  \"ppe_max_us\": " << model_stats.max_us[2] << ",\n";
    oss << "  \"fire_infer_us\": " << model_stats.last_us[1] << ",\n";
    const auto effective_worker_submitted =
        worker_stats.submitted > 0 ? worker_stats.submitted : scheduler_stats.accepted;
    oss << "  \"npu_worker_submitted\": " << effective_worker_submitted << ",\n";
    oss << "  \"npu_worker_executed\": " << worker_stats.executed << ",\n";
    oss << "  \"npu_worker_last_execution_us\": "
        << worker_stats.last_execution_us << ",\n";
    oss << "  \"npu_worker_maximum_execution_us\": "
        << worker_stats.maximum_execution_us << ",\n";
    oss << "  \"npu_worker_execution_failures\": "
        << worker_stats.execution_failures << ",\n";
    oss << "  \"npu_worker_executor_exceptions\": "
        << worker_stats.executor_exceptions << ",\n";
    oss << "  \"npu_worker_published\": " << worker_stats.published << ",\n";
    oss << "  \"npu_worker_publish_rejections\": "
        << worker_stats.publish_rejections << ",\n";
    oss << std::setprecision(1);
    oss << "  \"scheduler_depth\": " << scheduler_stats.current_depth << ",\n";
    oss << "  \"scheduler_peak_depth\": " << scheduler_stats.peak_depth << ",\n";
    oss << "  \"scheduler_capacity\": " << scheduler_stats.capacity << ",\n";
    oss << "  \"scheduler_utilization\": "
        << 100.0 * scheduler_stats.current_utilization << ",\n";
    oss << "  \"scheduler_accepted\": " << scheduler_stats.accepted << ",\n";
    oss << "  \"scheduler_taken\": " << scheduler_stats.taken << ",\n";
    oss << "  \"scheduler_expired\": " << scheduler_stats.expired << ",\n";
    oss << "  \"scheduler_replaced\": " << scheduler_stats.replacements << ",\n";
    oss << "  \"scheduler_capacity_rejects\": "
        << scheduler_stats.capacity_rejections << ",\n";
    oss << "  \"scheduler_utilization_rejects\": "
        << scheduler_stats.utilization_rejections << ",\n";
    oss << "  \"scheduler_invalid_rejects\": "
        << scheduler_stats.invalid_rejections << ",\n";
    oss << "  \"scheduler_stale_rejects\": "
        << scheduler_stats.stale_rejections << ",\n";
    oss << "  \"result_store_published\": "
        << result_store_stats.published << ",\n";
    oss << "  \"result_store_replacements\": "
        << result_store_stats.replacements << ",\n";
    oss << "  \"result_store_invalid_rejects\": "
        << result_store_stats.invalid_rejections << ",\n";
    oss << "  \"result_store_stale_rejects\": "
        << result_store_stats.stale_rejections << ",\n";
    oss << "  \"result_store_expired_rejects\": "
        << result_store_stats.expired_rejections << ",\n";
    oss << "  \"result_store_current\": "
        << result_store_stats.current << ",\n";
    oss << "  \"result_store_capacity\": "
        << result_store_stats.capacity << ",\n";
    oss << "  \"frames_in\": " << frames_in << ",\n";
    oss << "  \"frames_processed\": " << frames_processed << ",\n";
    oss << "  \"frames_dropped\": " << frames_dropped << ",\n";
    oss << "  \"frames_sent\": " << frames_sent << ",\n";
    oss << "  \"cpu_usage_percent\": " << board_status.cpu_usage_percent << ",\n";
    oss << "  \"memory_usage_percent\": "
        << board_status.memory_usage_percent << ",\n";
    oss << "  \"disk_usage_percent\": "
        << board_status.disk_usage_percent << ",\n";
    oss << "  \"process_rss_kb\": " << board_status.process_rss_kb << ",\n";
    oss << "  \"process_pss_kb\": " << board_status.process_pss_kb << ",\n";
    oss << "  \"dmabuf_buffer_count\": "
        << board_status.dmabuf_buffer_count << ",\n";
    oss << "  \"dmabuf_total_mib\": "
        << board_status.dmabuf_total_bytes / 1024.0 / 1024.0 << ",\n";
    oss << "  \"cma_total_kb\": " << board_status.cma_total_kb << ",\n";
    oss << "  \"cma_free_kb\": " << board_status.cma_free_kb << ",\n";
    oss << "  \"network_online\": "
        << (board_status.network_online ? "true" : "false") << ",\n";
    oss << "  \"network_rx_mib\": "
        << board_status.network_rx_bytes / 1024.0 / 1024.0 << ",\n";
    oss << "  \"network_tx_mib\": "
        << board_status.network_tx_bytes / 1024.0 / 1024.0 << ",\n";
    append_latency("source_enc", latency_metrics.source_enc, true);
    append_latency("net_dec", latency_metrics.net_dec, true);
    append_latency("dec_to_select", latency_metrics.dec_to_select, true);
    append_latency("capture_to_select", latency_metrics.capture_to_select, true);
    append_latency("select_to_render", latency_metrics.select_to_render, true);
    append_latency("total_e2e", latency_metrics.total_pipeline, true);
    oss << "  \"decode_queue_depth\": " << decode_queue_depth << ",\n";
    oss << "  \"decode_queue_limit\": " << decode_queue_limit << ",\n";
    oss << "  \"decode_queue_utilization\": "
        << decode_queue_utilization << ",\n";
    oss << "  \"decode_drop_total\": " << decode_drops << ",\n";
    oss << "  \"descriptor_in_use\": " << descriptor_in_use << ",\n";
    oss << "  \"descriptor_capacity\": " << descriptor_capacity << ",\n";
    oss << "  \"descriptor_utilization\": "
        << descriptor_utilization << ",\n";
    oss << "  \"descriptor_peak\": " << descriptor_peak << ",\n";
    oss << "  \"descriptor_exhausted\": " << descriptor_exhausted << ",\n";
    oss << "  \"mpp_buffer_usage\": " << mpp_buffer_usage << ",\n";
    oss << "  \"mpp_buffer_mib\": " << mpp_buffer_mib << ",\n";
    if (context.mosaic_pipeline) {
        oss << "  \"mosaic_output_fps\": "
            << context.mosaic_pipeline->outputFps() << ",\n";
        oss << "  \"mosaic_encoded_fps\": "
            << context.mosaic_pipeline->encodedFps() << ",\n";
        oss << "  \"mosaic_sent_fps\": "
            << context.mosaic_pipeline->sentFps() << ",\n";
        oss << "  \"mosaic_frame_age_ms\": "
            << context.mosaic_pipeline->lastFrameAgeMs() << ",\n";
        oss << "  \"mosaic_frame_queue_depth\": "
            << context.mosaic_pipeline->frameQueueDepth() << ",\n";
        oss << "  \"mosaic_rtsp_queue_depth\": "
            << context.mosaic_pipeline->rtspQueueDepth() << ",\n";
        oss << "  \"mosaic_frame_drops\": "
            << context.mosaic_pipeline->droppedFrames() << ",\n";
        oss << "  \"mosaic_rtsp_packet_drops\": "
            << context.mosaic_pipeline->droppedRtspPackets() << ",\n";
    } else {
        oss << "  \"mosaic_output_fps\": 0,\n";
        oss << "  \"mosaic_encoded_fps\": 0,\n";
        oss << "  \"mosaic_sent_fps\": 0,\n";
        oss << "  \"mosaic_frame_age_ms\": 0,\n";
        oss << "  \"mosaic_frame_queue_depth\": 0,\n";
        oss << "  \"mosaic_rtsp_queue_depth\": 0,\n";
        oss << "  \"mosaic_frame_drops\": 0,\n";
        oss << "  \"mosaic_rtsp_packet_drops\": 0,\n";
    }
    oss << "  \"health_level\": \""
        << healthLevelName(health_report.overall.level) << "\",\n";
    oss << "  \"health_message\": \""
        << jsonEscape(health_report.overall.message) << "\",\n";
    oss << "  \"health_warnings\": ";
    appendJsonStringArray(oss, health_report.overall.warnings);
    oss << ",\n";
    oss << "  \"health_criticals\": ";
    appendJsonStringArray(oss, health_report.overall.criticals);
    oss << ",\n";

    oss << "  \"npu_worker\": {";
    oss << "\"submitted\": " << effective_worker_submitted << ", ";
    oss << "\"executed\": " << worker_stats.executed << ", ";
    oss << "\"last_execution_us\": " << worker_stats.last_execution_us << ", ";
    oss << "\"maximum_execution_us\": " << worker_stats.maximum_execution_us << ", ";
    oss << "\"execution_failures\": " << worker_stats.execution_failures << ", ";
    oss << "\"executor_exceptions\": " << worker_stats.executor_exceptions << ", ";
    oss << "\"published\": " << worker_stats.published << ", ";
    oss << "\"publish_rejections\": " << worker_stats.publish_rejections << ", ";
    oss << "\"person_attempts\": " << person_total.attempts << ", ";
    oss << "\"person_successes\": " << person_total.successes << ", ";
    oss << "\"ppe_attempts\": " << ppe_total.attempts << ", ";
    oss << "\"ppe_successes\": " << ppe_total.successes << ", ";
    oss << "\"total_ifps\": " << npu_rates.total_fps;
    oss << "},\n";

    oss << "  \"scheduler\": {";
    oss << "\"depth\": " << scheduler_stats.current_depth << ", ";
    oss << "\"peak_depth\": " << scheduler_stats.peak_depth << ", ";
    oss << "\"capacity\": " << scheduler_stats.capacity << ", ";
    oss << "\"utilization_percent\": "
        << 100.0 * scheduler_stats.current_utilization << ", ";
    oss << "\"accepted\": " << scheduler_stats.accepted << ", ";
    oss << "\"taken\": " << scheduler_stats.taken << ", ";
    oss << "\"expired\": " << scheduler_stats.expired << ", ";
    oss << "\"replaced\": " << scheduler_stats.replacements << ", ";
    oss << "\"capacity_rejects\": " << scheduler_stats.capacity_rejections << ", ";
    oss << "\"utilization_rejects\": "
        << scheduler_stats.utilization_rejections << ", ";
    oss << "\"invalid_rejects\": " << scheduler_stats.invalid_rejections << ", ";
    oss << "\"stale_rejects\": " << scheduler_stats.stale_rejections;
    oss << "},\n";

    oss << "  \"result_store\": {";
    oss << "\"published\": " << result_store_stats.published << ", ";
    oss << "\"replacements\": " << result_store_stats.replacements << ", ";
    oss << "\"invalid_rejects\": "
        << result_store_stats.invalid_rejections << ", ";
    oss << "\"stale_rejects\": " << result_store_stats.stale_rejections << ", ";
    oss << "\"expired_rejects\": "
        << result_store_stats.expired_rejections << ", ";
    oss << "\"current\": " << result_store_stats.current << ", ";
    oss << "\"capacity\": " << result_store_stats.capacity;
    oss << "},\n";

    oss << "  \"latency\": {";
    appendRuntimeLatencyMetric(oss, "source_enc",
                               latency_metrics.source_enc, true);
    appendRuntimeLatencyMetric(oss, "net_dec",
                               latency_metrics.net_dec, true);
    appendRuntimeLatencyMetric(oss, "dec_to_select",
                               latency_metrics.dec_to_select, true);
    appendRuntimeLatencyMetric(oss, "capture_to_select",
                               latency_metrics.capture_to_select, true);
    appendRuntimeLatencyMetric(oss, "select_to_render",
                               latency_metrics.select_to_render, true);
    appendRuntimeLatencyMetric(oss, "total_e2e",
                               latency_metrics.total_pipeline, false);
    oss << "},\n";

    oss << "  \"pipelines\": {";
    bool first_nested_pipeline = true;
    for (size_t i = 0; i < context.external_rtsp_pipelines.size(); ++i) {
        const std::string name = "camera" + std::to_string(i + 1);
        appendRtspStats(oss, name.c_str(),
                        context.external_rtsp_pipelines[i].get(),
                        i,
                        worker_stats,
                        npu_rates,
                        first_nested_pipeline);
    }
    if (context.imx415_pipeline) {
        if (!first_nested_pipeline) oss << ',';
        first_nested_pipeline = false;
        const auto& imx_person = npuTaskStats(
            worker_stats, 5, pipeline::InferenceTaskClass::Person);
        const auto& imx_ppe = npuTaskStats(
            worker_stats, 5, pipeline::InferenceTaskClass::Ppe);
        oss << "\"imx415\":{";
        oss << "\"capture_frames\":" << context.imx415_pipeline->capturedFrames() << ',';
        oss << "\"dropped_frames\":" << context.imx415_pipeline->droppedFrames() << ',';
        oss << "\"processed_fps\":" << context.imx415_pipeline->processedFps() << ',';
        oss << "\"inference_fps\":" << npu_rates.stream_ifps[5] << ',';
        oss << "\"person_inference_count\":" << imx_person.successes << ',';
        oss << "\"person_attempts\":" << imx_person.attempts << ',';
        oss << "\"person_failures\":" << imx_person.failures << ',';
        oss << "\"person_published\":" << imx_person.published << ',';
        oss << "\"ppe_inference_count\":" << imx_ppe.successes << ',';
        oss << "\"ppe_attempts\":" << imx_ppe.attempts << ',';
        oss << "\"ppe_failures\":" << imx_ppe.failures << ',';
        oss << "\"ppe_published\":" << imx_ppe.published;
        oss << '}';
    }
    if (context.mosaic_pipeline) {
        if (!first_nested_pipeline) oss << ',';
        oss << "\"mosaic\":{";
        oss << "\"output_fps\":" << context.mosaic_pipeline->outputFps() << ',';
        oss << "\"encoded_fps\":" << context.mosaic_pipeline->encodedFps() << ',';
        oss << "\"sent_fps\":" << context.mosaic_pipeline->sentFps() << ',';
        oss << "\"frame_age_ms\":" << context.mosaic_pipeline->lastFrameAgeMs() << ',';
        oss << "\"encoded_frames\":" << context.mosaic_pipeline->encodedFrames() << ',';
        oss << "\"sent_frames\":" << context.mosaic_pipeline->sentFrames() << ',';
        oss << "\"frame_drops\":" << context.mosaic_pipeline->droppedFrames() << ',';
        oss << "\"queue_drops\":" << context.mosaic_pipeline->queuedFrameDrops() << ',';
        oss << "\"processing_drops\":" << context.mosaic_pipeline->processingDrops() << ',';
        oss << "\"frame_queue_depth\":" << context.mosaic_pipeline->frameQueueDepth() << ',';
        oss << "\"rtsp_queue_depth\":" << context.mosaic_pipeline->rtspQueueDepth() << ',';
        oss << "\"rtsp_packet_drops\":" << context.mosaic_pipeline->droppedRtspPackets();
        oss << '}';
    }
    oss << "},\n";

    for (std::size_t i = 0; i < pipeline::kStreamCount; ++i) {
        double fps = 0.0;
        double infer_fps = 0.0;
        std::size_t queue_depth = 0;
        std::uint64_t dropped = 0;
        std::string status = "offline";
        if (i < context.external_rtsp_pipelines.size() &&
            context.external_rtsp_pipelines[i]) {
            const auto& pipeline = context.external_rtsp_pipelines[i];
            fps = pipeline->metrics().fps();
            infer_fps = npu_rates.stream_ifps[i];
            queue_depth = pipeline->decodedQueueDepth();
            dropped = pipeline->decodedDropTotal();
            status = "online";
        } else if (i == 5 && context.imx415_pipeline) {
            fps = context.imx415_pipeline->processedFps();
            infer_fps = npu_rates.stream_ifps[i];
            dropped = context.imx415_pipeline->droppedFrames();
            status = context.imx415_pipeline->online() ? "online" : "offline";
        }

        const auto& person =
            npuTaskStats(worker_stats, i, pipeline::InferenceTaskClass::Person);
        const auto& ppe =
            npuTaskStats(worker_stats, i, pipeline::InferenceTaskClass::Ppe);
        oss << "  \"stream_" << (i + 1) << "_fps\": " << std::fixed << std::setprecision(2) << fps << ",\n";
        oss << "  \"stream_" << (i + 1) << "_infer_fps\": " << infer_fps << ",\n";
        oss << "  \"stream_" << (i + 1) << "_queue\": " << queue_depth << ",\n";
        oss << "  \"stream_" << (i + 1) << "_dropped\": " << dropped << ",\n";
        oss << "  \"stream_" << (i + 1) << "_person\": "
            << person.successes << ",\n";
        oss << "  \"stream_" << (i + 1) << "_ppe\": "
            << ppe.successes << ",\n";
        oss << "  \"stream_" << (i + 1) << "_person_attempts\": "
            << person.attempts << ",\n";
        oss << "  \"stream_" << (i + 1) << "_ppe_attempts\": "
            << ppe.attempts << ",\n";
        oss << "  \"stream_" << (i + 1) << "_person_failures\": "
            << person.failures << ",\n";
        oss << "  \"stream_" << (i + 1) << "_ppe_failures\": "
            << ppe.failures << ",\n";
        oss << "  \"stream_" << (i + 1) << "_person_published\": "
            << person.published << ",\n";
        oss << "  \"stream_" << (i + 1) << "_ppe_published\": "
            << ppe.published << ",\n";
        oss << "  \"stream_" << (i + 1) << "_person_publish_rejections\": "
            << person.publish_rejections << ",\n";
        oss << "  \"stream_" << (i + 1) << "_ppe_publish_rejections\": "
            << ppe.publish_rejections << ",\n";
        oss << "  \"stream_" << (i + 1) << "_status\": \"" << status << "\"";
        if (i + 1 < pipeline::kStreamCount) oss << ',';
        oss << "\n";
    }
    oss << "}\n";

    if (!writeTextAtomically("/tmp/rk3568_app_metrics.json", oss.str())) {
        std::cerr << "[MetricsCollector] Failed to write board metrics file" << std::endl;
    }
}

} // namespace

// =============================================================================
// 主函数 — 程序入口
// =============================================================================
int main(int argc, char* argv[]) {
    // ---- 忽略 SIGPIPE：防止 RTSP/MQTT TCP 连接断开时进程被信号终止 ----
    std::signal(SIGPIPE, SIG_IGN);

    // ---- 阶段 1：初始化所有应用模块 ----
    // AppInitializer::initialize() 串联初始化：配置→存储→推理服务→视频管线→MQTT→流管理
    AppContext context;
    if (!AppInitializer::initialize(context)) {
        return 1; // 初始化失败，返回非零退出码
    }

    // ---- 阶段 2：按配置启动硬件看门狗 ----
    // 调试/试运行阶段默认关闭。否则应用崩溃会在几十秒后被放大成整机复位，
    // 丢失现场日志；量产确认稳定后再显式启用。
    const char* config_env = std::getenv("EDGE_SENSOR_CONFIG");
    const std::string config_path = config_env ? config_env : "../config/sensors.ini";
    IniConfig runtime_config;
    if (runtime_config.load(config_path) &&
        runtime_config.getBool("watchdog", "enable", false)) {
        const std::string device = runtime_config.getString(
            "watchdog", "device", "/dev/watchdog");
        openWatchdog(device.c_str(), runtime_config.getInt("watchdog", "timeout_sec", 30));
    } else {
        std::cout << "[Watchdog] disabled by configuration" << std::endl;
    }

    // ---- 阶段 3：通知 systemd 服务就绪 ----
    // Type=notify 模式要求服务主动上报 READY，否则 systemd 认为服务未启动
#if HAVE_SD_NOTIFY
    sd_notify(0, "READY=1");
    std::cout << "[Main] sd_notify(READY=1) sent" << std::endl;
#endif

    // ---- 阶段 4：注册信号处理器 ----
    std::signal(SIGINT, handleSignal);   // Ctrl+C / docker stop
    std::signal(SIGTERM, handleSignal);  // kill <pid> 默认信号

    // ---- 阶段 5：主循环 ----
    // 每 200ms 检查停止标志；每 1s 刷新 Qt/脚本指标文件，每 5s 输出重日志和持久化状态。
    int tick = 0;
    int metrics_cycle = 0;
    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        tick++;

        if (tick >= 5) { // 5 × 200ms = 1s 指标刷新周期
            tick = 0;
            const bool verbose_cycle = (++metrics_cycle % 5) == 0;
            kickWatchdog(); // 硬件看门狗心跳

            // ---- 采集推理统计（在 HealthSupervisor 更新前提前获取）----
            const auto model_stats = context.inference_service
                ? context.inference_service->statsSnapshot()
                : pipeline::InferenceService::ModelRuntimeStats{};
            const auto worker_stats = context.inference_worker
                ? context.inference_worker->statsSnapshot()
                : pipeline::NpuInferenceWorkerStats{};
            const auto npu_rates = calculateNpuRates(worker_stats);
            monitoring::HealthReport health_report;

            // systemd watchdog 心跳（与硬件 watchdog 同周期）
#if HAVE_SD_NOTIFY
            sd_notify(0, "WATCHDOG=1");
#endif

            // ---- 打印各管线指标摘要 ----
            if (verbose_cycle) {
                for (const auto& stream_pipeline : context.external_rtsp_pipelines) {
                    if (stream_pipeline) stream_pipeline->metrics().dump();
                }
            }

            // ---- NPU 温度与节流状态 ----
            if (verbose_cycle) {
                std::cerr << "[Thermal] NPU temp=" << context.thermal_manager.temperature()
                          << "°C level=" << static_cast<int>(context.thermal_manager.level())
                          << " throttle=" << context.thermal_manager.throttleFactor()
                          << std::endl;
            }

            // ---- 六路真实 NPU 完成统计验证 ----
            const auto verifier_health = verifyNpuWorkerStats(worker_stats);
            if (!verifier_health.healthy && verbose_cycle) {
                std::cerr << "[Verifier] WARNING: " << verifier_health.message;
                if (!verifier_health.details.empty()) {
                    std::cerr << " - " << verifier_health.details;
                }
                std::cerr << std::endl;
            }
            if (verbose_cycle) {
                std::cerr << npuWorkerVerifierReport(worker_stats) << std::endl;
            }

            // ---- 更新 HealthSupervisor ----
            {
                auto& supervisor = context.health_supervisor;
                // 更新 NPU 温控数据
                supervisor.updateThermal(
                    context.thermal_manager.temperature(),
                    static_cast<int>(context.thermal_manager.level()),
                    context.thermal_manager.throttleFactor());

                // 更新推理指标（真实 NPU worker 完成/失败计数）
                const auto person =
                    aggregateTask(worker_stats, pipeline::InferenceTaskClass::Person);
                const auto ppe =
                    aggregateTask(worker_stats, pipeline::InferenceTaskClass::Ppe);
                const std::uint64_t total_attempts =
                    person.attempts + ppe.attempts;
                const std::uint64_t total_successes =
                    person.successes + ppe.successes;
                double avg_latency_ms = 0.0;
                if (total_successes > 0) {
                    const double weighted_us =
                        static_cast<double>(model_stats.average_us[0]) *
                            static_cast<double>(person.successes) +
                        static_cast<double>(model_stats.average_us[2]) *
                            static_cast<double>(ppe.successes);
                    avg_latency_ms = weighted_us /
                        static_cast<double>(total_successes) / 1000.0;
                }
                supervisor.updateInference(
                    npu_rates.total_fps,
                    avg_latency_ms,
                    std::max(model_stats.max_us[0], model_stats.max_us[2]) / 1000.0,
                    total_successes,
                    successRateFraction(total_attempts, total_successes));

                // 更新各路流状态
                for (std::size_t i = 0; i < context.external_rtsp_pipelines.size(); ++i) {
                    const auto& pipeline = context.external_rtsp_pipelines[i];
                    if (pipeline) {
                        monitoring::StreamHealth sh;
                        sh.stream_id = static_cast<pipeline::StreamId>(
                            static_cast<int>(pipeline::StreamId::Camera1) + i);
                        sh.active = true;
                        sh.queue_depth = pipeline->decodedQueueDepth();
                        sh.queue_limit = pipeline->decodedQueueLimit();
                        sh.dropped_frames = pipeline->decodedDropTotal();
                        sh.fps = pipeline->metrics().fps();
                        sh.inference_fps = npu_rates.stream_ifps[i];
                        sh.person_inferences = npuTaskStats(
                            worker_stats,
                            i,
                            pipeline::InferenceTaskClass::Person).successes;
                        sh.ppe_inferences = npuTaskStats(
                            worker_stats,
                            i,
                            pipeline::InferenceTaskClass::Ppe).successes;
                        supervisor.updateStreamHealth(i, sh);
                    }
                }

                // IMX415
                if (context.imx415_pipeline) {
                    monitoring::StreamHealth sh;
                    sh.stream_id = pipeline::StreamId::Imx415;
                    sh.active = context.imx415_pipeline->online();
                    sh.fps = context.imx415_pipeline->processedFps();
                    sh.inference_fps = npu_rates.stream_ifps[5];
                    sh.person_inferences = npuTaskStats(
                        worker_stats,
                        5,
                        pipeline::InferenceTaskClass::Person).successes;
                    sh.ppe_inferences = npuTaskStats(
                        worker_stats,
                        5,
                        pipeline::InferenceTaskClass::Ppe).successes;
                    supervisor.updateStreamHealth(5, sh);
                }

                // 执行健康检查
                health_report = supervisor.check();
                if (!health_report.overall.isHealthy() && verbose_cycle) {
                    std::cerr << "[Health] " << health_report.overall.message << std::endl;
                }
            }

            // ---- 采集各子系统运行时快照 ----
            const auto storage_stats = context.sqlite_store.runtimeStats();
	            const auto mqtt_stats = context.mqtt_uploader.statsSnapshot();
	            const int pending_upload = context.sqlite_store.pendingUploadCount();
	            const auto scheduler_stats = context.inference_scheduler
	                ? context.inference_scheduler->statsSnapshot()
	                : pipeline::InferenceSchedulerStats{};
	            const auto result_store_stats = context.result_store
	                ? context.result_store->statsSnapshot()
	                : pipeline::ResultStoreStats{};
	            const auto latency_metrics = context.frame_hub
	                ? context.frame_hub->getOverallLatencyMetrics()
	                : pipeline::FrameHub::AggregateLatencyMetrics{};
	            uint64_t external_frames = 0;
	            for (const auto& stream_pipeline : context.external_rtsp_pipelines) {
	                if (stream_pipeline) {
                    external_frames += stream_pipeline->metrics().frames_in.load(
                        std::memory_order_relaxed);
                }
            }
            const bool imx_online = context.imx415_pipeline && context.imx415_pipeline->online();
            const uint64_t imx_frames = context.imx415_pipeline
                ? context.imx415_pipeline->capturedFrames() : 0;

            // 采集板端综合状态（CPU / 内存 / 磁盘 / 网络）
            const auto board_status = context.board_status_collector.sample(
                external_frames, imx_online, imx_frames, model_stats.count,
                model_stats.last_us, model_stats.average_us, model_stats.max_us);

            // ---- 板端状态写入 SQLite 并通知 MQTT 上传器 ----
            if (context.storage_enabled && verbose_cycle) {
                context.sqlite_store.insertRawRecord(
                    "device_status", board_status.timestamp_ms, board_status.toJson());
                if (context.mqtt_enabled) context.mqtt_uploader.notifyNewData();
            }

            // ---- 构建运行时统计 JSON（所有子系统指标拼装为一个 JSON 对象） ----
            std::ostringstream stats_json;
            stats_json << "{\"type\":\"runtime_stats\",\"ts_ms\":"
                       << toUnixMs(std::chrono::system_clock::now()) << ',';

            // 温控段
            stats_json << "\"thermal\":{";
            stats_json << "\"temp\":" << context.thermal_manager.temperature() << ',';
            stats_json << "\"level\":" << static_cast<int>(context.thermal_manager.level()) << ',';
            stats_json << "\"throttle\":" << context.thermal_manager.throttleFactor();
            stats_json << "},";

            // 板端综合状态
            stats_json << "\"board\":" << board_status.toJson() << ',';

            // 存储统计
            stats_json << "\"storage\":{";
            stats_json << "\"pending_upload\":" << pending_upload << ',';
            stats_json << "\"last_flush_us\":" << storage_stats.last_flush_us << ',';
            stats_json << "\"flush_count\":" << storage_stats.flush_count << ',';
            stats_json << "\"flush_failures\":" << storage_stats.flush_failures << ',';
            stats_json << "\"mark_count\":" << storage_stats.mark_count << ',';
            stats_json << "\"queued_writes\":" << storage_stats.queued_writes << ',';
            stats_json << "\"queued_write_bytes\":"
                       << storage_stats.queued_write_bytes << ',';
            stats_json << "\"rejected_writes\":" << storage_stats.rejected_writes << ',';
            stats_json << "\"rejected_write_bytes\":"
                       << storage_stats.rejected_write_bytes;
            stats_json << "},";

            // MQTT 上报统计
            stats_json << "\"mqtt\":{";
            stats_json << "\"reconnect_attempts\":" << mqtt_stats.reconnect_attempts << ',';
            stats_json << "\"publish_success\":" << mqtt_stats.publish_success << ',';
            stats_json << "\"publish_failed\":" << mqtt_stats.publish_failed << ',';
            stats_json << "\"stream_info_success\":" << mqtt_stats.stream_info_success << ',';
            stats_json << "\"stream_info_failed\":" << mqtt_stats.stream_info_failed;
            stats_json << "},";

            const auto runtime_person =
                aggregateTask(worker_stats, pipeline::InferenceTaskClass::Person);
            const auto runtime_ppe =
                aggregateTask(worker_stats, pipeline::InferenceTaskClass::Ppe);
	            stats_json << "\"npu_worker\":{";
	            stats_json << "\"executed\":" << worker_stats.executed << ',';
            stats_json << "\"execution_failures\":"
                       << worker_stats.execution_failures << ',';
            stats_json << "\"executor_exceptions\":"
                       << worker_stats.executor_exceptions << ',';
            stats_json << "\"published\":" << worker_stats.published << ',';
            stats_json << "\"publish_rejections\":"
                       << worker_stats.publish_rejections << ',';
            stats_json << "\"person_attempts\":" << runtime_person.attempts << ',';
            stats_json << "\"person_successes\":" << runtime_person.successes << ',';
            stats_json << "\"ppe_attempts\":" << runtime_ppe.attempts << ',';
            stats_json << "\"ppe_successes\":" << runtime_ppe.successes << ',';
	            stats_json << "\"total_ifps\":" << npu_rates.total_fps;
	            stats_json << "},";

	            stats_json << "\"scheduler\":{";
	            stats_json << "\"depth\":" << scheduler_stats.current_depth << ',';
	            stats_json << "\"peak_depth\":" << scheduler_stats.peak_depth << ',';
	            stats_json << "\"capacity\":" << scheduler_stats.capacity << ',';
	            stats_json << "\"utilization_percent\":"
	                       << 100.0 * scheduler_stats.current_utilization << ',';
	            stats_json << "\"accepted\":" << scheduler_stats.accepted << ',';
	            stats_json << "\"taken\":" << scheduler_stats.taken << ',';
	            stats_json << "\"expired\":" << scheduler_stats.expired << ',';
	            stats_json << "\"replaced\":" << scheduler_stats.replacements << ',';
	            stats_json << "\"capacity_rejects\":"
	                       << scheduler_stats.capacity_rejections << ',';
	            stats_json << "\"utilization_rejects\":"
	                       << scheduler_stats.utilization_rejections << ',';
	            stats_json << "\"invalid_rejects\":"
	                       << scheduler_stats.invalid_rejections << ',';
	            stats_json << "\"stale_rejects\":"
	                       << scheduler_stats.stale_rejections;
	            stats_json << "},";

	            stats_json << "\"result_store\":{";
	            stats_json << "\"published\":" << result_store_stats.published << ',';
	            stats_json << "\"replacements\":"
	                       << result_store_stats.replacements << ',';
	            stats_json << "\"invalid_rejects\":"
	                       << result_store_stats.invalid_rejections << ',';
	            stats_json << "\"stale_rejects\":"
	                       << result_store_stats.stale_rejections << ',';
	            stats_json << "\"expired_rejects\":"
	                       << result_store_stats.expired_rejections << ',';
	            stats_json << "\"current\":" << result_store_stats.current << ',';
	            stats_json << "\"capacity\":" << result_store_stats.capacity;
	            stats_json << "},";

	            stats_json << "\"latency\":{";
	            appendRuntimeLatencyMetric(stats_json, "source_enc",
	                                       latency_metrics.source_enc, true);
	            appendRuntimeLatencyMetric(stats_json, "net_dec",
	                                       latency_metrics.net_dec, true);
	            appendRuntimeLatencyMetric(stats_json, "dec_to_select",
	                                       latency_metrics.dec_to_select, true);
	            appendRuntimeLatencyMetric(stats_json, "capture_to_select",
	                                       latency_metrics.capture_to_select, true);
	            appendRuntimeLatencyMetric(stats_json, "select_to_render",
	                                       latency_metrics.select_to_render, true);
	            appendRuntimeLatencyMetric(stats_json, "total_e2e",
	                                       latency_metrics.total_pipeline, false);
	            stats_json << "},";

	            // 推理分发器统计
	            stats_json << "\"inference_dispatch\":{";
            if (context.inference_dispatcher) {
                stats_json << "\"dropped\":" << context.inference_dispatcher->droppedCount() << ',';
                stats_json << "\"sample_ms\":" << context.inference_dispatcher->currentSampleMs();
            } else {
                stats_json << "\"dropped\":0,\"sample_ms\":0";
            }
            stats_json << "},";

            // 各视频管线实时指标
            stats_json << "\"pipelines\":{";
            bool first_pipeline = true;
            for (size_t i = 0; i < context.external_rtsp_pipelines.size(); ++i) {
                const std::string name = "camera" + std::to_string(i + 1);
                appendRtspStats(stats_json, name.c_str(),
                                context.external_rtsp_pipelines[i].get(),
                                i,
                                worker_stats,
                                npu_rates,
                                first_pipeline);
            }

            if (context.imx415_pipeline) {
                if (!first_pipeline) stats_json << ',';
                first_pipeline = false;
                stats_json << "\"imx415\":{";
                stats_json << "\"capture_frames\":" << context.imx415_pipeline->capturedFrames() << ',';
                stats_json << "\"dropped_frames\":" << context.imx415_pipeline->droppedFrames() << ',';
                stats_json << "\"processed_fps\":" << context.imx415_pipeline->processedFps() << ',';
                stats_json << "\"inference_fps\":" << npu_rates.stream_ifps[5] << ',';
                const auto& imx_person = npuTaskStats(
                    worker_stats,
                    5,
                    pipeline::InferenceTaskClass::Person);
                const auto& imx_ppe = npuTaskStats(
                    worker_stats,
                    5,
                    pipeline::InferenceTaskClass::Ppe);
                stats_json << "\"person_inference_count\":"
                           << imx_person.successes << ',';
                stats_json << "\"ppe_inference_count\":"
                           << imx_ppe.successes;
                stats_json << '}';
            }

            if (context.mosaic_pipeline) {
                if (!first_pipeline) stats_json << ',';
                stats_json << "\"mosaic\":{";
                stats_json << "\"output_fps\":" << context.mosaic_pipeline->outputFps() << ',';
                stats_json << "\"encoded_fps\":" << context.mosaic_pipeline->encodedFps() << ',';
                stats_json << "\"sent_fps\":" << context.mosaic_pipeline->sentFps() << ',';
                stats_json << "\"frame_age_ms\":" << context.mosaic_pipeline->lastFrameAgeMs() << ',';
                stats_json << "\"encoded_frames\":" << context.mosaic_pipeline->encodedFrames() << ',';
                stats_json << "\"sent_frames\":" << context.mosaic_pipeline->sentFrames() << ',';
                stats_json << "\"frame_drops\":" << context.mosaic_pipeline->droppedFrames() << ',';
                stats_json << "\"queue_drops\":" << context.mosaic_pipeline->queuedFrameDrops() << ',';
                stats_json << "\"processing_drops\":" << context.mosaic_pipeline->processingDrops() << ',';
                stats_json << "\"frame_queue_depth\":" << context.mosaic_pipeline->frameQueueDepth() << ',';
                stats_json << "\"rtsp_queue_depth\":" << context.mosaic_pipeline->rtspQueueDepth() << ',';
                stats_json << "\"rtsp_packet_drops\":" << context.mosaic_pipeline->droppedRtspPackets();
                stats_json << '}';
            }
            stats_json << "}}";

            if (verbose_cycle) {
                std::cout << "[RuntimeStats] " << stats_json.str() << std::endl;
            }

            // ---- 更新 MetricsCollector ----
            {
                auto& mc = context.metrics_collector;

                // 更新调度器统计
                if (context.inference_scheduler) {
                    auto sched_stats = context.inference_scheduler->statsSnapshot();
                    monitoring::SchedulerMetrics sm;
                    sm.accepted.store(sched_stats.accepted);
                    sm.replaced.store(sched_stats.replacements);
                    sm.taken.store(sched_stats.taken);
                    sm.expired.store(sched_stats.expired);
                    sm.capacity_rejects.store(sched_stats.capacity_rejections);
                    sm.current_depth.store(sched_stats.current_depth);
                    sm.capacity.store(sched_stats.capacity);
                    sm.utilization.store(sched_stats.current_utilization);
                    mc.updateSchedulerStats(sm);
                }

                // 更新解码器统计
                monitoring::DecoderMetrics dm;
                std::size_t total_queue_depth = 0, total_queue_limit = 0;
                std::uint64_t total_drop = 0;
                for (const auto& pipeline : context.external_rtsp_pipelines) {
                    if (pipeline) {
                        total_queue_depth += pipeline->decodedQueueDepth();
                        total_queue_limit += pipeline->decodedQueueLimit();
                        total_drop += pipeline->decodedDropTotal();
                    }
                }
                dm.queue_depth.store(total_queue_depth);
                dm.queue_limit.store(total_queue_limit);
                dm.drop_total.store(total_drop);
                mc.updateDecoderStats(dm);

                // 更新各路流统计
                for (std::size_t i = 0; i < context.external_rtsp_pipelines.size(); ++i) {
                    const auto& pipeline = context.external_rtsp_pipelines[i];
                    if (pipeline) {
                        mc.updateStreamStats(
                            i,
                            pipeline->metrics().fps(),
                            npu_rates.stream_ifps[i],
                            pipeline->decodedQueueDepth(),
                            pipeline->decodedQueueLimit(),
                            pipeline->decodedDropTotal(),
                            "online");
                    }
                }
                if (context.imx415_pipeline) {
                    mc.updateStreamStats(
                        5,
                        context.imx415_pipeline->processedFps(),
                        npu_rates.stream_ifps[5],
                        0, 0, 0,
                        context.imx415_pipeline->online() ? "online" : "offline");
                }

                // 更新帧统计
                std::uint64_t total_in = 0, total_proc = 0, total_drop_f = 0, total_sent = 0;
                for (const auto& pipeline : context.external_rtsp_pipelines) {
                    if (pipeline) {
                        total_in += pipeline->metrics().frames_in.load(std::memory_order_relaxed);
                        total_proc += pipeline->metrics().frames_processed.load(std::memory_order_relaxed);
                        total_drop_f += pipeline->metrics().frames_dropped.load(std::memory_order_relaxed);
                        total_sent += pipeline->metrics().frames_sent.load(std::memory_order_relaxed);
                    }
                }
                if (context.imx415_pipeline) {
                    total_in += context.imx415_pipeline->capturedFrames();
                    total_drop_f += context.imx415_pipeline->droppedFrames();
                }
                mc.updateFrameStats(total_in, total_proc, total_drop_f, total_sent);

                // 复制 HealthSupervisor 告警到 MetricsCollector
                if (!health_report.overall.isHealthy()) {
                    mc.addAlert(health_report.overall.message);
                }

                // The legacy MetricsCollector snapshot is not wired to the
                // central scheduler counters; write one authoritative board
                // metrics file to avoid transient all-zero monitor samples.
                writeBoardMetricsFile(
                    context,
                    model_stats,
                    worker_stats,
                    npu_rates,
                    board_status,
                    health_report);
            }
        }
    }

    // ---- 阶段 6：优雅退出 ----
    // 先关闭硬件看门狗（写魔术字符 'V'），再逆序释放各子系统
    closeWatchdog();
    AppInitializer::shutdown(context);

    return 0;
}
