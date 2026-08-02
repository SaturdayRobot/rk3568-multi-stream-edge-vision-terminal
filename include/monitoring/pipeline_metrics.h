#pragma once  // 头文件保护宏，防止重复包含

/**
 * @file pipeline_metrics.h
 * @brief 管线性能指标收集器
 *
 * 统一各管线的可观测指标（fps / 处理耗时 / 丢帧 / 队列深度 / 重连次数），
 * 支持线程安全的更新与查询。
 *
 * 使用 runtime_statistics.h 中的统一基类（RateCounter, AtomicCounter, ScopedTimer）。
 */

#include <atomic>     // std::atomic 原子操作类型，线程安全的指标读写
#include <chrono>     // std::chrono 高精度时钟 (steady_clock 单调递增时钟)
#include <cstdint>    // int64_t / uint64_t 等定宽整数类型
#include <iostream>   // std::cerr 用于指标输出到标准错误流
#include <mutex>      // std::mutex 互斥锁，保护非原子操作的计算
#include <string>     // std::string 字符串类型，用于管线名称标签
#include <utility>    // std::move 移动语义

#include "monitoring/runtime_statistics.h"  // 统一统计基类

namespace pipeline {  // 管线命名空间

struct PipelineMetricsSnapshot {
    std::uint64_t frames_in = 0;
    std::uint64_t frames_processed = 0;
    std::uint64_t frames_dropped = 0;
    std::uint64_t frames_sent = 0;
    std::int64_t last_capture_us = 0;
    std::int64_t last_preprocess_us = 0;
    std::int64_t last_inference_us = 0;
    std::int64_t last_encode_us = 0;
    std::int64_t last_total_us = 0;
    std::uint64_t queue_drops = 0;
    std::uint64_t reconnect_count = 0;
    std::uint32_t queue_depth = 0;
    double fps = 0.0;
};

// ============================================================================
// PipelineMetrics - 单管线的运行时指标
// ============================================================================

/**
 * @struct PipelineMetrics
 * @brief 单管线的运行时指标
 *
 * 汇总一条管线的完整可观测数据：
 * - 帧统计：输入/处理/丢弃/发送
 * - 耗时统计：采集/预处理/推理/编码/端到端
 * - 队列统计：深度/丢弃
 * - 连接统计：重连次数
 * - FPS 计算：滑动窗口帧率
 *
 * 使用统一的 AtomicCounter 基类，线程安全。
 */
struct PipelineMetrics {
    PipelineMetrics() = default;
    explicit PipelineMetrics(std::string n) : name(std::move(n)) {}

    std::string name;  // 管线名称（如 "visible", "rtsp1", "infrared"）

    // ── 帧统计（使用 AtomicCounter）─────────
    monitoring::AtomicCounter frames_in;        // 采集/接收帧数（从源端收到的总帧数）
    monitoring::AtomicCounter frames_processed; // 成功处理帧数（通过处理流程的帧数）
    monitoring::AtomicCounter frames_dropped;   // 丢弃帧数（因队列满等原因丢弃的帧数）
    monitoring::AtomicCounter frames_sent;      // 推流成功帧数（成功发送到 RTSP 的帧数）

    // ── 耗时统计（微秒，原子类型）────────────────
    std::atomic<int64_t>  last_capture_us{0};      // 上一帧采集耗时（微秒）
    std::atomic<int64_t>  last_preprocess_us{0};   // 上一帧预处理耗时（RGA 转换）（微秒）
    std::atomic<int64_t>  last_inference_us{0};    // 上一帧推理耗时（NPU 推断）（微秒）
    std::atomic<int64_t>  last_encode_us{0};       // 上一帧编码推流耗时（H.264 编码）（微秒）
    std::atomic<int64_t>  last_total_us{0};        // 上一帧端到端耗时（从采集到推流总时间）（微秒）

    // ── 队列指标 ─────────────────────────
    monitoring::AtomicCounter queue_drops;   // 队列丢弃次数（因队列满而丢弃的累计次数）

    // ── 连接指标 ─────────────────────────
    monitoring::AtomicCounter reconnect_count;  // 重连次数（RTSP 连接断开后重新连接的累计次数）

