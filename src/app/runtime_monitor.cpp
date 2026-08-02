/**
 * @file runtime_monitor.cpp
 * @brief RK3568 巡检机器人运行监控与优雅退出
 *
 * ## 模块职责
 *
 * 本模块是应用的运行时监控核心，负责：
 * - **生命周期管理**：串联各子系统（推理、视频管线、存储、MQTT）的初始化、运行、优雅退出
 * - **指标采集**：主循环每 1s 刷新指标快照，每 5s 输出重日志
 * - **硬件看门狗**：管理 /dev/watchdog 防止系统死锁
 * - **systemd 集成**：支持 Type=notify 协议实现服务状态上报
 *
 * ## 主循环调度
 *
 * | 周期 | 触发条件 | 执行内容 |
 * |------|----------|----------|
 * | 200ms | 固定睡眠 | 检查停止标志 |
 * | 1s | 5 x 200ms | 采集指标、刷新指标文件、更新健康状态、喂狗 |
 * | 5s | 25 x 200ms | 额外输出详细日志、NPU 验证报告、完整 JSON |
 *
 * @author RK3568 Robot Team
 * @version 1.0
 * @date 2024
 */

// =============================================================================
// C++ 标准库头文件
// =============================================================================
#include <atomic>      // std::atomic<bool> — 无锁线程间停止信号
#include <algorithm>   // std::max, std::min — 极值计算
#include <array>       // std::array — 固定大小数组
#include <chrono>      // system_clock / steady_clock / duration_cast — 时间戳与超时
#include <cstdlib>     // std::getenv — 读取环境变量
#include <cstdio>      // std::cerr, std::cout, std::snprintf — 标准输入输出
#include <csignal>     // std::signal — 注册信号处理函数
#include <cstring>     // std::strerror — errno 可读化
#include <iomanip>     // std::fixed, std::setprecision — 浮点数格式化
#include <sstream>     // std::ostringstream — 高效字符串拼接（JSON 构建）
#include <thread>      // std::this_thread::sleep_for — 定时休眠
#include <vector>      // std::vector — 动态数组

// =============================================================================
// POSIX / Linux 系统头文件
// =============================================================================
#include <fcntl.h>            // open() 的 O_WRONLY 等标志
#include <unistd.h>           // close(), write() — 文件操作
#include <sys/ioctl.h>        // ioctl() — 看门狗配置与喂狗
#include <linux/watchdog.h>   // WDIOC_SETTIMEOUT, WDIOC_KEEPALIVE 等 ioctl 命令码

// =============================================================================
// systemd sd_notify 集成
// =============================================================================
// Type=notify 模式要求服务主动上报状态，否则 systemd 认为服务未启动
// __has_include 是 C++17 编译期特性，用于检测头文件是否存在
#if __has_include(<systemd/sd-daemon.h>)
#include <systemd/sd-daemon.h>   // sd_notify() — 上报 READY/WATCHDOG 状态
#define HAVE_SD_NOTIFY 1         // 编译期标记：sd_notify 可用
#else
#define HAVE_SD_NOTIFY 0         // 编译期标记：sd_notify 不可用
#endif

// =============================================================================
// 项目内部头文件
// =============================================================================
#include "app/app_initializer.h"               // AppInitializer::shutdown() 优雅退出
#include "app/runtime_monitor.h"               // 本模块头文件
#include "config/ini_config.h"                 // INI 配置文件解析
#include "monitoring/board_status_collector.h" // 板端状态采集器
#include "monitoring/health_supervisor.h"      // 健康监控器
#include "monitoring/metrics_collector.h"      // 指标收集器和文件写入器

namespace { // 匿名命名空间 — 以下符号仅当前翻译单元（.cpp）内可见

// =============================================================================
// 全局变量区
// =============================================================================

/**
 * @brief 全局停止标志
 *
 * SIGINT/SIGTERM 信号处理器将其置为 true，主循环轮询此标志实现优雅退出。
 * 使用 atomic 确保多线程/信号处理上下文间的安全可见性。
 */
std::atomic<bool> g_stop{false};

/**
 * @brief 硬件看门狗文件描述符
 *
 * -1 表示未打开或不可用
 * 打开成功后会持续有效直到 closeWatchdog() 调用
 */
int g_watchdog_fd = -1;

// =============================================================================
// 信号处理区
// =============================================================================

/**
 * @brief 信号处理函数
 *
 * 仅设置原子标志，不在信号上下文中做任何重操作。
 * 这是信号处理的最佳实践，避免在信号处理器中调用非 async-signal-safe 函数。
 *
 * @param sig 触发信号编号（SIGINT 或 SIGTERM）
 *
 * @note 必须是全局或静态函数，不能是非静态成员函数
 */
void handleSignal(int) {
    g_stop.store(true); // 原子写，通知主循环优雅退出
}

// =============================================================================
// 硬件看门狗管理区
// =============================================================================

// 前向声明，closeWatchdog 需要在 openWatchdog 中调用
void closeWatchdog();

/**
 * @brief 打开看门狗设备并设置超时时间
 *
 * 看门狗是硬件定时器，如果不在超时前周期性喂狗，系统会被硬件复位。
 * 这是防止系统死锁的最后一道防线。
 *
 * @param device 看门狗设备路径，通常是 /dev/watchdog 或 /dev/watchdog0
 * @param requested_timeout 请求的超时时间（秒），实际超时时间取 max(5, requested)
 * @return bool 是否成功打开看门狗
 *
 * @note 调试/试运行阶段默认关闭，量产确认稳定后再启用
 */
bool openWatchdog(const char* device, int requested_timeout) {
    g_watchdog_fd = ::open(device, O_WRONLY); // 以只写方式打开看门狗设备
    if (g_watchdog_fd < 0) { // 打开失败（权限不足、设备不存在等）
        std::cerr << "[Watchdog] cannot open " << device << ": "
                  << std::strerror(errno) << std::endl;
        return false;
    }

    // 设置超时时间，最小为 5 秒避免过于敏感
    int timeout = std::max(5, requested_timeout);
    if (::ioctl(g_watchdog_fd, WDIOC_SETTIMEOUT, &timeout) < 0) {
        // 设置超时失败，尝试继续但记录警告
        std::cerr << "[Watchdog] cannot set timeout: " << std::strerror(errno) << std::endl;
        closeWatchdog(); // 清理已打开的文件描述符
        return false;
    }
    std::cout << "[Watchdog] opened " << device << " timeout=" << timeout << "s" << std::endl;
    return true;
}

/**
 * @brief 喂狗 — 通知看门狗驱动系统仍在正常运行
 *
 * 驱动内部维护倒计时，必须在超时前调用此函数重置计时器。
 * 当前每 1 秒调用一次（在主循环的 5 x 200ms 周期内）
 *
 * @note 如果看门狗未打开（g_watchdog_fd < 0），此函数不做任何操作
 */
void kickWatchdog() {
    if (g_watchdog_fd >= 0) { // 检查看门狗是否已打开
        ::ioctl(g_watchdog_fd, WDIOC_KEEPALIVE, nullptr); // 发送心跳
    }
}

/**
 * @brief 安全关闭看门狗
 *
 * 写入魔术字符 'V' 通知驱动这是正常关闭，避免意外复位。
 * 这是 Linux 看门狗驱动的标准关闭协议。
 *
 * @note 必须在系统正常退出前调用，否则可能被视为异常崩溃
 */
void closeWatchdog() {
    if (g_watchdog_fd >= 0) {
        ::write(g_watchdog_fd, "V", 1); // 'V' 字符告知驱动"这是正常关机"
        ::close(g_watchdog_fd);          // 关闭文件描述符
        g_watchdog_fd = -1;              // 重置状态
    }
}

// =============================================================================
// 时间工具区
// =============================================================================

/**
 * @brief 将 time_point 转换为 Unix 毫秒时间戳
 *
 * @param tp 输入的时钟时间点（system_clock）
 * @return std::int64_t Unix 纪元以来的毫秒数
 *
 * @note 使用 system_clock 确保时间戳与日历时间对应
 */
std::int64_t toUnixMs(std::chrono::system_clock::time_point tp) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               tp.time_since_epoch())
        .count();
}

