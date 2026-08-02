/**
 * @file runtime_statistics.h
 * @brief 运行时统计基类库
 *
 * 提供通用的统计指标收集器，支持：
 * - 原子计数器（次数、总数）
 * - 延迟统计（min/max/avg/p95/p99）
 * - 滑动窗口帧率（FPS）
 * - 比率计算（成功率、失败率）
 * - 趋势追踪（高水位、低水位）
 *
 * 设计原则：
 * - 所有统计字段使用 std::atomic，保证线程安全
 * - 提供统一接口，便于监控模块统一采集
 * - 零成本抽象：不使用的功能不会增加开销
 */

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <utility>

namespace monitoring {

// ============================================================================
// 前向声明
// ============================================================================
class LatencyHistogram;
class PercentileTracker;

// ============================================================================
// AtomicCounter - 简单的原子计数器
// ============================================================================
/**
 * @class AtomicCounter
 * @brief 线程安全的原子计数器
 *
 * 提供基础的计数功能：inc/dec/add/reset
 */
class AtomicCounter {
public:
    constexpr AtomicCounter() = default;

    /// 自增 1
    void inc() { count_.fetch_add(1, std::memory_order_relaxed); }

    /// 增加指定值
    void add(std::uint64_t n = 1) { count_.fetch_add(n, std::memory_order_relaxed); }

    /// 获取当前值
    std::uint64_t value() const { return count_.load(std::memory_order_relaxed); }

    /// 设置当前值（用于从已有运行时状态同步统计镜像）
    void set(std::uint64_t value) {
        count_.store(value, std::memory_order_relaxed);
    }

    /// 重置计数器
    void reset() { count_.store(0, std::memory_order_relaxed); }

    /// 原子交换
    std::uint64_t exchange(std::uint64_t desired) {
        return count_.exchange(desired, std::memory_order_relaxed);
    }

private:
    std::atomic<std::uint64_t> count_{0};
};

// ============================================================================
// RateCounter - 滑动窗口帧率计算器
// ============================================================================
/**
 * @class RateCounter
 * @brief 基于滑动窗口的 FPS 估算器
 *
 * 每秒更新一次 rate_ 值，支持任意时间窗口配置。
 * 线程安全，内部使用 mutex 保护。
 */
class RateCounter {
public:
    using clock = std::chrono::steady_clock;

    /**
     * @param window_seconds 统计窗口秒数，默认 1.0 秒
     */
    explicit RateCounter(double window_seconds = 1.0)
        : window_seconds_(window_seconds) {}

    /**
     * @brief 记录一次事件
     * @param amount 累加值，默认 1
     */
    void tick(std::uint64_t amount = 1) {
        const auto now = clock::now();
        std::lock_guard<std::mutex> lock(mutex_);
        pending_ += amount;

        const auto elapsed = std::chrono::duration<double>(now - window_start_).count();
        if (elapsed >= window_seconds_) {
            rate_ = static_cast<double>(pending_) / elapsed;
            pending_ = 0;
            window_start_ = now;
        }
    }

    /// 获取当前帧率
    double rate() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return rate_;
    }

    /// 重置计数器
    void reset() {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_ = 0;
        rate_ = 0.0;
        window_start_ = clock::now();
    }

private:
    const double window_seconds_;
    mutable std::mutex mutex_;
    std::uint64_t pending_ = 0;
    double rate_ = 0.0;
    typename clock::time_point window_start_{clock::now()};
};

// ============================================================================
// LatencyStats - 延迟统计
// ============================================================================
struct LatencyStatsSnapshot {
    std::uint64_t count = 0;
    std::int64_t last_us = 0;
    std::int64_t min_us = 0;
    std::int64_t max_us = 0;
    std::uint64_t sum_us = 0;
    std::int64_t high_watermark_us = 0;
    double avg_us = 0.0;

