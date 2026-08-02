/**
 * @file health_supervisor.cpp
 * @brief 统一健康监控系统实现
 *
 * 核心功能：
 * - 收集各子系统上报的指标数据
 * - 根据阈值评估健康状态
 * - 生成综合健康报告
 * - 触发告警回调
 */

#include "monitoring/health_supervisor.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <sstream>

namespace monitoring {

namespace {

/**
 * @brief 格式化速率值为字符串
 *
 * 将浮点数值格式化为固定小数位数的字符串，用于日志输出。
 * 使用固定小数格式，保证数值的可读性和对齐。
 *
 * @param value 要格式化的浮点数值
 * @return std::string 格式化后的字符串（如 "12.3"）
 */
std::string formatRate(double value) {
    std::ostringstream oss;
    oss.setf(std::ios::fixed);                // 设置定点格式（不用科学计数法）
    oss.precision(1);                         // 保留 1 位小数
    oss << value;                             // 将浮点数写入流
    return oss.str();                         // 返回格式化后的字符串
}

}  // namespace

/**
 * @brief 将健康报告转换为可读字符串
 *
 * 生成格式化的多行文本报告，便于：
 * - 日志记录
 * - 控制台输出
 * - 调试分析
 *
 * @return std::string 格式化的报告文本
 */
std::string HealthReport::toString() const {
    std::ostringstream oss;  // 字符串输出流，用于构建报告文本

    // ========== 报告头部 ==========
    oss << "=== Health Report ===" << std::endl;  // 报告标题
    oss << "Timestamp: " << timestamp_ms << std::endl;  // 报告时间戳

    // ========== 整体状态 ==========
    oss << "Overall: ";  // 整体状态标签
    switch (overall.level) {
        // 根据健康等级输出对应的文字描述
        case HealthLevel::Healthy: oss << "HEALTHY"; break;    // 健康
        case HealthLevel::Warning: oss << "WARNING"; break;   // 警告
        case HealthLevel::Critical: oss << "CRITICAL"; break; // 严重
        default: oss << "UNKNOWN"; break;                      // 未知
    }
    if (!overall.message.empty()) {              // 如果有详细消息
        oss << " - " << overall.message;         // 追加到状态描述后
    }
    oss << std::endl;                             // 结束行

    // ========== 系统指标 ==========
    oss << "--- System ---" << std::endl;         // 系统指标 section 标题
    // NPU 温控信息：温度、节流等级、节流因子
    oss << "NPU: " << system.npu_temperature << "°C (level=" << system.thermal_level
        << ", throttle=" << system.throttle_factor << ")" << std::endl;
    // 内存信息：使用率、已用空间（MB）
    oss << "Memory: " << system.memory_usage_percent << "% ("
        << (system.memory_used_bytes / 1024 / 1024) << "MB used)" << std::endl;
    // CPU 使用率
    oss << "CPU: " << system.cpu_usage_percent << "%" << std::endl;

    // ========== 推理指标 ==========
    oss << "--- Inference ---" << std::endl;      // 推理指标 section 标题
    oss << "FPS: " << inference.inference_fps << std::endl;  // 推理吞吐量
    // 延迟信息：平均延迟、最大延迟
    oss << "Latency: avg=" << inference.average_latency_ms << "ms, max=" << inference.max_latency_ms << "ms" << std::endl;
    // 成功率（转换为百分比）
    oss << "Success rate: " << (inference.success_rate * 100) << "%" << std::endl;

    // ========== 各路流状态 ==========
    oss << "--- Streams ---" << std::endl;         // 流状态 section 标题
    const char* stream_names[] = {"Camera1", "Camera2", "Camera3", "Camera4", "Camera5", "IMX415"};  // 流名称映射
    for (std::size_t i = 0; i < 6; ++i) {         // 遍历 6 路视频流
        const auto& s = streams[i];              // 获取当前流的状态
        // 跳过无效且非活跃的流（未配置的流）
        if (s.stream_id == pipeline::StreamId::Invalid && !s.active) continue;

        // 输出流的关键指标：帧率、推理帧率、队列深度、丢帧数、推理统计
        oss << stream_names[i] << ": "
            << "fps=" << s.fps << ", infer_fps=" << s.inference_fps  // 输入帧率和推理帧率
            << ", queue=" << s.queue_depth << "/" << s.queue_limit   // 队列深度/上限
            << ", dropped=" << s.dropped_frames                      // 累计丢帧数
            << ", person=" << s.person_inferences                     // Person 模型推理次数
            << ", ppe=" << s.ppe_inferences                          // PPE 模型推理次数
            << std::endl;
    }

    // ========== 警告列表 ==========
    if (!overall.warnings.empty()) {              // 如果有警告信息
        oss << "--- Warnings ---" << std::endl;    // 警告 section 标题
        for (const auto& w : overall.warnings) {  // 遍历所有警告
            oss << "  " << w << std::endl;        // 缩进输出每条警告
        }
    }

    // ========== 严重问题列表 ==========
    if (!overall.criticals.empty()) {             // 如果有严重问题
        oss << "--- Critical Issues ---" << std::endl;  // 严重问题 section 标题
        for (const auto& c : overall.criticals) {  // 遍历所有严重问题
            oss << "  " << c << std::endl;        // 缩进输出每个问题
        }
    }

    return oss.str();  // 返回构建完成的报告字符串
}

/**
 * @brief 评估当前系统健康状态
 *
 * 遍历所有收集到的指标数据，与预设阈值比较，
 * 生成包含警告和严重问题列表的健康状态。
 *
 * @return HealthStatus 评估后的健康状态对象
 */
HealthStatus HealthSupervisor::evaluateHealth() {
    HealthStatus status;  // 创建空状态对象

    // 获取当前时间戳（毫秒，从 Unix epoch 起）
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    status.timestamp_ms = now_ms;  // 记录评估时间

    // ========== 检查 NPU 温度 ==========
    // 严重阈值：温度 >= npu_temp_critical（如 75°C）
    if (system_metrics_.npu_temperature >= thresholds_.npu_temp_critical) {
        // 添加严重问题：NPU 温度严重超标
        status.criticals.push_back("NPU temperature critical: " +
            std::to_string(static_cast<int>(system_metrics_.npu_temperature)) + "°C");
    }
    // 警告阈值：温度 >= npu_temp_warning（如 60°C）
    else if (system_metrics_.npu_temperature >= thresholds_.npu_temp_warning) {
        // 添加警告：NPU 温度升高
        status.warnings.push_back("NPU temperature elevated: " +
            std::to_string(static_cast<int>(system_metrics_.npu_temperature)) + "°C");
    }

    // ========== 检查内存使用率 ==========
    // 严重阈值：内存使用率 >= memory_critical（如 95%）
    if (system_metrics_.memory_usage_percent >= thresholds_.memory_critical) {
        // 添加严重问题：内存使用率严重超标
        status.criticals.push_back("Memory usage critical: " +
            std::to_string(static_cast<int>(system_metrics_.memory_usage_percent)) + "%");
    }
    // 警告阈值：内存使用率 >= memory_warning（如 80%）
    else if (system_metrics_.memory_usage_percent >= thresholds_.memory_warning) {
        // 添加警告：内存使用率较高
        status.warnings.push_back("Memory usage high: " +
            std::to_string(static_cast<int>(system_metrics_.memory_usage_percent)) + "%");
    }

    // ========== 检查推理延迟 ==========
    // 严重阈值：平均延迟 >= latency_critical_ms（如 500ms）
    if (inference_metrics_.average_latency_ms >= thresholds_.latency_critical_ms) {
        // 添加严重问题：推理延迟严重超标
        status.criticals.push_back("Inference latency critical: " +
            std::to_string(static_cast<int>(inference_metrics_.average_latency_ms)) + "ms");
    }
    // 警告阈值：平均延迟 >= latency_warning_ms（如 200ms）
    else if (inference_metrics_.average_latency_ms >= thresholds_.latency_warning_ms) {
        // 添加警告：推理延迟升高
        status.warnings.push_back("Inference latency elevated: " +
            std::to_string(static_cast<int>(inference_metrics_.average_latency_ms)) + "ms");
    }

    // ========== 检查推理成功率 ==========
    // 只有在指标数据可用且有有效推理记录时才检查成功率
    // 严重阈值：成功率 < success_rate_critical（如 < 50%）
    if (inference_metrics_.metrics_available &&
        inference_metrics_.total_inferences > 0 &&  // 至少有推理记录
        inference_metrics_.success_rate < thresholds_.success_rate_critical) {
        // 添加严重问题：推理成功率严重偏低
        status.criticals.push_back("Inference success rate critical: " +
            std::to_string(static_cast<int>(inference_metrics_.success_rate * 100)) + "%");
    }
    // 警告阈值：成功率 < success_rate_warning（如 < 80%）
    else if (inference_metrics_.metrics_available &&
               inference_metrics_.total_inferences > 0 &&
               inference_metrics_.success_rate < thresholds_.success_rate_warning) {
        // 添加警告：推理成功率偏低
        status.warnings.push_back("Inference success rate low: " +
            std::to_string(static_cast<int>(inference_metrics_.success_rate * 100)) + "%");
    }

    // ========== 检查各路视频流 ==========
    for (std::size_t i = 0; i < 6; ++i) {         // 遍历 6 路视频流
        const auto& s = streams_[i];              // 获取当前流的健康状态
        if (s.stream_id == pipeline::StreamId::Invalid) continue;  // 跳过无效流

        // 检查队列深度
        if (s.queue_limit > 0) {                  // 只有在队列有上限时才检查
            const float queue_ratio = static_cast<float>(s.queue_depth) / s.queue_limit;  // 计算队列使用比例
            // 严重阈值：队列使用率 >= queue_depth_critical（如 90%）
            if (queue_ratio >= thresholds_.queue_depth_critical) {
                status.criticals.push_back("Stream " + std::to_string(i + 1) +  // 流编号从 1 开始
                    " queue critical: " + std::to_string(s.queue_depth) + "/" +
                    std::to_string(s.queue_limit));
            }
            // 警告阈值：队列使用率 >= queue_depth_warning（如 70%）
            else if (queue_ratio >= thresholds_.queue_depth_warning) {
                status.warnings.push_back("Stream " + std::to_string(i + 1) +
                    " queue high: " + std::to_string(s.queue_depth) + "/" +
                    std::to_string(s.queue_limit));
            }
        }

        // 计算并检查丢帧率
        const double drop_rate =                  // 获取当前丢帧率（帧/秒）
            updateStreamDropRate(i, s.dropped_frames, now_ms);
        // 严重阈值：丢帧率 >= stream_drop_rate_critical_fps（如 >= 5 fps）
        if (drop_rate >= thresholds_.stream_drop_rate_critical_fps) {
            status.criticals.push_back("Stream " + std::to_string(i + 1) +
                " frame drop rate critical: " + formatRate(drop_rate) +  // 格式化丢帧率
                " fps (total=" + std::to_string(s.dropped_frames) + ")");  // 显示累计丢帧数
        }
        // 警告阈值：丢帧率 >= stream_drop_rate_warning_fps（如 >= 1 fps）
        else if (drop_rate >= thresholds_.stream_drop_rate_warning_fps) {
            status.warnings.push_back("Stream " + std::to_string(i + 1) +
                " frame drop rate high: " + formatRate(drop_rate) +
                " fps (total=" + std::to_string(s.dropped_frames) + ")");
        }

        // 检查流是否活跃
        if (s.active) {
            // 如果流活跃但没有 Person 推理完成，可能是 NPU 处理异常
            if (s.person_inferences == 0) {
                status.warnings.push_back("Stream " + std::to_string(i + 1) +
                    " has no Person NPU completions");
            }
            // 如果流活跃但没有 PPE 推理完成，可能是 NPU 处理异常
            if (s.ppe_inferences == 0) {
                status.warnings.push_back("Stream " + std::to_string(i + 1) +
                    " has no PPE NPU completions");
            }
        }
    }

    // ========== 确定整体健康等级 ==========
    // 优先级：严重问题 > 警告 > 健康
    if (!status.criticals.empty()) {              // 如果有任何严重问题
        status.level = HealthLevel::Critical;     // 整体状态设为严重
        status.message = std::to_string(status.criticals.size()) + " critical issues";  // 生成消息
    } else if (!status.warnings.empty()) {       // 如果有任何警告
        status.level = HealthLevel::Warning;      // 整体状态设为警告
        status.message = std::to_string(status.warnings.size()) + " warnings";  // 生成消息
    } else {                                      // 如果没有任何问题
        status.level = HealthLevel::Healthy;      // 整体状态设为健康
        status.message = "All systems normal";    // 正常消息
    }

    return status;  // 返回评估后的状态
}

/**
 * @brief 更新并计算单路流的丢帧率
 *
 * 使用滑动窗口算法计算丢帧速率：
 * - 记录上次的丢帧数和对应时间戳
 * - 计算时间间隔内的丢帧增量
 * - 返回丢帧速度（帧/秒）
 *
 * @param index 流索引（0-5）
 * @param dropped_frames 当前累计丢帧数
 * @param now_ms 当前时间戳（毫秒）
 * @return double 丢帧率（帧/秒），时间窗口不足时返回 0.0
 */
double HealthSupervisor::updateStreamDropRate(std::size_t index,
                                              std::uint64_t dropped_frames,
                                              std::int64_t now_ms) {
    // 越界检查，防止数组越界访问
    if (index >= stream_drop_rate_states_.size()) return 0.0;

    auto& state = stream_drop_rate_states_[index];  // 获取该流的计算状态

    // 初始化或异常处理：
    // 首次调用或计数器重置（重置后 dropped_frames < state.dropped_frames）
    if (!state.initialized || dropped_frames < state.dropped_frames) {
        state.dropped_frames = dropped_frames;  // 更新丢帧计数
        state.timestamp_ms = now_ms;           // 更新记录时间戳
        state.initialized = true;               // 标记已初始化
        return 0.0;                             // 首次计算返回 0（无时间差）
    }

    // 计算时间间隔（毫秒）
    const std::int64_t elapsed_ms = now_ms - state.timestamp_ms;
    // 确保时间窗口足够大（至少 stream_drop_rate_min_window_ms 毫秒）
    // 使用 std::max 确保 elapsed_ms 至少为 1，避免除以 0
    if (elapsed_ms < std::max<std::int64_t>(
            1, thresholds_.stream_drop_rate_min_window_ms)) {
        return 0.0;  // 时间窗口不足，返回 0
    }

    // 计算时间间隔内的丢帧增量
    const std::uint64_t delta = dropped_frames - state.dropped_frames;
    // 更新状态：为下次计算准备
    state.dropped_frames = dropped_frames;  // 更新丢帧计数基线
    state.timestamp_ms = now_ms;           // 更新时间戳基线
    // 计算丢帧率：delta / elapsed_ms * 1000（转换为帧/秒）
    return 1000.0 * static_cast<double>(delta) /
           static_cast<double>(elapsed_ms);
}

/**
 * @brief 发送告警
 *
 * 触发已注册的告警回调函数。
 * 实现告警去重逻辑：
 * - 恢复健康时重置告警状态，允许后续异常告警重新触发
 * - 只有比上次更严重的告警才会真正触发回调
 *
 * @param level 告警级别（Warning 或 Critical）
 * @param message 告警消息
 */
void HealthSupervisor::emitAlert(HealthLevel level, const std::string& message) {
    std::function<void(HealthLevel, const std::string&)> callback;  // 回调函数副本
    {
        std::lock_guard<std::mutex> lock(mutex_);  // 获取互斥锁保护共享状态

        // 恢复健康后重置告警状态，使后续的新异常能够再次上报
        if (level == HealthLevel::Healthy) {
            last_alert_level_ = HealthLevel::Healthy;  // 更新上次告警级别
            return;                                      // 无需触发回调
        }

        // 判断是否需要触发告警：
        // 首次告警（last_alert_level_ == Unknown）总是触发
        // 或者当前告警级别比上次更严重（数值更大）
        const bool first_alert = last_alert_level_ == HealthLevel::Unknown;
        if (!first_alert && level <= last_alert_level_) {
            return;  // 不触发：相同或更低级别
        }

        // 更新上次告警级别
        last_alert_level_ = level;
        callback = alert_callback_;  // 复制回调函数（不在锁内调用）
    }

    // 回调可能访问其他模块，不能在持有内部互斥锁时调用
    // 这避免了潜在的死锁风险
    if (callback) {                  // 如果回调函数已注册
        callback(level, message);   // 触发告警回调
    }
}

/**
 * @brief 执行综合健康检查
 *
 * 公开接口，用于获取当前系统健康状态。
 * 执行流程：
 * 1. 调用 evaluateHealth() 评估各项指标
 * 2. 复制当前指标快照到报告
 * 3. 保存报告副本供 lastReport() 查询
 * 4. 根据健康状态决定是否触发告警
 *
 * @return HealthReport 包含各维度健康状态和指标的综合报告
 */
HealthReport HealthSupervisor::check() {
    HealthReport report;  // 创建空报告对象

    // 获取当前时间戳（毫秒）
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    {
        std::lock_guard<std::mutex> lock(mutex_);  // 获取互斥锁保护共享状态
        report.overall = evaluateHealth();         // 评估整体健康状态
        report.system = system_metrics_;            // 复制系统指标快照
        report.inference = inference_metrics_;    // 复制推理指标快照
        report.streams = streams_;                // 复制各流健康状态数组
        report.timestamp_ms = now_ms;             // 设置报告时间戳
        last_report_ = report;                    // 保存报告副本供后续查询
    }

    // 根据健康状态决定是否触发告警
    // 注意：emitAlert 内部会处理互斥锁，可以安全地在锁外调用
    if (report.overall.isHealthy()) {            // 如果健康状态正常
        emitAlert(HealthLevel::Healthy, {});       // 发送"恢复健康"通知
    } else {                                      // 如果有任何异常
        emitAlert(report.overall.level, report.overall.message);  // 发送对应级别告警
    }

    return report;  // 返回生成的健康报告
}

} // namespace monitoring