// =============================================================================
// 统计数据结构体
// =============================================================================

/**
 * @brief 任务统计聚合结构
 *
 * 聚合多个流/任务的推理统计，便于计算总计和成功率。
 */
struct TaskAggregate {
    std::uint64_t attempts = 0;          // 总尝试次数
    std::uint64_t successes = 0;         // 成功次数
    std::uint64_t failures = 0;          // 失败次数
    std::uint64_t published = 0;         // 已发布（MQTT 上报）次数
    std::uint64_t publish_rejections = 0; // MQTT 发布被拒绝次数
};

/**
 * @brief NPU 速率快照结构
 *
 * 记录当前时刻各流的 FPS（帧每秒）统计。
 */
struct NpuRateSnapshot {
    std::array<double, pipeline::kStreamCount> stream_ifps{}; // 各流的推理 FPS
    double person_fps = 0.0;    // 所有流的 Person 检测总 FPS
    double ppe_fps = 0.0;      // 所有流的 PPE 检测总 FPS
    double total_fps = 0.0;    // 总 FPS（所有任务类型）
};

// =============================================================================
// 统计计算辅助函数
// =============================================================================

/**
 * @brief 返回无效的任务统计索引值
 *
 * 用于表示查询错误或越界访问。
 */
constexpr std::size_t invalidTaskStatsIndex() {
    return pipeline::kNpuInferenceTaskStatsCount; // 数组大小作为哨兵值
}

/**
 * @brief 计算指定流和任务类型在一维数组中的索引
 *
 * Worker 统计中的 task_stats 是一维数组，需要通过计算得到偏移。
 * 索引公式：stream_index * kInferenceTaskClassesPerStream + task_offset
 *
 * @param stream_index 流索引 [0, kStreamCount)
 * @param task_class 推理任务类型（Person/PPE/Fire 等）
 * @return std::size_t 在 task_stats 数组中的索引，无效则返回 invalidTaskStatsIndex()
 *
 * @note 任务类型减 1 是因为枚举值通常从 1 开始（0 为 Unknown 或 None）
 */
std::size_t taskStatsIndex(
    std::size_t stream_index,
    pipeline::InferenceTaskClass task_class) {
    // 边界检查：流索引和任务类型有效性
    if (stream_index >= pipeline::kStreamCount ||
        !pipeline::isValidInferenceTaskClass(task_class)) {
        return invalidTaskStatsIndex(); // 无效参数
    }
    const auto task_offset = static_cast<std::size_t>(task_class) - 1; // 任务类型偏移
    if (task_offset >= pipeline::kInferenceTaskClassesPerStream) {
        return invalidTaskStatsIndex(); // 偏移越界
    }
    // 计算一维数组索引
    return stream_index * pipeline::kInferenceTaskClassesPerStream + task_offset;
}

/**
 * @brief 获取指定流和任务类型的统计引用
 *
 * @param stats Worker 统计引用
 * @param stream_index 流索引
 * @param task_class 任务类型
 * @return const pipeline::NpuInferenceTaskStats& 统计引用，失败时返回空结构
 */
const pipeline::NpuInferenceTaskStats& npuTaskStats(
    const pipeline::NpuInferenceWorkerStats& stats,
    std::size_t stream_index,
    pipeline::InferenceTaskClass task_class) {
    static const pipeline::NpuInferenceTaskStats empty{}; // 空结构用于返回
    const auto idx = taskStatsIndex(stream_index, task_class); // 计算索引
    if (idx >= stats.task_stats.size()) return empty; // 越界检查
    return stats.task_stats[idx];
}

/**
 * @brief 聚合指定任务类型在所有流上的统计
 *
 * @param stats Worker 统计引用
 * @param task_class 任务类型
 * @return TaskAggregate 聚合后的统计
 */
TaskAggregate aggregateTask(
    const pipeline::NpuInferenceWorkerStats& stats,
    pipeline::InferenceTaskClass task_class) {
    TaskAggregate aggregate; // 初始化为零
    for (std::size_t i = 0; i < pipeline::kStreamCount; ++i) {
        const auto& task = npuTaskStats(stats, i, task_class); // 获取单流统计
        // 累加到聚合结构
        aggregate.attempts += task.attempts;
        aggregate.successes += task.successes;
        aggregate.failures += task.failures;
        aggregate.published += task.published;
        aggregate.publish_rejections += task.publish_rejections;
    }
    return aggregate;
}

/**
 * @brief 获取指定流上 Person + PPE 任务的固定推理成功次数
 *
 * 固定任务是指每次都会执行的必选推理（如 Person 检测）。
 * 与条件触发任务（如 Fire 检测）相对。
 *
 * @param stats Worker 统计引用
 * @param stream_index 流索引
 * @return std::uint64_t Person + PPE 成功次数之和
 */
std::uint64_t fixedTaskSuccessesForStream(
    const pipeline::NpuInferenceWorkerStats& stats,
    std::size_t stream_index) {
    return npuTaskStats(
               stats, stream_index, pipeline::InferenceTaskClass::Person).successes +
           npuTaskStats(
               stats, stream_index, pipeline::InferenceTaskClass::Ppe).successes;
}

/**
 * @brief 获取指定流上最早完成时间（纳秒）
 *
 * 用于计算从首次成功到当前时间的累积速率。
 *
 * @param stats Worker 统计引用
 * @param stream_index 流索引
 * @return std::int64_t 最早完成时间戳（纳秒），无则返回 0
 */
std::int64_t earliestFirstCompletedNsForStream(
    const pipeline::NpuInferenceWorkerStats& stats,
    std::size_t stream_index) {
    std::int64_t earliest = 0; // 初始为无
    // 遍历 Person 和 PPE 任务，找最早的 first_completed_ns
    for (const auto task_class : {pipeline::InferenceTaskClass::Person,
                                  pipeline::InferenceTaskClass::Ppe}) {
        const auto first =
            npuTaskStats(stats, stream_index, task_class).first_completed_ns;
        if (first <= 0) continue; // 忽略无效值
        earliest = earliest == 0 ? first : std::min(earliest, first); // 取最小值
    }
    return earliest;
}

/**
 * @brief 获取指定任务类型在所有流上的最早完成时间
 *
 * @param stats Worker 统计引用
 * @param task_class 任务类型
 * @return std::int64_t 最早完成时间戳（纳秒），无则返回 0
 */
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

/**
 * @brief 从首次完成时间计算累积速率
 *
 * 用于启动初期（还没有差分速率数据时）估算 FPS。
 *
 * @param count 当前成功次数
 * @param first_completed_ns 首次成功时间戳（纳秒）
 * @param now_ns 当前时间戳（纳秒）
 * @return double 计算得到的 FPS，时间过短（<0.5s）返回 0.0
 */
double cumulativeRateFromFirstCompletion(
    std::uint64_t count,
    std::int64_t first_completed_ns,
    std::int64_t now_ns) {
    // 参数有效性检查
    if (count == 0 ||
        first_completed_ns <= 0 ||
        now_ns <= first_completed_ns) {
        return 0.0;
    }
    // 计算经过的秒数
    const double seconds =
        static_cast<double>(now_ns - first_completed_ns) / 1000000000.0;
    // 时间过短（<0.5s）返回 0 避免抖动
    return seconds >= 0.5 ? static_cast<double>(count) / seconds : 0.0;
}

// =============================================================================
// 延迟统计辅助函数
// =============================================================================

/**
 * @brief 计算平均延迟（毫秒）
 *
 * @param stats 延迟统计结构
 * @return double 平均延迟（毫秒），无数据返回 0.0
 */