    double average_us() const {
        return count == 0 ? 0.0 : static_cast<double>(sum_us) / count;
    }

    double average_ms() const { return average_us() / 1000.0; }
};

/**
 * @class LatencyStats
 * @brief 延迟统计（min/max/avg）
 *
 * 线程安全的延迟统计，支持：
 * - 记录延迟样本
 * - 查询 min/max/avg/last
 * - 高水位追踪
 */
class LatencyStats {
public:
    LatencyStats() = default;

    /**
     * @brief 记录一个延迟样本（微秒）
     */
    void record(std::int64_t latency_us) {
        count_.fetch_add(1, std::memory_order_relaxed);
        last_us_.store(latency_us, std::memory_order_relaxed);
        total_us_.fetch_add(static_cast<std::uint64_t>(latency_us),
                           std::memory_order_relaxed);

        // 原子更新 min
        auto current_min = min_us_.load(std::memory_order_relaxed);
        while (latency_us < current_min) {
            min_us_.compare_exchange_weak(current_min, latency_us,
                std::memory_order_relaxed, std::memory_order_relaxed);
            if (current_min == latency_us) break;
        }

        // 原子更新 max
        auto current_max = max_us_.load(std::memory_order_relaxed);
        while (latency_us > current_max) {
            max_us_.compare_exchange_weak(current_max, latency_us,
                std::memory_order_relaxed, std::memory_order_relaxed);
            if (current_max == latency_us) break;
        }

        // 更新高水位
        updateHighWatermark();
    }

    // ---- 查询接口 ----
    std::uint64_t count() const { return count_.load(std::memory_order_relaxed); }
    std::int64_t last_us() const { return last_us_.load(std::memory_order_relaxed); }
    std::int64_t min_us() const { return min_us_.load(std::memory_order_relaxed); }
    std::int64_t max_us() const { return max_us_.load(std::memory_order_relaxed); }
    std::uint64_t total_us() const { return total_us_.load(std::memory_order_relaxed); }
    std::int64_t high_watermark() const { return high_watermark_.load(std::memory_order_relaxed); }

    double average_us() const {
        const auto c = count();
        return c == 0 ? 0.0 : static_cast<double>(total_us()) / c;
    }

    double average_ms() const { return average_us() / 1000.0; }

    LatencyStatsSnapshot snapshot() const {
        const auto sample_count = count();
        const auto total = total_us();
        return {
            sample_count,
            last_us(),
            sample_count == 0 ? 0 : min_us(),
            sample_count == 0 ? 0 : max_us(),
            total,
            high_watermark(),
            sample_count == 0
                ? 0.0
                : static_cast<double>(total) / sample_count,
        };
    }

    /// 重置统计
    void reset() {
        count_.store(0, std::memory_order_relaxed);
        last_us_.store(0, std::memory_order_relaxed);
        min_us_.store(INT64_MAX, std::memory_order_relaxed);
        max_us_.store(0, std::memory_order_relaxed);
        total_us_.store(0, std::memory_order_relaxed);
        high_watermark_.store(0, std::memory_order_relaxed);
    }

private:
    void updateHighWatermark() {
        const auto current = max_us_.load(std::memory_order_relaxed);
        auto watermark = high_watermark_.load(std::memory_order_relaxed);
        while (current > watermark) {
            high_watermark_.compare_exchange_weak(watermark, current,
                std::memory_order_relaxed, std::memory_order_relaxed);
            if (watermark == current) break;
        }
    }

    std::atomic<std::uint64_t> count_{0};
    std::atomic<std::int64_t> last_us_{0};
    std::atomic<std::int64_t> min_us_{INT64_MAX};
    std::atomic<std::int64_t> max_us_{0};
    std::atomic<std::uint64_t> total_us_{0};
    std::atomic<std::int64_t> high_watermark_{0};
};