    // ── FPS 计算（非原子，mutex 保护）─────────
    /**
     * @brief 记录已处理帧数并更新 FPS
     *
     * 每处理完一帧调用一次，每秒刷新 fps() 返回值。
     */
    void tickFrame() {
        frames_processed.inc();  // 使用 AtomicCounter 的 inc() 方法

        auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(fps_mtx_);
        fps_frame_count_++;
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - fps_last_time_).count();
        if (elapsed >= 1000) {
            current_fps_ = static_cast<double>(fps_frame_count_) * 1000.0 / elapsed;
            fps_frame_count_ = 0;
            fps_last_time_ = now;
        }
    }

    /**
     * @brief 获取当前 FPS
     * @return 最近一秒内的平均帧率
     */
    double fps() const {
        std::lock_guard<std::mutex> lock(fps_mtx_);
        return current_fps_;
    }

    PipelineMetricsSnapshot snapshot() const {
        return {
            frames_in.value(),
            frames_processed.value(),
            frames_dropped.value(),
            frames_sent.value(),
            last_capture_us.load(std::memory_order_relaxed),
            last_preprocess_us.load(std::memory_order_relaxed),
            last_inference_us.load(std::memory_order_relaxed),
            last_encode_us.load(std::memory_order_relaxed),
            last_total_us.load(std::memory_order_relaxed),
            queue_drops.value(),
            reconnect_count.value(),
            queue_depth.load(std::memory_order_relaxed),
            fps(),
        };
    }

    /// 输出所有指标到 std::cerr（用于定期日志）
    void dump() const {
        std::cerr << "[Metrics:" << name << "] "
                  << "fps=" << fps()
                  << " in=" << frames_in.value()
                  << " proc=" << frames_processed.value()
                  << " drop=" << frames_dropped.value()
                  << " sent=" << frames_sent.value()
                  << " q=" << queue_depth.load()
                  << " recon=" << reconnect_count.value()
                  << " cap_us=" << last_capture_us.load()
                  << " pre_us=" << last_preprocess_us.load()
                  << " infer_us=" << last_inference_us.load()
                  << " enc_us=" << last_encode_us.load()
                  << " total_us=" << last_total_us.load()
                  << std::endl;
    }

    // 队列深度（外部设置，不属于 AtomicCounter）
    std::atomic<uint32_t> queue_depth{0};

private:
    mutable std::mutex fps_mtx_;
    double current_fps_ = 0.0;
    int fps_frame_count_ = 0;
    std::chrono::steady_clock::time_point fps_last_time_ = std::chrono::steady_clock::now();
};

// ============================================================================
// ScopedTimer - RAII 计时器（兼容旧接口）
// ============================================================================

/**
 * @class ScopedTimer
 * @brief RAII 计时器，离开作用域时自动写入目标 atomic
 *
 * 用法：
 * @code
 *   {
 *       ScopedTimer t(metrics.last_inference_us);  // 构造时开始计时
 *       model->interf(result, false);              // 被计时的代码块
 *   } // 离开作用域自动记录耗时到 last_inference_us
 * @endcode
 *
 * 不可拷贝（non-copyable），避免双重触发。
 */
class ScopedTimer {
public:
    /**
     * @brief 构造函数，开始计时
     * @param target 目标 atomic 变量引用，析构时写入耗时
     */
    explicit ScopedTimer(std::atomic<int64_t>& target)
        : target_(target)
        , start_(std::chrono::steady_clock::now())
    {}

    /**
     * @brief 析构函数，自动计算耗时并写入目标变量
     */
    ~ScopedTimer() {
        auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start_).count();
        target_.store(elapsed, std::memory_order_relaxed);
    }

    /// 获取到目前为止的耗时（微秒），用于中途查询
    int64_t elapsedUs() const {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start_).count();
    }

    // non-copyable
    ScopedTimer(const ScopedTimer&) = delete;
    ScopedTimer& operator=(const ScopedTimer&) = delete;

private:
    std::atomic<int64_t>& target_;
    std::chrono::steady_clock::time_point start_;
};

} // namespace pipeline