double latencyAvgMs(const pipeline::FrameHub::LatencyMetricStats& stats) {
    return stats.count > 0 ? stats.avg_us / 1000.0 : 0.0;
}

/**
 * @brief 计算最大延迟（毫秒）
 *
 * @param stats 延迟统计结构
 * @return double 最大延迟（毫秒），无数据返回 0.0
 */
double latencyMaxMs(const pipeline::FrameHub::LatencyMetricStats& stats) {
    return stats.count > 0 ? stats.max_us / 1000.0 : 0.0;
}

/**
 * @brief 获取上次延迟（毫秒）
 *
 * @param stats 延迟统计结构
 * @return double 上次延迟（毫秒），无数据返回 0.0
 */
double latencyLastMs(const pipeline::FrameHub::LatencyMetricStats& stats) {
    return stats.count > 0 ? stats.last_us / 1000.0 : 0.0;
}

/**
 * @brief 向 JSON 流追加延迟指标
 *
 * @param oss 输出流引用
 * @param key JSON 键名
 * @param stats 延迟统计结构
 * @param comma 是否追加逗号（最后一个字段为 false）
 */
void appendRuntimeLatencyMetric(
    std::ostringstream& oss,
    const char* key,
    const pipeline::FrameHub::LatencyMetricStats& stats,
    bool comma) {
    oss << "\"" << key << "\":{";       // 键名
    oss << "\"avg_ms\":" << latencyAvgMs(stats) << ',';  // 平均延迟
    oss << "\"max_ms\":" << latencyMaxMs(stats) << ',';  // 最大延迟
    oss << "\"last_ms\":" << latencyLastMs(stats) << ','; // 上次延迟
    oss << "\"count\":" << stats.count;  // 样本数
    oss << '}';
    if (comma) oss << ',';               // 非末字段追加逗号
}

// =============================================================================
// 成功率计算函数
// =============================================================================

/**
 * @brief 计算成功率百分比
 *
 * @param attempts 总尝试次数
 * @param successes 成功次数
 * @return double 成功率（0.0 ~ 100.0），无尝试返回 0.0
 */
double successRatePercent(std::uint64_t attempts, std::uint64_t successes) {
    return attempts > 0
        ? 100.0 * static_cast<double>(successes) / static_cast<double>(attempts)
        : 0.0;
}

/**
 * @brief 计算成功率（小数形式）
 *
 * @param attempts 总尝试次数
 * @param successes 成功次数
 * @return float 成功率（0.0 ~ 1.0），无尝试返回 1.0（避免除零）
 */
float successRateFraction(std::uint64_t attempts, std::uint64_t successes) {
    return attempts > 0
        ? static_cast<float>(static_cast<double>(successes) /
                             static_cast<double>(attempts))
        : 1.0f; // 返回 1.0 避免后续除零
}

// =============================================================================
// NPU 速率计算
// =============================================================================

/**
 * @brief 计算 NPU 推理速率（FPS）
 *
 * 使用差分计算：本次计数值 - 上次计数值 / 时间差
 * 首次调用时使用累积速率估算（从 first_completed 到现在）
 *
 * @param stats Worker 统计引用
 * @return NpuRateSnapshot 速率快照（各流 FPS + 总 FPS）
 *
 * @note 使用静态变量保存上次状态，实现差分计算
 */
NpuRateSnapshot calculateNpuRates(
    const pipeline::NpuInferenceWorkerStats& stats) {
    // 上次快照（静态保持，跨调用）
    static std::array<std::uint64_t, pipeline::kStreamCount> previous_stream_success{};
    static std::uint64_t previous_person_success = 0;
    static std::uint64_t previous_ppe_success = 0;
    static std::int64_t previous_ns = 0;

    // 获取当前时间戳（纳秒）
    const auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    // 获取 Person 和 PPE 聚合统计
    const auto person = aggregateTask(stats, pipeline::InferenceTaskClass::Person);
    const auto ppe = aggregateTask(stats, pipeline::InferenceTaskClass::Ppe);

    NpuRateSnapshot snapshot; // 初始化快照
    const bool has_previous_window = previous_ns > 0 && now_ns > previous_ns; // 首次无历史数据

    if (has_previous_window) {
        // 有历史数据：使用差分计算
        const double seconds =
            static_cast<double>(now_ns - previous_ns) / 1000000000.0;
        if (seconds > 0.0) {
            // 计算各流 FPS
            for (std::size_t i = 0; i < pipeline::kStreamCount; ++i) {
                const auto current = fixedTaskSuccessesForStream(stats, i);
                snapshot.stream_ifps[i] =
                    current >= previous_stream_success[i]
                        ? static_cast<double>(current - previous_stream_success[i]) / seconds
                        : 0.0; // 计数器回绕保护
                snapshot.total_fps += snapshot.stream_ifps[i];
            }
            // 计算总 Person/PPE FPS
            snapshot.person_fps = person.successes >= previous_person_success
                ? static_cast<double>(person.successes - previous_person_success) / seconds
                : 0.0;
            snapshot.ppe_fps = ppe.successes >= previous_ppe_success
                ? static_cast<double>(ppe.successes - previous_ppe_success) / seconds
                : 0.0;
        }
    } else {
        // 无历史数据：使用累积速率估算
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

    // 保存当前快照供下次差分计算
    for (std::size_t i = 0; i < pipeline::kStreamCount; ++i) {
        previous_stream_success[i] = fixedTaskSuccessesForStream(stats, i);
    }
    previous_person_success = person.successes;
    previous_ppe_success = ppe.successes;
    previous_ns = now_ns;

    return snapshot;
}

// =============================================================================
// 健康级别和显示名称
// =============================================================================

/**
 * @brief 将 HealthLevel 枚举转换为字符串
 *
 * @param level 健康级别枚举
 * @return const char* 对应字符串（healthy/warning/critical/unknown）
 */
const char* healthLevelName(monitoring::HealthLevel level) {
    switch (level) {
        case monitoring::HealthLevel::Healthy: return "healthy";
        case monitoring::HealthLevel::Warning: return "warning";
        case monitoring::HealthLevel::Critical: return "critical";
        case monitoring::HealthLevel::Unknown:
        default: return "unknown";
    }
}

/**
 * @brief 获取流的显示名称
 *
 * @param stream_index 流索引
 * @return const char* 显示名称（Camera1~Camera5, IMX415 或 Invalid）
 */
const char* streamDisplayName(std::size_t stream_index) {
    static constexpr std::array<const char*, pipeline::kStreamCount> kNames{{
        "Camera1", "Camera2", "Camera3", "Camera4", "Camera5", "IMX415"
    }};
    return stream_index < kNames.size() ? kNames[stream_index] : "Invalid";
}

// =============================================================================
// JSON 工具函数
// =============================================================================

/**
 * @brief JSON 字符串转义
 *
 * 转义特殊字符：\\ \" \n \r \t
 *
 * @param value 输入字符串
 * @return std::string 转义后的字符串
 */
std::string jsonEscape(const std::string& value) {
    std::ostringstream escaped;
    for (const char ch : value) {
        switch (ch) {
            case '\\': escaped << "\\\\"; break; // 反斜杠
            case '"': escaped << "\\\""; break; // 双引号
            case '\n': escaped << "\\n"; break; // 换行
            case '\r': escaped << "\\r"; break; // 回车
            case '\t': escaped << "\\t"; break; // Tab
            default: escaped << ch; break;
        }
    }
    return escaped.str();
}

/**
 * @brief 追加 JSON 字符串数组
 *
 * @param oss 输出流引用
 * @param values 字符串数组
 */
void appendJsonStringArray(
    std::ostringstream& oss,
    const std::vector<std::string>& values) {
    oss << '['; // 数组开始
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i > 0) oss << ','; // 非首元素追加逗号
        oss << '"' << jsonEscape(values[i]) << '"'; // 转义并包裹引号
    }
    oss << ']'; // 数组结束
}

// =============================================================================
// NPU Worker 验证
// =============================================================================