// ============================================================================
// SuccessRateCounter - 成功率计算器
// ============================================================================
/**
 * @class SuccessRateCounter
 * @brief 成功率统计
 *
 * 记录成功/失败次数，自动计算成功率百分比。
 * 线程安全。
 */
class SuccessRateCounter {
public:
    constexpr SuccessRateCounter() = default;

    void record_success() { success_.fetch_add(1, std::memory_order_relaxed); }
    void record_failure() { failure_.fetch_add(1, std::memory_order_relaxed); }

    /// 记录一次结果
    void record(bool success) {
        if (success) {
            success_.fetch_add(1, std::memory_order_relaxed);
        } else {
            failure_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    std::uint64_t success_count() const { return success_.load(std::memory_order_relaxed); }
    std::uint64_t failure_count() const { return failure_.load(std::memory_order_relaxed); }
    std::uint64_t total_count() const { return success_count() + failure_count(); }

    /// 获取成功率（百分比，0.0 ~ 100.0）
    double success_rate() const {
        const auto total = total_count();
        return total == 0 ? 100.0 : 100.0 * static_cast<double>(success_count()) / total;
    }

    /// 获取失败率（百分比，0.0 ~ 100.0）
    double failure_rate() const {
        return 100.0 - success_rate();
    }

    void reset() {
        success_.store(0, std::memory_order_relaxed);
        failure_.store(0, std::memory_order_relaxed);
    }

private:
    std::atomic<std::uint64_t> success_{0};
    std::atomic<std::uint64_t> failure_{0};
};

// ============================================================================
// QueueStats - 队列统计
// ============================================================================
struct QueueStatsSnapshot {
    std::size_t capacity = 0;
    std::size_t depth = 0;
    std::uint64_t exhausted_count = 0;

    double utilization() const {
        return capacity == 0
            ? 0.0
            : 100.0 * static_cast<double>(depth) / capacity;
    }
};

/**
 * @class QueueStats
 * @brief 队列状态统计
 *
 * 追踪队列深度、容量、耗尽次数等。
 */
class QueueStats {
public:
    constexpr QueueStats() = default;

    void set_capacity(std::size_t cap) { capacity_.store(cap, std::memory_order_relaxed); }
    void set_depth(std::size_t depth) { depth_.store(depth, std::memory_order_relaxed); }
    void set_exhausted_count(std::uint64_t count) {
        exhausted_.store(count, std::memory_order_relaxed);
    }
    void record_exhausted() { exhausted_.fetch_add(1, std::memory_order_relaxed); }

    std::size_t capacity() const { return capacity_.load(std::memory_order_relaxed); }
    std::size_t depth() const { return depth_.load(std::memory_order_relaxed); }
    std::uint64_t exhausted_count() const { return exhausted_.load(std::memory_order_relaxed); }

    double utilization() const {
        const auto cap = capacity();
        return cap == 0 ? 0.0 : 100.0 * static_cast<double>(depth()) / cap;
    }

    QueueStatsSnapshot snapshot() const {
        return {capacity(), depth(), exhausted_count()};
    }

    void reset() {
        capacity_.store(0, std::memory_order_relaxed);
        depth_.store(0, std::memory_order_relaxed);
        exhausted_.store(0, std::memory_order_relaxed);
    }

private:
    std::atomic<std::size_t> capacity_{0};
    std::atomic<std::size_t> depth_{0};
    std::atomic<std::uint64_t> exhausted_{0};
};

// ============================================================================
// PoolStats - 对象池统计
// ============================================================================
struct PoolStatsSnapshot {
    std::size_t capacity = 0;
    std::size_t in_use = 0;
    std::size_t high_watermark = 0;
    std::uint64_t exhausted_count = 0;

    std::size_t available() const {
        return capacity > in_use ? capacity - in_use : 0;
    }

    double utilization() const {
        return capacity == 0
            ? 0.0
            : 100.0 * static_cast<double>(in_use) / capacity;
    }
};

/**
 * @class PoolStats
 * @brief 对象池（如 DMA-BUF 描述符池）统计
 *
 * 追踪池的容量、使用中数量、峰值、耗尽次数等。
 */
class PoolStats {
public:
    constexpr PoolStats() = default;

    void set_capacity(std::size_t cap) { capacity_.store(cap, std::memory_order_relaxed); }
    void set_in_use(std::size_t used) { in_use_.store(used, std::memory_order_relaxed); }
    void set_high_watermark(std::size_t watermark) {
        high_watermark_.store(watermark, std::memory_order_relaxed);
    }
    void set_exhausted_count(std::uint64_t count) {
        exhausted_.store(count, std::memory_order_relaxed);
    }
    void record_exhausted() { exhausted_.fetch_add(1, std::memory_order_relaxed); }

    std::size_t capacity() const { return capacity_.load(std::memory_order_relaxed); }
    std::size_t in_use() const { return in_use_.load(std::memory_order_relaxed); }
    std::size_t available() const { return capacity() - in_use(); }
    std::uint64_t exhausted_count() const { return exhausted_.load(std::memory_order_relaxed); }
    std::size_t high_watermark() const { return high_watermark_.load(std::memory_order_relaxed); }

    double utilization() const {
        const auto cap = capacity();
        return cap == 0 ? 0.0 : 100.0 * static_cast<double>(in_use()) / cap;
    }

    PoolStatsSnapshot snapshot() const {
        return {capacity(), in_use(), high_watermark(), exhausted_count()};
    }

    void update_watermark() {
        const auto used = in_use();
        auto watermark = high_watermark_.load(std::memory_order_relaxed);
        while (used > watermark) {
            high_watermark_.compare_exchange_weak(watermark, used,
                std::memory_order_relaxed, std::memory_order_relaxed);
            if (watermark == used) break;
        }
    }

    void reset() {
        capacity_.store(0, std::memory_order_relaxed);
        in_use_.store(0, std::memory_order_relaxed);
        exhausted_.store(0, std::memory_order_relaxed);
        high_watermark_.store(0, std::memory_order_relaxed);
    }

private:
    std::atomic<std::size_t> capacity_{0};
    std::atomic<std::size_t> in_use_{0};
    std::atomic<std::size_t> high_watermark_{0};
    std::atomic<std::uint64_t> exhausted_{0};
};

// ============================================================================
// BufferStats - 有容量上限的字节缓冲统计
// ============================================================================
struct BufferStatsSnapshot {
    std::uint64_t usage_bytes = 0;
    std::uint64_t frame_size_bytes = 0;
    std::uint64_t frame_limit = 0;
    std::uint64_t allocated_frames = 0;
};

class BufferStats {
public:
    constexpr BufferStats() = default;

    void update(std::uint64_t usage_bytes,
                std::uint64_t frame_size_bytes,
                std::uint64_t frame_limit) {
        usage_bytes_.set(usage_bytes);
        frame_size_bytes_.set(frame_size_bytes);
        frame_limit_.set(frame_limit);
    }

    BufferStatsSnapshot snapshot() const {
        const auto usage = usage_bytes_.value();
        const auto frame_size = frame_size_bytes_.value();
        return {
            usage,
            frame_size,
            frame_limit_.value(),
            frame_size == 0
                ? 0
                : usage / frame_size + (usage % frame_size == 0 ? 0 : 1),
        };
    }

    void reset() {
        usage_bytes_.reset();
        frame_size_bytes_.reset();
        frame_limit_.reset();
    }

private:
    AtomicCounter usage_bytes_;
    AtomicCounter frame_size_bytes_;
    AtomicCounter frame_limit_;
};

// ============================================================================
// StreamLoaderStats - 拉流解码器的统一组合统计
// ============================================================================
struct StreamLoaderStatsSnapshot {
    QueueStatsSnapshot ready_queue;
    PoolStatsSnapshot descriptor_pool;
    BufferStatsSnapshot buffer;
    std::uint64_t dropped_latency = 0;

    std::uint64_t dropped_total() const {
        return ready_queue.exhausted_count +
               descriptor_pool.exhausted_count +
               dropped_latency;
    }
};

struct StreamLoaderStats {
    QueueStats ready_queue;
    PoolStats descriptor_pool;
    BufferStats buffer;
    AtomicCounter dropped_latency;

    StreamLoaderStatsSnapshot snapshot() const {
        return {
            ready_queue.snapshot(),
            descriptor_pool.snapshot(),
            buffer.snapshot(),
            dropped_latency.value(),
        };
    }
};

// ============================================================================
// ScopedTimer - RAII 性能计时器
// ============================================================================
/**
 * @class ScopedTimer
 * @brief RAII 风格的作用域计时器
 *
 * 在构造时记录开始时间，析构时自动记录结束时间并更新 LatencyStats。
 *
 * @code
 * {
 *     ScopedTimer timer(latency_stats);  // 开始计时
 *     // ... 执行耗时操作 ...
 * }  // 作用域结束，自动调用 record()
 * @endcode
 */
class ScopedTimer {
public:
    using clock = std::chrono::steady_clock;

    /**
     * @param stats 延迟统计对象（可以为 nullptr 表示不记录）
     * @param name  timer 名称（用于日志）
     */
    ScopedTimer(LatencyStats* stats, const char* name = nullptr)
        : stats_(stats), name_(name), start_(clock::now()) {}

    ~ScopedTimer() {
        if (stats_) {
            const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                clock::now() - start_).count();
            stats_->record(elapsed);
        }
    }

    // 禁止拷贝
    ScopedTimer(const ScopedTimer&) = delete;
    ScopedTimer& operator=(const ScopedTimer&) = delete;

    /// 获取从构造到现在经过的微秒数
    std::int64_t elapsed_us() const {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            clock::now() - start_).count();
    }

private:
    LatencyStats* const stats_;
    const char* const name_;
    const typename clock::time_point start_;
};

