/**
 * @file inference_scheduler.h
 * @brief 推理调度器
 *
 * 基于 DRR (Deficit Round Robin) 的推理任务调度器，
 * 支持多优先级队列、邮箱槽位管理和流量控制。
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "inference/scheduling/inference_job.h"

namespace pipeline {

inline constexpr std::size_t kInferenceTaskClassesPerStream = 4;  // 每路流的任务类型数
inline constexpr std::size_t kInferenceSchedulerMaxCapacity =
    kStreamCount * kInferenceTaskClassesPerStream;  // 最大调度容量

/**
 * @brief 调度器配置
 */
struct InferenceSchedulerConfig {
    std::size_t capacity = kInferenceSchedulerMaxCapacity;  // 调度容量

    double max_utilization = 0.70;  // 正常目标 ≤70%
    double short_term_utilization = 0.80;  // 短时上限 ≤80%
    std::uint64_t default_estimated_cost_us = 1000;  // 默认任务成本 1ms
};

/**
 * @brief 任务提交状态
 */
enum class SchedulerSubmitStatus : std::uint8_t {
    Added = 0,              // 已添加
    Replaced,               // 被替换
    RejectedStopped,        // 调度器已停止
    RejectedInvalid,        // 无效任务
    RejectedExpired,        // 任务已过期
    RejectedStale,          // 任务已过时
    RejectedCapacity,       // 容量不足
    RejectedCapacityUtilization,  // 容量利用率超限
};

/**
 * @brief 取任务状态
 */
enum class SchedulerTakeStatus : std::uint8_t {
    Taken = 0,      // 成功取出
    Empty,          // 队列为空
    NotReady,       // 任务未就绪
    Stopped,        // 调度器已停止
    InvalidTime,    // 无效时间戳
};

/**
 * @brief 调度器统计信息
 */
struct InferenceSchedulerStats {
    std::uint64_t accepted = 0;            // 已接受任务数
    std::uint64_t replacements = 0;        // 被替换任务数
    std::uint64_t taken = 0;               // 已取出任务数
    std::uint64_t expired = 0;             // 过期任务数
    std::uint64_t invalid_rejections = 0;  // 无效拒绝数
    std::uint64_t stale_rejections = 0;    // 过时拒绝数
    std::uint64_t capacity_rejections = 0; // 容量拒绝数
    std::uint64_t utilization_rejections = 0;  // 利用率拒绝数
    std::size_t current_depth = 0;         // 当前队列深度
    std::size_t peak_depth = 0;            // 峰值深度
    std::size_t capacity = 0;              // 配置容量
    double current_utilization = 0.0;      // 当前利用率
};

/**
 * @brief 推理任务调度器
 *
 * 使用 DRR 算法调度多路流的多类推理任务（Person/PPE/Specific），
 * 支持优先级队列、邮箱槽位和流量控制。
 */
class InferenceScheduler {
public:
    InferenceScheduler() = default;  // 默认构造
    ~InferenceScheduler();  // 析构

    InferenceScheduler(const InferenceScheduler&) = delete;  // 禁止拷贝
    InferenceScheduler& operator=(const InferenceScheduler&) = delete;

    bool start(const InferenceSchedulerConfig& config = {});  // 启动调度器
    void stop();  // 停止调度器
    void clear();  // 清空队列

    /**
     * @brief 提交推理任务
     * @param job 推理任务
     * @param now_mono_ns 当前时间戳（单调时钟，纳秒）
     * @return 提交状态
     */
    SchedulerSubmitStatus submit(
        InferenceJob job,
        std::int64_t now_mono_ns);

    /**
     * @brief 尝试取出任务
     * @param now_mono_ns 当前时间戳（单调时钟，纳秒）
     * @param output 输出参数，取出的任务
     * @return 取任务状态
     */
    SchedulerTakeStatus tryTake(
        std::int64_t now_mono_ns,
        InferenceJob& output);

    bool running() const;  // 是否运行中
    std::size_t size() const;  // 当前队列大小
    std::size_t capacity() const;  // 容量
    std::int64_t nextReleaseNs() const;  // 下一个释放时间
    InferenceSchedulerStats statsSnapshot() const;  // 获取统计快照

    /**
     * @brief 过载级别
     */
    enum class OverloadLevel : std::uint8_t {
        Normal = 0,     // ρ ≤ 70% 正常
        Warning = 1,    // 70% < ρ ≤ 80% 警告
        Critical = 2,   // ρ > 80% 或队列满 严重
        Emergency = 3   // 拒绝特定任务 紧急
    };
    OverloadLevel currentOverloadLevel() const;  // 获取当前过载级别
    std::size_t degradeSpecificTasks(std::int64_t now_mono_ns);  // 降级 Specific 任务

    /**
     * @brief 记录任务执行时间
     * @param now_mono_ns 当前时间戳
     * @param execution_us 执行耗时（微秒）
     * @param flow_index 流索引（默认 kMailboxCount 表示全局）
     */
    void recordExecutionTime(
        std::int64_t now_mono_ns,
        std::uint64_t execution_us,
        std::size_t flow_index = kMailboxCount);

private:

    /**
     * @brief 邮箱槽位（每路流每种任务类型一个邮箱）
     */
    struct Mailbox {
        bool used = false;  // 是否使用
        std::uint64_t submit_sequence = 0;  // 提交序号
        std::uint64_t frame_id = 0;  // 最新帧 ID
        std::int64_t capture_mono_ns = 0;  // 最新采集时间
    };
    // 6路 × 3类(Person/PPE/Specific) = 18个邮箱槽位
    static constexpr std::size_t kMailboxCount =
        kStreamCount * (kInferenceTaskClassesPerStream - 1);  // 排除 Maintenance
    static constexpr std::size_t kPersonMailboxOffset = 0;    // Person 邮箱起始偏移
    static constexpr std::size_t kPpeMailboxOffset = kStreamCount;  // PPE 邮箱起始偏移
    static constexpr std::size_t kSpecificMailboxOffset = kStreamCount * 2;  // Specific 邮箱起始偏移
    std::array<Mailbox, kMailboxCount> mailboxes_{};  // 邮箱数组

    /**
     * @brief 调度优先级
     */
    enum class SchedulePriority : std::uint8_t {
        Fixed = 0,      // Person/PPE - 必须保证最低服务率
        Specific = 1,   // Specific - 容量不足时先暂停
        Maintenance = 2  // Maintenance - 最后处理
    };

    /**
     * @brief DRR 流量配额
     */
    struct FlowQuota {
        std::uint32_t deficit = 0;  // 剩余配额
        std::int64_t last_served_ns = 0;  // 上次服务时间
    };
    std::array<FlowQuota, kMailboxCount> flow_quotas_{};  // 流量配额数组

    // 优先级层和 DRR 计算
    static SchedulePriority taskPriority(InferenceTaskClass task_class);  // 获取任务优先级
    static std::size_t flowMailboxIndex(const InferenceJob& job);  // 获取流邮箱索引

    // 邮箱索引计算
    static std::size_t mailboxIndex(const InferenceJob& job);  // 计算邮箱索引
    static std::size_t mailboxIndex(
        std::size_t stream_index,
        InferenceTaskClass task_class);  // 按流和任务类型计算索引

    /**
     * @brief 更新邮箱元数据（需持有锁）
     */
    void updateMailboxLocked(
        const InferenceJob& job,
        std::uint64_t submit_sequence);

    /**
     * @brief 调度槽位
     */
    struct Slot {
        bool used = false;  // 是否使用
        std::uint64_t submit_sequence = 0;  // 提交序号
        InferenceJob job;  // 任务
    };

    /**
     * @brief 流高水位标记（用于识别新旧任务）
     */
    struct FlowHighWater {
        bool initialized = false;  // 是否已初始化
        std::uint64_t registration_order = 0;  // 注册顺序
        std::uint32_t model_generation = 0;  // 模型代次
        std::uint64_t frame_id = 0;  // 帧 ID
        std::int64_t capture_mono_ns = 0;  // 采集时间戳
    };

    /**
     * @brief 标识顺序比较结果
     */
    enum class IdentityOrder : std::uint8_t {
        Older = 0,  // 较旧
        Same,       // 相同
        Newer,      // 较新
    };

    static bool sameFlow(const Slot& slot, const InferenceJob& job);  // 判断是否同流
    static IdentityOrder compareIdentity(
        const InferenceJob& candidate,
        const FlowHighWater& current);  // 比较标识
    static bool newerFrame(
        const InferenceJob& candidate,
        const FlowHighWater& current);  // 判断是否为新帧
    static std::size_t flowIndex(const InferenceJob& job);  // 获取流索引
    static void advanceHighWater(
        FlowHighWater& high_water,
        const InferenceJob& accepted);  // 更新高水位

    std::size_t purgeExpiredLocked(  // 清理过期任务
        std::int64_t now_mono_ns,
        std::array<InferenceJob,
                   kInferenceSchedulerMaxCapacity>& retired);
    std::uint64_t nextSequenceLocked();  // 获取下一个序号
    void clearLocked(  // 清空队列（需持有锁）
        std::array<InferenceJob,
                   kInferenceSchedulerMaxCapacity>& retired);

    double max_utilization_ = 0.70;  // 最大利用率阈值
    double short_term_utilization_ = 0.80;  // 短时利用率阈值
    double current_utilization_ = 0.0;  // 近1秒 worker 执行忙碌占比 ρ
    std::int64_t utilization_window_start_ns_ = 0;  // 当前利用率窗口起点
    std::uint64_t utilization_window_busy_us_ = 0;  // 当前窗口累计执行耗时
    std::uint64_t last_utilization_update_ns_ = 0;  // 上次利用率更新时间

    void updateUtilizationLocked(std::int64_t now_mono_ns, std::uint64_t execution_us);  // 更新利用率
    bool checkUtilizationLocked(const InferenceJob& job);  // 检查利用率

    mutable std::mutex mutex_;  // 互斥锁
    std::array<Slot, kInferenceSchedulerMaxCapacity> slots_{};  // 调度槽位数组
    // take、过期清理和 clear() 保留高水位；stop()->start() 才开启新会话。
    std::array<FlowHighWater,
               kInferenceSchedulerMaxCapacity> flow_high_water_{};  // 流高水位数组
    InferenceSchedulerStats stats_{};  // 统计信息
    std::size_t configured_capacity_ = 0;  // 配置的容量
    std::uint64_t next_submit_sequence_ = 1;  // 下一个提交序号
    std::size_t last_taken_flow_index_ = kMailboxCount;  // 上次取走的流索引
    std::uint64_t last_estimated_cost_us_ = 0;  // 上次估计的任务成本
    bool running_ = false;  // 运行状态标志
};

/**
 * @brief 获取提交状态的字符串名称
 * @param status 提交状态
 * @return 状态名称字符串
 */
const char* schedulerSubmitStatusName(SchedulerSubmitStatus status);

/**
 * @brief 获取取任务状态的字符串名称
 * @param status 取任务状态
 * @return 状态名称字符串
 */
const char* schedulerTakeStatusName(SchedulerTakeStatus status);

}  // namespace pipeline