/**
 * @brief NPU Worker 验证结果结构
 */
struct NpuWorkerVerification {
    bool healthy = true;      // 是否健康
    std::string message;      // 健康状态描述
    std::string details;     // 详细问题描述
};

/**
 * @brief 验证 NPU Worker 统计的健康状态
 *
 * 检查项：
 * - 是否有执行记录
 * - 所有流是否有 Person/PPE 成功
 * - 成功率是否低于阈值（80%）
 *
 * @param stats Worker 统计引用
 * @return NpuWorkerVerification 验证结果
 */
NpuWorkerVerification verifyNpuWorkerStats(
    const pipeline::NpuInferenceWorkerStats& stats) {
    NpuWorkerVerification result;
    std::ostringstream details; // 详细信息流
    bool all_healthy = true;
    std::size_t streams_without_fixed_success = 0; // 缺少固定任务成功的流数
    std::size_t low_success_tasks = 0;             // 低成功率任务数

    // 遍历所有流检查统计
    for (std::size_t i = 0; i < pipeline::kStreamCount; ++i) {
        const auto& person =
            npuTaskStats(stats, i, pipeline::InferenceTaskClass::Person);
        const auto& ppe =
            npuTaskStats(stats, i, pipeline::InferenceTaskClass::Ppe);

        // 检查是否缺少固定任务成功
        if (person.successes == 0 || ppe.successes == 0) {
            ++streams_without_fixed_success;
            all_healthy = false;
            details << streamDisplayName(i) << " fixed_success(person="
                    << person.successes << ", ppe=" << ppe.successes << ") ";
        }
        // 检查 Person 成功率（仅在有一定样本后）
        if (person.attempts > 100 &&
            successRatePercent(person.attempts, person.successes) < 80.0) {
            ++low_success_tasks;
            all_healthy = false;
            details << streamDisplayName(i) << " person_success="
                    << static_cast<int>(
                           successRatePercent(person.attempts, person.successes))
                    << "% ";
        }
        // 检查 PPE 成功率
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

    // 综合判断并设置消息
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

/**
 * @brief 生成 NPU Worker 验证报告字符串
 *
 * @param stats Worker 统计引用
 * @return std::string 格式化的报告文本
 */
std::string npuWorkerVerifierReport(
    const pipeline::NpuInferenceWorkerStats& stats) {
    std::ostringstream oss;
    oss << "=== Six Stream NPU Worker Verifier ===\n";

    // 聚合统计
    TaskAggregate person_total;
    TaskAggregate ppe_total;
    for (std::size_t i = 0; i < pipeline::kStreamCount; ++i) {
        const auto& person =
            npuTaskStats(stats, i, pipeline::InferenceTaskClass::Person);
        const auto& ppe =
            npuTaskStats(stats, i, pipeline::InferenceTaskClass::Ppe);

        // 累加到总计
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

        // 打印单流统计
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

    // 打印分隔线和总计
    oss << "---------------------------------\n";
    oss << "Total: Person=" << person_total.attempts
        << "(s=" << person_total.successes
        << ", f=" << person_total.failures
        << ", p=" << person_total.published << ")"
        << " | PPE=" << ppe_total.attempts
        << "(s=" << ppe_total.successes
        << ", f=" << ppe_total.failures
        << ", p=" << ppe_total.published << ")\n";

    // 打印健康状态
    const auto health = verifyNpuWorkerStats(stats);
    oss << "Health: " << (health.healthy ? "OK" : "WARNING")
        << " - " << health.message;
    if (!health.details.empty()) {
        oss << "\nDetails: " << health.details;
    }
    return oss.str();
}

// =============================================================================
// RTSP 管线运行时统计
// =============================================================================

/**
 * @brief 向 JSON 流追加 RTSP 管线统计
 *
 * 将 VisibleRtspPipeline 指标序列化为 JSON 片段，包含：
 * - 管线基础指标（FPS、帧计数、丢帧）
 * - 解码器状态（队列深度、丢帧、描述符池）
 * - MPP 缓冲使用
 * - NPU 推理统计（Person/PPE）
 *
 * @param oss 输出 JSON 构建器（引用传递，直接追加）
 * @param name 管线名称（用作 JSON key）
 * @param pipeline 管线指针（nullptr 则跳过）
 * @param stream_index 流索引（用于关联 NPU 统计）
 * @param worker_stats NPU Worker 统计引用
 * @param npu_rates NPU 速率快照
 * @param first 是否为第一个管线（用于控制 JSON 逗号），调用后会被置 false
 */
void appendRtspStats(std::ostringstream& oss,
                     const char* name,
                     const pipeline::VisibleRtspPipeline* pipeline,
                     std::size_t stream_index,
                     const pipeline::NpuInferenceWorkerStats& worker_stats,
                     const NpuRateSnapshot& npu_rates,
                     bool& first) {
    if (!pipeline) return; // 空指针跳过

    if (!first) oss << ','; // 非首项追加逗号分隔符
    first = false;

    // 获取管线统计
    const auto stats = pipeline->getStats();
    const auto& metrics = stats.pipeline;

    // 管线基础指标
    oss << '"' << name << "\":{";
    oss << "\"fps\":" << metrics.fps << ',';
    oss << "\"frames_in\":" << metrics.frames_in << ',';
    oss << "\"frames_processed\":" << metrics.frames_processed << ',';
    oss << "\"frames_dropped\":" << metrics.frames_dropped << ',';
    oss << "\"frames_sent\":" << metrics.frames_sent << ',';

    // 解码器队列状态
    oss << "\"decode_queue_depth\":" << stats.decoder.ready_queue.depth << ',';
    oss << "\"decode_queue_limit\":" << stats.decoder.ready_queue.capacity << ',';

    // 解码器丢帧统计
    oss << "\"decode_drop_total\":" << stats.decoder.dropped_total() << ',';
    oss << "\"decode_latency_drop_total\":" << stats.decoder.dropped_latency << ',';

    // 解码器描述符池状态
    oss << "\"decode_descriptor_capacity\":" << stats.decoder.descriptor_pool.capacity << ',';
    oss << "\"decode_descriptor_in_use\":" << stats.decoder.descriptor_pool.in_use << ',';
    oss << "\"decode_descriptor_high_watermark\":"
        << stats.decoder.descriptor_pool.high_watermark << ',';
    oss << "\"decode_descriptor_exhausted_total\":"
        << stats.decoder.descriptor_pool.exhausted_count << ',';

    // MPP 缓冲使用状态
    oss << "\"mpp_buffer_usage_bytes\":" << stats.decoder.buffer.usage_bytes << ',';
    oss << "\"mpp_buffer_frame_size_bytes\":"
        << stats.decoder.buffer.frame_size_bytes << ',';
    oss << "\"mpp_buffer_limit\":" << stats.decoder.buffer.frame_limit << ',';
    oss << "\"mpp_allocated_buffer_estimate\":"
        << stats.decoder.buffer.allocated_frames << ',';

    // 解码就绪延迟
    oss << "\"decode_ready_age_ms\":" << stats.decoder_ready_age_ms << ',';

    // NPU 推理统计（Person 和 PPE）
    const auto& person =
        npuTaskStats(worker_stats, stream_index, pipeline::InferenceTaskClass::Person);
    const auto& ppe =
        npuTaskStats(worker_stats, stream_index, pipeline::InferenceTaskClass::Ppe);

    // 推理相关指标
    oss << "\"last_infer_us\":" << metrics.last_inference_us << ',';
    oss << "\"inference_fps\":"
        << (stream_index < npu_rates.stream_ifps.size()
                ? npu_rates.stream_ifps[stream_index]
                : 0.0) << ',';

    // Person 任务统计
    oss << "\"person_inference_count\":" << person.successes << ',';
    oss << "\"person_attempts\":" << person.attempts << ',';
    oss << "\"person_failures\":" << person.failures << ',';
    oss << "\"person_published\":" << person.published << ',';
    oss << "\"person_publish_rejections\":"
        << person.publish_rejections << ',';

    // PPE 任务统计
    oss << "\"ppe_inference_count\":" << ppe.successes << ',';
    oss << "\"ppe_attempts\":" << ppe.attempts << ',';
    oss << "\"ppe_failures\":" << ppe.failures << ',';
    oss << "\"ppe_published\":" << ppe.published << ',';
    oss << "\"ppe_publish_rejections\":"
        << ppe.publish_rejections << ',';

    oss << "\"last_total_us\":" << metrics.last_total_us; // 末字段无逗号
    oss << '}';
}

// =============================================================================
// 指标文件写入
// =============================================================================

/**
 * @brief 写入板端指标文件
 *
 * 将各子系统的运行时指标聚合为一个 JSON 文件，供 Qt 界面和诊断脚本读取。
 * 文件路径由 MetricsFileWriter 决定（通常为 /tmp/rk3568_app_metrics.json）
 *
 * @param context 应用上下文引用
 * @param model_stats 推理服务模型统计
 * @param worker_stats NPU Worker 统计
 * @param npu_rates NPU 速率快照
 * @param board_status 板端状态快照
 * @param health_report 健康检查报告
 *
 * @note 使用 MetricsFileWriter::write() 确保原子性和错误处理
 */
void writeBoardMetricsFile(
    const AppContext& context,
    const pipeline::InferenceService::ModelRuntimeStats& model_stats,
    const pipeline::NpuInferenceWorkerStats& worker_stats,
    const NpuRateSnapshot& npu_rates,
    const monitoring::BoardStatusSnapshot& board_status,
    const monitoring::HealthReport& health_report) {

    // 获取各子系统统计快照（安全空指针检查）
    const auto scheduler_stats = context.inference_scheduler
        ? context.inference_scheduler->statsSnapshot()
        : pipeline::InferenceSchedulerStats{};
    const auto result_store_stats = context.result_store
        ? context.result_store->statsSnapshot()
        : pipeline::ResultStoreStats{};
    const auto mqtt_stats = context.mqtt_uploader.statsSnapshot();

    // 聚合 Person 和 PPE 统计
    const auto person_total =
        aggregateTask(worker_stats, pipeline::InferenceTaskClass::Person);
    const auto ppe_total =
        aggregateTask(worker_stats, pipeline::InferenceTaskClass::Ppe);
    const double person_success_rate =
        successRatePercent(person_total.attempts, person_total.successes);
    const double ppe_success_rate =
        successRatePercent(ppe_total.attempts, ppe_total.successes);

    // 获取帧延迟统计
    const auto latency_metrics = context.frame_hub
        ? context.frame_hub->getOverallLatencyMetrics()
        : pipeline::FrameHub::AggregateLatencyMetrics{};
    std::array<pipeline::FrameHub::AggregateLatencyMetrics, pipeline::kStreamCount>
        stream_latency_metrics{};
    if (context.frame_hub) {
        for (std::size_t i = 0; i < pipeline::kStreamCount; ++i) {
            context.frame_hub->getLatencyMetrics(
                static_cast<pipeline::FrameSource>(i),
                stream_latency_metrics[i]);
        }
    }

    // 获取 IMX415 和 Mosaic 统计
    const auto imx_stats = context.imx415_pipeline
        ? context.imx415_pipeline->getStats()
        : pipeline::V4l2CameraStatsSnapshot{};
    const auto mosaic_stats = context.mosaic_pipeline
        ? context.mosaic_pipeline->getStats()
        : pipeline::MosaicStreamStatsSnapshot{};

    // 开始构建 JSON
    std::ostringstream oss;
    // 延迟统计 lambda（避免重复代码）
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

    // 聚合外部 RTSP 管线统计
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
        const auto stats = pipeline->getStats();
        frames_in += stats.pipeline.frames_in;
        frames_processed += stats.pipeline.frames_processed;
        frames_dropped += stats.pipeline.frames_dropped;
        decode_drops += stats.decoder.dropped_total();
        decode_queue_depth += stats.decoder.ready_queue.depth;
        decode_queue_limit += stats.decoder.ready_queue.capacity;
        descriptor_in_use += stats.decoder.descriptor_pool.in_use;
        descriptor_capacity += stats.decoder.descriptor_pool.capacity;
        descriptor_peak += stats.decoder.descriptor_pool.high_watermark;
        descriptor_exhausted +=
            stats.decoder.descriptor_pool.exhausted_count;
        mpp_buffer_usage += stats.decoder.buffer.usage_bytes;
    }
    // 加上 IMX415 采集帧
    if (context.imx415_pipeline) {
        frames_in += imx_stats.captured_frames;
        frames_dropped += imx_stats.dropped_frames;
    }

    const std::uint64_t frames_sent = mosaic_stats.media.sent_frames; // Mosaic 发送帧数
    // 计算利用率百分比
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
        static_cast<double>(mpp_buffer_usage) / 1024.0 / 1024.0; // 字节转 MiB

    // ========== JSON 头部 ==========
    oss << "{\n";
    oss << "  \"timestamp_ms\": "
        << std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count()
        << ",\n"; // Unix 时间戳（毫秒）
    oss << "  \"monotonic_ms\": "
        << std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count()
        << ",\n"; // 单调时钟（用于计算时间差）

    // ========== 推理延迟统计 ==========
    oss << std::fixed << std::setprecision(2);
    oss << "  \"person_avg_latency_ms\": " << model_stats.average_us[0] / 1000.0 << ",\n";
    oss << "  \"person_p99_latency_ms\": " << model_stats.max_us[0] / 1000.0 << ",\n";
    oss << "  \"ppe_avg_latency_ms\": " << model_stats.average_us[2] / 1000.0 << ",\n";
    oss << "  \"ppe_p99_latency_ms\": " << model_stats.max_us[2] / 1000.0 << ",\n";
    oss << "  \"decode_avg_latency_ms\": 0.00,\n";   // 预留字段
    oss << "  \"preprocess_avg_latency_ms\": 0.00,\n"; // 预留字段
    oss << "  \"total_avg_latency_ms\": "
        << avg_ms(latency_metrics.total_pipeline) << ",\n"; // 端到端平均延迟

    // ========== 推理计数和速率 ==========
    oss << "  \"person_count\": " << person_total.successes << ",\n";
    oss << "  \"ppe_count\": " << ppe_total.successes << ",\n";
    oss << "  \"person_fps\": " << npu_rates.person_fps << ",\n";
    oss << "  \"ppe_fps\": " << npu_rates.ppe_fps << ",\n";
    oss << "  \"npu_total_fps\": " << npu_rates.total_fps << ",\n";

    // ========== 推理成功率 ==========
    oss << std::setprecision(1);
    oss << "  \"person_success_rate\": " << person_success_rate << ",\n";
    oss << "  \"ppe_success_rate\": " << ppe_success_rate << ",\n";

    // ========== 推理耗时（微秒） ==========
    oss << std::setprecision(0);
    oss << "  \"person_infer_us\": " << model_stats.last_us[0] << ",\n";
    oss << "  \"coco_infer_us\": " << model_stats.last_us[0] << ",\n";
    oss << "  \"ppe_infer_us\": " << model_stats.last_us[2] << ",\n";
    oss << "  \"coco_avg_us\": " << model_stats.average_us[0] << ",\n";
    oss << "  \"coco_max_us\": " << model_stats.max_us[0] << ",\n";
    oss << "  \"ppe_avg_us\": " << model_stats.average_us[2] << ",\n";
    oss << "  \"ppe_max_us\": " << model_stats.max_us[2] << ",\n";
    oss << "  \"fire_infer_us\": " << model_stats.last_us[1] << ",\n";

    // ========== NPU Worker 统计 ==========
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

    // ========== 调度器统计 ==========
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

    // ========== 结果存储统计 ==========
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

    // ========== 帧统计 ==========
    oss << std::setprecision(0);
    oss << "  \"frames_in\": " << frames_in << ",\n";
    oss << "  \"frames_processed\": " << frames_processed << ",\n";
    oss << "  \"frames_dropped\": " << frames_dropped << ",\n";
    oss << "  \"frames_sent\": " << frames_sent << ",\n";

    // ========== 板端硬件状态 ==========
    oss << std::setprecision(1);
    oss << "  \"cpu_usage_percent\": " << board_status.cpu_usage_percent << ",\n";
    oss << "  \"memory_usage_percent\": "
        << board_status.memory_usage_percent << ",\n";
    oss << std::setprecision(0);
    oss << "  \"memory_used_bytes\": "
        << board_status.memory_used_bytes << ",\n";
    oss << std::setprecision(1);
    oss << "  \"disk_usage_percent\": "
        << board_status.disk_usage_percent << ",\n";
    oss << std::setprecision(0);
    oss << "  \"process_rss_kb\": " << board_status.process_rss_kb << ",\n";
    oss << "  \"process_pss_kb\": " << board_status.process_pss_kb << ",\n";
    oss << "  \"dmabuf_buffer_count\": "
        << board_status.dmabuf_buffer_count << ",\n";
    oss << "  \"dmabuf_total_mib\": "
        << board_status.dmabuf_total_bytes / 1024.0 / 1024.0 << ",\n";
    oss << "  \"cma_total_kb\": " << board_status.cma_total_kb << ",\n";
    oss << "  \"cma_free_kb\": " << board_status.cma_free_kb << ",\n";

    // ========== 网络状态 ==========
    oss << "  \"network_online\": "
        << (board_status.network_online ? "true" : "false") << ",\n";
    oss << "  \"network_rx_mib\": "
        << board_status.network_rx_bytes / 1024.0 / 1024.0 << ",\n";
    oss << "  \"network_tx_mib\": "
        << board_status.network_tx_bytes / 1024.0 / 1024.0 << ",\n";

    // ========== 延迟指标 ==========
    append_latency("source_enc", latency_metrics.source_enc, true);
    append_latency("net_dec", latency_metrics.net_dec, true);
    append_latency("dec_to_select", latency_metrics.dec_to_select, true);
    append_latency("capture_to_select", latency_metrics.capture_to_select, true);
    append_latency("select_to_render", latency_metrics.select_to_render, true);
    append_latency("total_e2e", latency_metrics.total_pipeline, true);

    // ========== 解码器队列状态 ==========
    oss << std::setprecision(0);
    oss << "  \"decode_queue_depth\": " << decode_queue_depth << ",\n";
    oss << "  \"decode_queue_limit\": " << decode_queue_limit << ",\n";
    oss << std::setprecision(1);
    oss << "  \"decode_queue_utilization\": "
        << decode_queue_utilization << ",\n";
    oss << std::setprecision(0);
    oss << "  \"decode_drop_total\": " << decode_drops << ",\n";
    oss << "  \"descriptor_in_use\": " << descriptor_in_use << ",\n";
    oss << "  \"descriptor_capacity\": " << descriptor_capacity << ",\n";
    oss << std::setprecision(1);
    oss << "  \"descriptor_utilization\": "
        << descriptor_utilization << ",\n";
    oss << std::setprecision(0);
    oss << "  \"descriptor_peak\": " << descriptor_peak << ",\n";
    oss << "  \"descriptor_exhausted\": " << descriptor_exhausted << ",\n";
    oss << "  \"mpp_buffer_usage\": " << mpp_buffer_usage << ",\n";
    oss << std::setprecision(2);
    oss << "  \"mpp_buffer_mib\": " << mpp_buffer_mib << ",\n";

    // ========== Mosaic 管线统计 ==========
    if (context.mosaic_pipeline) {
        oss << std::setprecision(1);
        oss << "  \"mosaic_output_fps\": "
            << mosaic_stats.output_fps << ",\n";
        oss << "  \"mosaic_encoded_fps\": "
            << mosaic_stats.media.encoded_fps << ",\n";
        oss << "  \"mosaic_sent_fps\": "
            << mosaic_stats.media.sent_fps << ",\n";
        oss << std::setprecision(0);
        oss << "  \"mosaic_frame_age_ms\": "
            << mosaic_stats.media.last_frame_age_ms << ",\n";
        oss << "  \"mosaic_frame_queue_depth\": "
            << mosaic_stats.media.frame_queue.depth << ",\n";
        oss << "  \"mosaic_rtsp_queue_depth\": "
            << mosaic_stats.media.rtsp_queue.depth << ",\n";
        oss << "  \"mosaic_frame_drops\": "
            << mosaic_stats.media.dropped_frames() << ",\n";
        oss << "  \"mosaic_rtsp_packet_drops\": "
            << mosaic_stats.media.rtsp_queue.exhausted_count << ",\n";
    } else {
        // Mosaic 未启用时填充默认值
        oss << "  \"mosaic_output_fps\": 0,\n";
        oss << "  \"mosaic_encoded_fps\": 0,\n";
        oss << "  \"mosaic_sent_fps\": 0,\n";
        oss << "  \"mosaic_frame_age_ms\": 0,\n";
        oss << "  \"mosaic_frame_queue_depth\": 0,\n";
        oss << "  \"mosaic_rtsp_queue_depth\": 0,\n";
        oss << "  \"mosaic_frame_drops\": 0,\n";
        oss << "  \"mosaic_rtsp_packet_drops\": 0,\n";
    }

    // ========== 健康状态 ==========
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

    // ========== NPU Worker 嵌套对象 ==========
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

    // ========== Scheduler 嵌套对象 ==========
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

    // ========== Result Store 嵌套对象 ==========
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

    // ========== MQTT 嵌套对象 ==========
    oss << "  \"mqtt\": {";
    oss << "\"enabled\": " << (mqtt_stats.enabled ? "true" : "false") << ", ";
    oss << "\"connected\": " << (mqtt_stats.connected ? "true" : "false") << ", ";
    oss << "\"disabled_due_missing_local_broker\": "
        << (mqtt_stats.disabled_due_missing_local_broker ? "true" : "false") << ", ";
    oss << "\"reconnect_attempts\": " << mqtt_stats.reconnect_attempts << ", ";
    oss << "\"publish_success\": " << mqtt_stats.publish_success << ", ";
    oss << "\"publish_failed\": " << mqtt_stats.publish_failed << ", ";
    oss << "\"stream_info_success\": " << mqtt_stats.stream_info_success << ", ";
    oss << "\"stream_info_failed\": " << mqtt_stats.stream_info_failed;
    oss << "},\n";

    // ========== Latency 嵌套对象 ==========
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

    // ========== Pipelines 嵌套对象 ==========
    oss << "  \"pipelines\": {";
    bool first_nested_pipeline = true;
    // 外部 RTSP 管线（Camera1 ~ Camera5）
    for (size_t i = 0; i < context.external_rtsp_pipelines.size(); ++i) {
        const std::string name = "camera" + std::to_string(i + 1);
        appendRtspStats(oss, name.c_str(),
                        context.external_rtsp_pipelines[i].get(),
                        i,
                        worker_stats,
                        npu_rates,
                        first_nested_pipeline);
    }
    // IMX415 管线
    if (context.imx415_pipeline) {
        if (!first_nested_pipeline) oss << ',';
        first_nested_pipeline = false;
        const auto& imx_person = npuTaskStats(
            worker_stats, 5, pipeline::InferenceTaskClass::Person);
        const auto& imx_ppe = npuTaskStats(
            worker_stats, 5, pipeline::InferenceTaskClass::Ppe);
        oss << "\"imx415\":{";
        oss << "\"capture_frames\":" << imx_stats.captured_frames << ',';
        oss << "\"dropped_frames\":" << imx_stats.dropped_frames << ',';
        oss << "\"processed_fps\":" << imx_stats.processed_fps << ',';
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
    // Mosaic 管线
    if (context.mosaic_pipeline) {
        if (!first_nested_pipeline) oss << ',';
        oss << "\"mosaic\":{";
        oss << "\"output_fps\":" << mosaic_stats.output_fps << ',';
        oss << "\"encoded_fps\":" << mosaic_stats.media.encoded_fps << ',';
        oss << "\"sent_fps\":" << mosaic_stats.media.sent_fps << ',';
        oss << "\"frame_age_ms\":" << mosaic_stats.media.last_frame_age_ms << ',';
        oss << "\"encoded_frames\":" << mosaic_stats.media.encoded_frames << ',';
        oss << "\"sent_frames\":" << mosaic_stats.media.sent_frames << ',';
        oss << "\"frame_drops\":" << mosaic_stats.media.dropped_frames() << ',';
        oss << "\"queue_drops\":"
            << mosaic_stats.media.frame_queue.exhausted_count << ',';
        oss << "\"processing_drops\":" << mosaic_stats.media.processing_drops << ',';
        oss << "\"frame_queue_depth\":" << mosaic_stats.media.frame_queue.depth << ',';
        oss << "\"rtsp_queue_depth\":" << mosaic_stats.media.rtsp_queue.depth << ',';
        oss << "\"rtsp_packet_drops\":"
            << mosaic_stats.media.rtsp_queue.exhausted_count;
        oss << '}';
    }
    oss << "},\n";

    // ========== 各流独立统计 ==========
    for (std::size_t i = 0; i < pipeline::kStreamCount; ++i) {
        double fps = 0.0;
        double infer_fps = 0.0;
        std::size_t queue_depth = 0;
        std::uint64_t dropped = 0;
        std::string status = "offline";

        // 获取对应管线的统计
        if (i < context.external_rtsp_pipelines.size() &&
            context.external_rtsp_pipelines[i]) {
            const auto& pipeline = context.external_rtsp_pipelines[i];
            const auto stats = pipeline->getStats();
            fps = stats.pipeline.fps;
            infer_fps = npu_rates.stream_ifps[i];
            queue_depth = stats.decoder.ready_queue.depth;
            dropped = stats.decoder.dropped_total();
            status = fps > 0.01 ? "online" : "offline"; // FPS > 0.01 视为在线
        } else if (i == 5 && context.imx415_pipeline) {
            // IMX415 流（索引 5）
            fps = imx_stats.processed_fps;
            infer_fps = npu_rates.stream_ifps[i];
            queue_depth = imx_stats.latest_frame.depth;
            dropped = imx_stats.dropped_frames;
            status = imx_stats.online ? "online" : "offline";
        }

        // 获取 NPU 推理统计
        const auto& person =
            npuTaskStats(worker_stats, i, pipeline::InferenceTaskClass::Person);
        const auto& ppe =
            npuTaskStats(worker_stats, i, pipeline::InferenceTaskClass::Ppe);

        // 输出各流统计
        oss << "  \"stream_" << (i + 1) << "_fps\": " << std::fixed << std::setprecision(2) << fps << ",\n";
        oss << "  \"stream_" << (i + 1) << "_infer_fps\": " << infer_fps << ",\n";
        oss << "  \"stream_" << (i + 1) << "_e2e_ms\": "
            << last_ms(stream_latency_metrics[i].total_pipeline) << ",\n";
        oss << "  \"stream_" << (i + 1) << "_e2e_avg_ms\": "
            << avg_ms(stream_latency_metrics[i].total_pipeline) << ",\n";
        oss << "  \"stream_" << (i + 1) << "_e2e_max_ms\": "
            << max_ms(stream_latency_metrics[i].total_pipeline) << ",\n";
        oss << "  \"stream_" << (i + 1) << "_e2e_count\": "
            << stream_latency_metrics[i].total_pipeline.count << ",\n";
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
        oss << "  \"stream_" << (i + 1) << "_status\": \"" << status << "\""; // 末字段无逗号
        if (i + 1 < pipeline::kStreamCount) oss << ',';
        oss << "\n";
    }

    // ========== JSON 结束 ==========
    oss << "}\n";

    // 写入文件
    if (!monitoring::MetricsFileWriter::write(oss.str())) {
        std::cerr << "[Metrics] Failed to write board metrics file" << std::endl;
    }
}

} // namespace

// =============================================================================
// 应用运行阶段：看门狗、健康监控、指标输出与优雅退出
// =============================================================================

/**
 * @brief 应用运行时监控主入口
 *
 * 启动并运行应用主循环，直到收到 SIGINT/SIGTERM 信号或发生致命错误。
 * 主循环负责：
 * - 硬件看门狗心跳
 * - systemd 状态上报
 * - 各子系统指标采集和输出
 * - 健康状态监控和告警
 *
 * @param context 应用运行期上下文引用
 * @return int 退出码（0 = 正常）
 */
int app::runRuntimeMonitor(AppContext& context) {

    // =========================================================================
    // 阶段 1：看门狗初始化
    // =========================================================================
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

    // =========================================================================
    // 阶段 2：通知 systemd 服务就绪
    // =========================================================================
    // Type=notify 模式要求服务主动上报 READY，否则 systemd 认为服务未启动
#if HAVE_SD_NOTIFY
    sd_notify(0, "READY=1");
    std::cout << "[Main] sd_notify(READY=1) sent" << std::endl;
#endif

    // =========================================================================
    // 阶段 3：注册信号处理器
    // =========================================================================
    std::signal(SIGINT, handleSignal);   // Ctrl+C / docker stop
    std::signal(SIGTERM, handleSignal);  // kill <pid> 默认信号

    // =========================================================================
    // 阶段 4：主循环
    // =========================================================================
    // 每 200ms 检查停止标志；每 1s 刷新指标文件，每 5s 输出重日志
    int tick = 0;        // 200ms 周期计数器（5 个 tick = 1s）
    int metrics_cycle = 0; // 1s 周期计数器（5 个 cycle = 5s）
    while (!g_stop.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200)); // 固定睡眠周期
        tick++;

        // 每 1 秒（5 x 200ms）执行一次指标采集和刷新
        if (tick >= 5) {
            tick = 0; // 重置计数器
            const bool verbose_cycle = (++metrics_cycle % 5) == 0; // 每 5 个 1s 输出一次详细信息
            kickWatchdog(); // 硬件看门狗心跳

            // =================================================================
            // 采集推理统计（在 HealthSupervisor 更新前提前获取）
            // =================================================================
            const auto model_stats = context.inference_service
                ? context.inference_service->statsSnapshot()
                : pipeline::InferenceService::ModelRuntimeStats{};
            const auto worker_stats = context.inference_worker
                ? context.inference_worker->statsSnapshot()
                : pipeline::NpuInferenceWorkerStats{};
            const auto npu_rates = calculateNpuRates(worker_stats);
            const auto imx_stats = context.imx415_pipeline
                ? context.imx415_pipeline->getStats()
                : pipeline::V4l2CameraStatsSnapshot{};
            const auto mosaic_stats = context.mosaic_pipeline
                ? context.mosaic_pipeline->getStats()
                : pipeline::MosaicStreamStatsSnapshot{};
            monitoring::HealthReport health_report;
            std::uint64_t external_frames = 0;
            for (const auto& stream_pipeline : context.external_rtsp_pipelines) {
                if (stream_pipeline) {
                    external_frames +=
                        stream_pipeline->getStats().pipeline.frames_in;
                }
            }

            // 采集板端硬件状态
            const auto board_status = context.board_status_collector.sample(
                external_frames, imx_stats.online, imx_stats.captured_frames,
                model_stats.count,
                model_stats.last_us, model_stats.average_us, model_stats.max_us);

            // systemd watchdog 心跳（与硬件 watchdog 同周期）
#if HAVE_SD_NOTIFY
            sd_notify(0, "WATCHDOG=1");
#endif

            // =================================================================
            // 打印各管线指标摘要（每 5 秒一次）
            // =================================================================
            if (verbose_cycle) {
                for (const auto& stream_pipeline : context.external_rtsp_pipelines) {
                    if (stream_pipeline) stream_pipeline->dumpMetrics();
                }
            }

            // =================================================================
            // NPU 温度与节流状态（每 5 秒一次）
            // =================================================================
            if (verbose_cycle) {
                std::cerr << "[Thermal] NPU temp=" << context.thermal_manager.temperature()
                          << "°C level=" << static_cast<int>(context.thermal_manager.level())
                          << " throttle=" << context.thermal_manager.throttleFactor()
                          << std::endl;
            }

            // =================================================================
            // 六路 NPU 完成统计验证（每 5 秒一次）
            // =================================================================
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

            // =================================================================
            // 更新 HealthSupervisor
            // =================================================================
            {
                auto& supervisor = context.health_supervisor;

                // 更新 NPU 温控数据
                supervisor.updateThermal(
                    context.thermal_manager.temperature(),
                    static_cast<int>(context.thermal_manager.level()),
                    context.thermal_manager.throttleFactor());

                // 更新 CPU 内存状态
                supervisor.updateCpu(board_status.cpu_usage_percent);
                supervisor.updateMemory(
                    board_status.memory_usage_percent,
                    board_status.memory_used_bytes);

                // 更新推理指标（真实 NPU worker 完成/失败计数）
                const auto person =
                    aggregateTask(worker_stats, pipeline::InferenceTaskClass::Person);
                const auto ppe =
                    aggregateTask(worker_stats, pipeline::InferenceTaskClass::Ppe);
                const std::uint64_t total_attempts =
                    person.attempts + ppe.attempts;
                const std::uint64_t total_successes =
                    person.successes + ppe.successes;

                // 计算加权平均延迟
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

                // 更新推理健康指标
                supervisor.updateInference(
                    npu_rates.total_fps,
                    avg_latency_ms,
                    std::max(model_stats.max_us[0], model_stats.max_us[2]) / 1000.0,
                    total_successes,
                    successRateFraction(total_attempts, total_successes));

                // 更新各路流状态（外部 RTSP 流）
                for (std::size_t i = 0; i < context.external_rtsp_pipelines.size(); ++i) {
                    const auto& pipeline = context.external_rtsp_pipelines[i];
                    if (pipeline) {
                        const auto stream_stats = pipeline->getStats();
                        monitoring::StreamHealth sh;
                        sh.stream_id = static_cast<pipeline::StreamId>(
                            static_cast<int>(pipeline::StreamId::Camera1) + i);
                        sh.fps = stream_stats.pipeline.fps;
                        sh.active = sh.fps > 0.01;
                        sh.queue_depth =
                            stream_stats.decoder.ready_queue.depth;
                        sh.queue_limit =
                            stream_stats.decoder.ready_queue.capacity;
                        sh.dropped_frames =
                            stream_stats.decoder.dropped_total();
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

                // 更新 IMX415 流状态
                if (context.imx415_pipeline) {
                    monitoring::StreamHealth sh;
                    sh.stream_id = pipeline::StreamId::Imx415;
                    sh.active = imx_stats.online;
                    sh.fps = imx_stats.processed_fps;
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

                // 执行健康检查，生成告警报告
                health_report = supervisor.check();
                if (!health_report.overall.isHealthy() && verbose_cycle) {
                    std::cerr << "[Health] " << health_report.overall.message << std::endl;
                }
            }

            // =================================================================
            // 采集各子系统运行时快照
            // =================================================================
            const auto mqtt_stats = context.mqtt_uploader.statsSnapshot();
            const auto scheduler_stats = context.inference_scheduler
                ? context.inference_scheduler->statsSnapshot()
                : pipeline::InferenceSchedulerStats{};
            const auto result_store_stats = context.result_store
                ? context.result_store->statsSnapshot()
                : pipeline::ResultStoreStats{};
            const auto latency_metrics = context.frame_hub
                ? context.frame_hub->getOverallLatencyMetrics()
                : pipeline::FrameHub::AggregateLatencyMetrics{};

            // =================================================================
            // 构建运行时统计 JSON（所有子系统指标拼装为一个 JSON 对象）
            // =================================================================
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

            // MQTT 上报统计
            stats_json << "\"mqtt\":{";
            stats_json << "\"reconnect_attempts\":" << mqtt_stats.reconnect_attempts << ',';
            stats_json << "\"publish_success\":" << mqtt_stats.publish_success << ',';
            stats_json << "\"publish_failed\":" << mqtt_stats.publish_failed << ',';
            stats_json << "\"stream_info_success\":" << mqtt_stats.stream_info_success << ',';
            stats_json << "\"stream_info_failed\":" << mqtt_stats.stream_info_failed << ',';
            stats_json << "\"enabled\":" << (mqtt_stats.enabled ? "true" : "false") << ',';
            stats_json << "\"connected\":" << (mqtt_stats.connected ? "true" : "false") << ',';
            stats_json << "\"disabled_due_missing_local_broker\":"
                       << (mqtt_stats.disabled_due_missing_local_broker ? "true" : "false");
            stats_json << "},";

            // NPU Worker 统计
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

            // 调度器统计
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

            // 结果存储统计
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

            // 延迟统计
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

            // IMX415 管线
            if (context.imx415_pipeline) {
                if (!first_pipeline) stats_json << ',';
                first_pipeline = false;
                stats_json << "\"imx415\":{";
                stats_json << "\"capture_frames\":" << imx_stats.captured_frames << ',';
                stats_json << "\"dropped_frames\":" << imx_stats.dropped_frames << ',';
                stats_json << "\"processed_fps\":" << imx_stats.processed_fps << ',';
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

            // Mosaic 管线
            if (context.mosaic_pipeline) {
                if (!first_pipeline) stats_json << ',';
                stats_json << "\"mosaic\":{";
                stats_json << "\"output_fps\":" << mosaic_stats.output_fps << ',';
                stats_json << "\"encoded_fps\":" << mosaic_stats.media.encoded_fps << ',';
                stats_json << "\"sent_fps\":" << mosaic_stats.media.sent_fps << ',';
                stats_json << "\"frame_age_ms\":" << mosaic_stats.media.last_frame_age_ms << ',';
                stats_json << "\"encoded_frames\":" << mosaic_stats.media.encoded_frames << ',';
                stats_json << "\"sent_frames\":" << mosaic_stats.media.sent_frames << ',';
                stats_json << "\"frame_drops\":" << mosaic_stats.media.dropped_frames() << ',';
                stats_json << "\"queue_drops\":"
                           << mosaic_stats.media.frame_queue.exhausted_count << ',';
                stats_json << "\"processing_drops\":"
                           << mosaic_stats.media.processing_drops << ',';
                stats_json << "\"frame_queue_depth\":"
                           << mosaic_stats.media.frame_queue.depth << ',';
                stats_json << "\"rtsp_queue_depth\":"
                           << mosaic_stats.media.rtsp_queue.depth << ',';
                stats_json << "\"rtsp_packet_drops\":"
                           << mosaic_stats.media.rtsp_queue.exhausted_count;
                stats_json << '}';
            }
            stats_json << "}}"; // 关闭 pipelines 和外层对象

            // 输出运行时统计（每 5 秒一次）
            if (verbose_cycle) {
                std::cout << "[RuntimeStats] " << stats_json.str() << std::endl;
            }

            // =================================================================
            // 写入板端指标文件（Qt 界面和诊断脚本共用）
            // =================================================================
            writeBoardMetricsFile(
                context,
                model_stats,
                worker_stats,
                npu_rates,
                board_status,
                health_report);
        }
    }

    // =========================================================================
    // 阶段 5：优雅退出
    // =========================================================================
    // 先关闭硬件看门狗（写魔术字符 'V'），再逆序释放各子系统
    closeWatchdog();
    AppInitializer::shutdown(context);

    return 0; // 正常退出
}