// ============================================================================
// 组合统计结构体 - 常见组合模式
// ============================================================================

/**
 * @struct InferenceStats
 * @brief 推理模块综合统计
 */
struct InferenceStats {
    AtomicCounter total_inferences;    // 总推理次数
    AtomicCounter successful_inferences; // 成功次数
    AtomicCounter failed_inferences;    // 失败次数
    SuccessRateCounter success_rate;    // 成功率
    LatencyStats latency;              // 延迟统计

    double success_rate_percent() const { return success_rate.success_rate(); }
};

/**
 * @struct WorkerStats
 * @brief 工作线程综合统计
 */
struct WorkerStats {
    AtomicCounter submitted;           // 已提交任务数
    AtomicCounter executed;           // 已执行任务数
    AtomicCounter execution_failures; // 执行失败数
    AtomicCounter published;          // 发布成功数
    AtomicCounter publish_rejections;  // 发布拒绝数
    SuccessRateCounter success_rate;  // 成功率

    double success_rate_percent() const { return success_rate.success_rate(); }

    void reset() {
        submitted.reset();
        executed.reset();
        execution_failures.reset();
        published.reset();
        publish_rejections.reset();
        success_rate.reset();
    }
};

/**
 * @struct DecoderStats
 * @brief 解码器综合统计
 */
struct DecoderStats {
    PoolStats descriptor_pool;         // 描述符池统计
    QueueStats frame_queue;           // 帧队列统计
    AtomicCounter total_frames;       // 总帧数
    AtomicCounter dropped_frames;      // 丢弃帧数
    LatencyStats decode_latency;      // 解码延迟

    double drop_rate_percent() const {
        const auto total = total_frames.value();
        return total == 0 ? 0.0 : 100.0 * static_cast<double>(dropped_frames.value()) / total;
    }
};

}  // namespace monitoring
