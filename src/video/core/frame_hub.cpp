/**
 * @file frame_hub.cpp
 * @brief 多路视频成品帧汇聚中心
 *
 * FrameHub 不是采集器，也不是推流器；它更像一个"多路最新帧公告栏"：
 *
 * - 各条视频管线在完成本帧处理后，把最终成品图 update() 进来；
 * - MosaicStreamPipeline 再从这里按源读取最新帧并拼图；
 * - waitForNew()/seq() 提供轻量通知机制，避免 mosaic 线程死循环抢锁。
 */
#include "video/core/frame_hub.h"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <optional>

namespace pipeline {

// calculateStageBreakdownUs(): 计算 T0~T4 打点的微秒级阶段延迟拆解（无动态内存分配）
FrameHub::StageBreakdownUs FrameHub::calculateStageBreakdownUs(const FrameOverlay& overlay) {
    StageBreakdownUs b{};
    if (overlay.t0_capture_mono_ns <= 0 ||
        overlay.t4_mpp_enc_mono_ns <= overlay.t0_capture_mono_ns) {
        return b;
    }
    b.valid = true;

    if (overlay.t1_source_enc_mono_ns > overlay.t0_capture_mono_ns) {
        b.source_enc_us = (overlay.t1_source_enc_mono_ns - overlay.t0_capture_mono_ns) / 1000;
    }

    int64_t prev_ts = overlay.t1_source_enc_mono_ns > 0 ? overlay.t1_source_enc_mono_ns : overlay.t0_capture_mono_ns;
    if (overlay.t2_mpp_dec_mono_ns > prev_ts) {
        b.net_dec_us = (overlay.t2_mpp_dec_mono_ns - prev_ts) / 1000;
    }

    if (overlay.t3_framehub_select_mono_ns > 0) {
        if (overlay.t2_mpp_dec_mono_ns > 0 && overlay.t3_framehub_select_mono_ns > overlay.t2_mpp_dec_mono_ns) {
            b.dec_to_select_us = (overlay.t3_framehub_select_mono_ns - overlay.t2_mpp_dec_mono_ns) / 1000;
        }
        if (overlay.t3_framehub_select_mono_ns > overlay.t0_capture_mono_ns) {
            b.capture_to_select_us = (overlay.t3_framehub_select_mono_ns - overlay.t0_capture_mono_ns) / 1000;
        }
    }

    if (overlay.t4_mpp_enc_mono_ns > 0) {
        if (overlay.t3_framehub_select_mono_ns > 0 && overlay.t4_mpp_enc_mono_ns > overlay.t3_framehub_select_mono_ns) {
            b.select_to_render_us = (overlay.t4_mpp_enc_mono_ns - overlay.t3_framehub_select_mono_ns) / 1000;
        }
        if (overlay.t4_mpp_enc_mono_ns > overlay.t0_capture_mono_ns) {
            b.total_pipeline_us = (overlay.t4_mpp_enc_mono_ns - overlay.t0_capture_mono_ns) / 1000;
        }
    }

    return b;
}

// update(): 上游视频管线线程将处理完成的成品帧写入指定源通道
// - source: 帧来源枚举，标识该帧属于哪路视频源（如通道A、通道B）
// - frame: 处理完成后的 cv::Mat 图像，使用移动语义避免拷贝
// - timestamp: 系统时钟时间戳，记录帧生成时刻
// - capture_mono_ns: 单调时钟采集时刻（纳秒），用于跨源时间对齐
// - overlay: 叠加层信息（检测框、帧率统计、分辨率等元数据）
void FrameHub::update(FrameSource source, cv::Mat&& frame,
                      std::chrono::system_clock::time_point timestamp,
                      int64_t capture_mono_ns,
                      FrameOverlay overlay) {
    // 空帧直接丢弃，不更新槽位
    if (frame.empty()) {
        return;
    }

    // 确保 T0 (t0_capture_mono_ns) 正确填充
    if (overlay.t0_capture_mono_ns <= 0 && capture_mono_ns > 0) {
        overlay.t0_capture_mono_ns = capture_mono_ns;
    }

    // 将 FrameSource 枚举转换为数组下标，每个源对应一个独立的槽位
    const size_t idx = static_cast<size_t>(source);
    auto& slot = slots_[idx];

    // 用 shared_ptr 托管最新帧：
    // 读取方只拿共享引用，不需要每次 clone 整张图，适合"单写多读"的最新帧场景。
    auto holder = std::make_shared<cv::Mat>(std::move(frame));

    std::shared_ptr<cv::Mat> retired_frame;
    DmaFrame retired_dma;
    FrameSnapshot retired_snapshot;
    {
        // 对当前源槽位加锁，保证写入操作的原子性
        std::lock_guard<std::mutex> lock(slot.mtx);
        retired_frame = std::move(slot.frame);
        retired_dma = std::move(slot.dma);
        slot.frame = std::move(holder);          // 更新最新帧指针（共享所有权）
        slot.dma = {};
        slot.timestamp = timestamp;               // 记录系统时钟时间戳
        slot.capture_mono_ns = capture_mono_ns;   // 记录单调时钟纳秒时间戳
        slot.overlay = std::move(overlay);        // 更新叠加层信息（检测框等）
        slot.seq++;                               // 递增帧序号，用于轻量通知机制
        slot.has_frame = true;                    // 标记该槽位已有有效帧数据
        // 将当前快照推入同步队列，供 takeSynchronized() 进行跨源时间对齐
        const size_t queue_depth = sync_queue_depth_.load(std::memory_order_relaxed);
        if (slot.sync_queue.size() >= queue_depth) {
            slot.sync_queue.popFront(retired_snapshot);
            ++slot.sync_overflow_drops;           // 记录因队列满而丢弃的帧数
        }
        slot.sync_queue.pushBack(FrameSnapshot{
            slot.frame, {}, timestamp, capture_mono_ns, slot.seq, slot.overlay});
    }
    // 只要有新帧写入，就广播唤醒等待者（典型使用者是 MosaicStreamPipeline）。
    slot.cv.notify_all();
}

void FrameHub::updateDma(FrameSource source, DmaFrame frame,
                         std::chrono::system_clock::time_point timestamp,
                         int64_t capture_mono_ns,
                         FrameOverlay overlay) {
    if (!frame.valid()) return;
    if (overlay.t0_capture_mono_ns <= 0 && capture_mono_ns > 0) {
        overlay.t0_capture_mono_ns = capture_mono_ns;
    }
    const size_t idx = static_cast<size_t>(source);
    auto& slot = slots_[idx];
    std::shared_ptr<cv::Mat> retired_frame;
    DmaFrame retired_dma;
    FrameSnapshot retired_snapshot;
    {
        std::lock_guard<std::mutex> lock(slot.mtx);
        retired_frame = std::move(slot.frame);
        retired_dma = std::move(slot.dma);
        slot.dma = std::move(frame);
        slot.timestamp = timestamp;
        slot.capture_mono_ns = capture_mono_ns;
        slot.overlay = std::move(overlay);
        ++slot.seq;
        slot.has_frame = true;
        const size_t queue_depth = sync_queue_depth_.load(std::memory_order_relaxed);
        if (slot.sync_queue.size() >= queue_depth) {
            slot.sync_queue.popFront(retired_snapshot);
            ++slot.sync_overflow_drops;
        }
        slot.sync_queue.pushBack(FrameSnapshot{
            nullptr, slot.dma, timestamp, capture_mono_ns, slot.seq, slot.overlay});
    }
    slot.cv.notify_all();
}

void FrameHub::clear() {
    for (auto& slot : slots_) {
        std::shared_ptr<cv::Mat> retired_frame;
        DmaFrame retired_dma;
        std::array<std::optional<FrameSnapshot>, kMaxFrameSyncQueueDepth> retired;
        size_t retired_count = 0;
        {
            std::lock_guard<std::mutex> lock(slot.mtx);
            retired_frame = std::move(slot.frame);
            retired_dma = std::move(slot.dma);
            while (!slot.sync_queue.empty()) {
                retired[retired_count++].emplace(
                    std::move(slot.sync_queue.front()));
                slot.sync_queue.popFront();
            }
            slot.has_frame = false;
        }
    }
}

// get(shared_ptr): 以共享指针形式读取指定源的最新帧，避免深拷贝
// - source: 要读取的视频源枚举
// - frame_out: 输出参数，接收最新帧的 shared_ptr（共享底层数据，零拷贝）
// - ts_out: 输出参数，接收该帧的系统时间戳
// - 返回值: true 表示读取成功，false 表示该源尚无有效帧
bool FrameHub::get(FrameSource source, std::shared_ptr<cv::Mat>& frame_out,
                   std::chrono::system_clock::time_point& ts_out) const {
    const size_t idx = static_cast<size_t>(source);
    const auto& slot = slots_[idx];

    // 加锁读取，保证与写入线程的互斥
    std::lock_guard<std::mutex> lock(slot.mtx);
    // 检查槽位是否已有有效帧数据
    if (!slot.has_frame || !slot.frame || slot.frame->empty()) {
        return false;
    }
    frame_out = slot.frame;   // 共享指针赋值，引用计数+1，底层像素数据不拷贝
    ts_out = slot.timestamp;  // 返回帧对应的时间戳
    return true;
}

// get(cv::Mat): 以 cv::Mat 引用形式读取最新帧（浅拷贝 header）
// - 返回的 cv::Mat 与槽内数据共享底层像素缓冲，适合只读消费
// - 如果下游需要长期持有该帧（可能被后续写入覆盖），应自行 clone()
bool FrameHub::get(FrameSource source, cv::Mat& frame_out,
                   std::chrono::system_clock::time_point& ts_out) const {
    std::shared_ptr<cv::Mat> ptr;
    if (!get(source, ptr, ts_out)) {
        return false;
    }
    // 这里返回的是浅拷贝 header，共享底层像素；
    // 适合下游只读消费。如果下游要长期持有并可能被后续覆盖，应自行 clone。
    frame_out = *ptr;
    return true;
}

// waitForNew(): 阻塞等待指定源的新帧到来，使用条件变量避免忙等轮询
// - source: 要等待的视频源枚举
// - last_seq: 调用方已知的最新帧序号，仅当 seq > last_seq 时返回
// - timeout: 最大等待时长，超时后返回 false
// - 返回值: true 表示在超时前等到新帧，false 表示超时
bool FrameHub::waitForNew(FrameSource source, uint64_t last_seq,
                          std::chrono::milliseconds timeout) const {
    const size_t idx = static_cast<size_t>(source);
    const auto& slot = slots_[idx];

    // 使用 unique_lock 以支持条件变量的 wait_for
    std::unique_lock<std::mutex> lock(slot.mtx);
    // 等待直到 slot.seq > last_seq（有新帧写入）或超时
    return slot.cv.wait_for(lock, timeout, [&slot, last_seq]() {
        return slot.seq > last_seq;
    });
}

// snapshot(): 批量读取多个源的最新帧元数据快照（不含像素数据的深拷贝）
// - sources: 要快照的源列表
// - out: 输出参数，每个源的 FrameSnapshot（共享像素指针、时间戳、序号等）
void FrameHub::snapshot(const SourceArray& sources,
                        SnapshotArray& out) const {
    out.fill(FrameSnapshot{});
    const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    for (size_t i = 0; i < sources.size(); ++i) {
        // 逐个源加锁读取元数据，不持有跨源锁以避免死锁
        const size_t idx = static_cast<size_t>(sources[i]);
        const auto& slot = slots_[idx];

        std::lock_guard<std::mutex> lock(slot.mtx);
        out[i].seq = slot.seq;                        // 帧序号
        out[i].timestamp = slot.timestamp;             // 系统时间戳
        out[i].capture_mono_ns = slot.capture_mono_ns; // 单调时钟纳秒
        out[i].overlay = slot.overlay;                 // 叠加层元数据
        if (out[i].overlay.t0_capture_mono_ns <= 0 && out[i].capture_mono_ns > 0) {
            out[i].overlay.t0_capture_mono_ns = out[i].capture_mono_ns;
        }
        if (out[i].overlay.t3_framehub_select_mono_ns <= 0 && slot.has_frame) {
            out[i].overlay.t3_framehub_select_mono_ns = now_ns;
        }
        out[i].dma = slot.dma;
        // 仅当有有效帧时才共享像素指针，否则保持 nullptr
        if (slot.has_frame && slot.frame && !slot.frame->empty()) {
            out[i].frame = slot.frame;
        }
    }
}

// takeSynchronized(): 从两个源的同步队列中取出一对时间对齐的帧
// - first/second: 两个要同步的视频源（如彩色/深度双摄）
// - threshold_ns: 时间差阈值（纳秒），两帧的 capture_mono_ns 差值必须 <= 该值
// - out: 输出参数，包含匹配成功的两个快照及统计信息
// - 返回值: true 表示找到一对时间对齐的帧，false 表示未找到
// - 算法: 比较两个队列的队首帧时间，丢弃较旧者，直到找到一对时间差在阈值内的帧
bool FrameHub::takeSynchronized(FrameSource first, FrameSource second,
                                int64_t threshold_ns, SyncResult& out) {
    auto& left = slots_[static_cast<size_t>(first)];
    auto& right = slots_[static_cast<size_t>(second)];
    // 调用方可能复用 out；旧输出和被淘汰帧都在 scoped_lock 之后析构，
    // 避免 DMA 回收阻塞两个槽位锁。
    FrameSnapshot retired_first = std::move(out.first);
    FrameSnapshot retired_second = std::move(out.second);
    std::array<std::optional<FrameSnapshot>,
               2 * kMaxFrameSyncQueueDepth> retired_snapshots;
    size_t retired_count = 0;
    // scoped_lock 同时锁定两个槽位，避免死锁（C++17 特性）
    std::scoped_lock lock(left.mtx, right.mtx);
    // 收集此前因队列满而丢弃的帧数统计
    out.dropped_first += left.sync_overflow_drops;
    out.dropped_second += right.sync_overflow_drops;
    left.sync_overflow_drops = 0;   // 清零已统计的丢弃计数
    right.sync_overflow_drops = 0;
    if (left.sync_queue.empty() || right.sync_queue.empty()) return false;

    // 按时间顺序消费，不能每次跳到“最新合法帧”。MPP可能一次回调多帧；
    // 直接选最新帧会固定删除同批的前帧，使画面独立帧率低于输入帧率。
    // 队列本身有严格深度上限，因此顺序配对不会无限积压。
    while (!left.sync_queue.empty() && !right.sync_queue.empty()) {
        const int64_t left_ns = left.sync_queue.front().capture_mono_ns;
        const int64_t right_ns = right.sync_queue.front().capture_mono_ns;
        if (left_ns <= 0) {
            retired_snapshots[retired_count++].emplace(
                std::move(left.sync_queue.front()));
            left.sync_queue.popFront();
            ++out.dropped_first;
            continue;
        }
        if (right_ns <= 0) {
            retired_snapshots[retired_count++].emplace(
                std::move(right.sync_queue.front()));
            right.sync_queue.popFront();
            ++out.dropped_second;
            continue;
        }

        const int64_t delta = left_ns - right_ns;
        if (std::llabs(delta) <= threshold_ns) {
            out.first = std::move(left.sync_queue.front());
            out.second = std::move(right.sync_queue.front());
            out.delta_ns = delta;
            left.sync_queue.popFront();
            right.sync_queue.popFront();

            const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            if (out.first.overlay.t0_capture_mono_ns <= 0 && out.first.capture_mono_ns > 0) {
                out.first.overlay.t0_capture_mono_ns = out.first.capture_mono_ns;
            }
            if (out.second.overlay.t0_capture_mono_ns <= 0 && out.second.capture_mono_ns > 0) {
                out.second.overlay.t0_capture_mono_ns = out.second.capture_mono_ns;
            }
            if (out.first.overlay.t3_framehub_select_mono_ns <= 0) {
                out.first.overlay.t3_framehub_select_mono_ns = now_ns;
            }
            if (out.second.overlay.t3_framehub_select_mono_ns <= 0) {
                out.second.overlay.t3_framehub_select_mono_ns = now_ns;
            }
            return true;
        }

        // 较旧一侧的队首已经超出允许窗口，后续对侧帧只会更新，不可能再匹配。
        if (left_ns < right_ns) {
            retired_snapshots[retired_count++].emplace(
                std::move(left.sync_queue.front()));
            left.sync_queue.popFront();
            ++out.dropped_first;
        } else {
            retired_snapshots[retired_count++].emplace(
                std::move(right.sync_queue.front()));
            right.sync_queue.popFront();
            ++out.dropped_second;
        }
    }
    return false;
}

bool FrameHub::takeSynchronizedGroup(const SourceArray& sources,
                                     int64_t threshold_ns,
                                     SyncGroupResult& out) {
    constexpr size_t kMaxRetiredSnapshots =
        kMosaicSourceCount * (kMaxFrameSyncQueueDepth + 1);
    // 必须先于 locks 声明，使 DMA 租约在所有槽位锁释放之后才析构。
    std::array<std::optional<FrameSnapshot>, kMaxRetiredSnapshots>
        retired_snapshots;
    size_t retired_count = 0;
    for (auto& frame : out.frames) {
        if (frame.frame || frame.dma.lease) {
            retired_snapshots[retired_count++].emplace(std::move(frame));
        }
        frame = {};
    }
    out.dropped.fill(0);
    out.source_count = sources.size();
    out.span_ns = 0;

    // 所有槽位始终按数组顺序加锁，避免与任意源排列产生锁顺序反转。
    std::array<std::unique_lock<std::mutex>, kMosaicSourceCount> locks;
    for (size_t i = 0; i < slots_.size(); ++i) {
        locks[i] = std::unique_lock<std::mutex>(slots_[i].mtx);
    }

    std::array<Slot*, kMosaicSourceCount> selected{};
    size_t selected_count = 0;
    std::array<bool, static_cast<size_t>(FrameSource::Count)> seen{};
    for (size_t i = 0; i < sources.size(); ++i) {
        const size_t index = static_cast<size_t>(sources[i]);
        if (index >= slots_.size() || seen[index]) return false;
        seen[index] = true;
        Slot& slot = slots_[index];
        out.dropped[i] += slot.sync_overflow_drops;
        slot.sync_overflow_drops = 0;
        selected[selected_count++] = &slot;
    }

    // 历史队列用于吸收各源到达抖动，但实时拼接不能从最旧帧逐组补做。
    // 以所有源都已经到达的最新公共时刻为目标，每路选择离它最近的帧，
    // 再进入下方严格阈值匹配，避免 queue_depth 固定转化为画面延迟。
    int64_t newest_common_ns = std::numeric_limits<int64_t>::max();
    for (size_t i = 0; i < selected_count; ++i) {
        auto& queue = selected[i]->sync_queue;
        while (!queue.empty() && queue.front().capture_mono_ns <= 0) {
            retired_snapshots[retired_count++].emplace(std::move(queue.front()));
            queue.popFront();
            ++out.dropped[i];
        }
        if (queue.empty()) return false;
        newest_common_ns = std::min(newest_common_ns, queue.back().capture_mono_ns);
    }
    for (size_t i = 0; i < selected_count; ++i) {
        auto& queue = selected[i]->sync_queue;
        size_t best_index = 0;
        int64_t best_distance =
            std::llabs(queue.front().capture_mono_ns - newest_common_ns);
        for (size_t candidate = 1; candidate < queue.size(); ++candidate) {
            const int64_t distance =
                std::llabs(queue[candidate].capture_mono_ns - newest_common_ns);
            if (distance <= best_distance) {
                best_distance = distance;
                best_index = candidate;
            }
        }
        while (best_index > 0) {
            retired_snapshots[retired_count++].emplace(std::move(queue.front()));
            queue.popFront();
            ++out.dropped[i];
            --best_index;
        }
    }

    while (true) {
        int64_t minimum_ns = std::numeric_limits<int64_t>::max();
        int64_t maximum_ns = 0;
        for (size_t i = 0; i < selected_count; ++i) {
            auto& queue = selected[i]->sync_queue;
            while (!queue.empty() && queue.front().capture_mono_ns <= 0) {
                retired_snapshots[retired_count++].emplace(std::move(queue.front()));
                queue.popFront();
                ++out.dropped[i];
            }
            if (queue.empty()) return false;
            minimum_ns = std::min(minimum_ns, queue.front().capture_mono_ns);
            maximum_ns = std::max(maximum_ns, queue.front().capture_mono_ns);
        }

        if (maximum_ns - minimum_ns <= threshold_ns) {
            const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            for (size_t i = 0; i < selected_count; ++i) {
                Slot* slot = selected[i];
                out.frames[i] = std::move(slot->sync_queue.front());
                slot->sync_queue.popFront();
                if (out.frames[i].overlay.t0_capture_mono_ns <= 0 && out.frames[i].capture_mono_ns > 0) {
                    out.frames[i].overlay.t0_capture_mono_ns = out.frames[i].capture_mono_ns;
                }
                if (out.frames[i].overlay.t3_framehub_select_mono_ns <= 0) {
                    out.frames[i].overlay.t3_framehub_select_mono_ns = now_ns;
                }
            }
            out.span_ns = maximum_ns - minimum_ns;
            return true;
        }

        // 任何早于最新队首减去同步窗口的帧都不可能与当前或未来帧配对。
        bool discarded = false;
        const int64_t oldest_allowed_ns = maximum_ns - threshold_ns;
        for (size_t i = 0; i < selected_count; ++i) {
            auto& queue = selected[i]->sync_queue;
            while (!queue.empty() &&
                   queue.front().capture_mono_ns < oldest_allowed_ns) {
                retired_snapshots[retired_count++].emplace(std::move(queue.front()));
                queue.popFront();
                ++out.dropped[i];
                discarded = true;
            }
            if (queue.empty()) return false;
        }
        if (!discarded) return false;
    }
}

void FrameHub::setSyncQueueDepth(size_t depth) {
    const size_t bounded_depth =
        std::clamp(depth, size_t{2}, kMaxFrameSyncQueueDepth);

    // 同时锁定全部源后再发布新深度，避免生产者观察到“新深度+旧队列”。
    // retired 必须先声明，保证它在 locks 释放之后才销毁 DMA 租约。
    std::array<std::optional<FrameSnapshot>,
               kMosaicSourceCount * kMaxFrameSyncQueueDepth> retired;
    size_t retired_count = 0;
    std::array<std::unique_lock<std::mutex>, kMosaicSourceCount> locks;
    for (size_t i = 0; i < slots_.size(); ++i) {
        locks[i] = std::unique_lock<std::mutex>(slots_[i].mtx);
    }
    sync_queue_depth_.store(bounded_depth, std::memory_order_relaxed);
    for (auto& slot : slots_) {
        while (slot.sync_queue.size() > bounded_depth) {
            retired[retired_count++].emplace(
                std::move(slot.sync_queue.front()));
            slot.sync_queue.popFront();
            ++slot.sync_overflow_drops;
        }
    }
}

// seq(): 查询指定源的当前帧序号，用于轻量轮询判断是否有新帧
// - 返回该源槽位的当前 seq 值，每次 update() 都会递增
uint64_t FrameHub::seq(FrameSource source) const {
    const size_t idx = static_cast<size_t>(source);
    const auto& slot = slots_[idx];
    std::lock_guard<std::mutex> lock(slot.mtx);
    return slot.seq;
}

bool FrameHub::getLatencyMetrics(FrameSource source, AggregateLatencyMetrics& out) const {
    const size_t idx = static_cast<size_t>(source);
    if (idx >= slots_.size()) return false;
    const auto& slot = slots_[idx];
    std::lock_guard<std::mutex> lock(slot.mtx);
    out = slot.latency_metrics.snapshot();
    return true;
}

FrameHub::AggregateLatencyMetrics FrameHub::getOverallLatencyMetrics() const {
    AggregateLatencyMetrics overall{};
    auto combineMetricStats = [](LatencyMetricStats& dst, const LatencyMetricStats& src) {
        if (src.count == 0) return;
        if (dst.count == 0) {
            dst = src;
            return;
        }
        dst.count += src.count;
        dst.sum_us += src.sum_us;
        if (src.min_us < dst.min_us) dst.min_us = src.min_us;
        if (src.max_us > dst.max_us) dst.max_us = src.max_us;
        if (src.high_watermark_us > dst.high_watermark_us) {
            dst.high_watermark_us = src.high_watermark_us;
        }
        dst.last_us = src.last_us;
        dst.avg_us = static_cast<double>(dst.sum_us) / dst.count;
    };

    for (const auto& slot : slots_) {
        AggregateLatencyMetrics m;
        {
            std::lock_guard<std::mutex> lock(slot.mtx);
            m = slot.latency_metrics.snapshot();
        }
        combineMetricStats(overall.source_enc, m.source_enc);
        combineMetricStats(overall.net_dec, m.net_dec);
        combineMetricStats(overall.dec_to_select, m.dec_to_select);
        combineMetricStats(overall.capture_to_select, m.capture_to_select);
        combineMetricStats(overall.select_to_render, m.select_to_render);
        combineMetricStats(overall.total_pipeline, m.total_pipeline);
    }
    return overall;
}

void FrameHub::recordLatencySample(FrameSource source, const FrameOverlay& overlay) {
    const size_t idx = static_cast<size_t>(source);
    if (idx >= slots_.size()) return;
    auto& slot = slots_[idx];
    StageBreakdownUs breakdown = calculateStageBreakdownUs(overlay);
    std::lock_guard<std::mutex> lock(slot.mtx);
    slot.latency_metrics.updateFromBreakdown(breakdown);
}

void FrameHub::recordLatencySample(FrameSource source, int64_t t0_ns, int64_t t2_ns, int64_t t3_ns, int64_t t4_ns, int64_t t1_ns) {
    FrameOverlay tmp;
    tmp.t0_capture_mono_ns = t0_ns;
    tmp.t1_source_enc_mono_ns = t1_ns;
    tmp.t2_mpp_dec_mono_ns = t2_ns;
    tmp.t3_framehub_select_mono_ns = t3_ns;
    tmp.t4_mpp_enc_mono_ns = t4_ns;
    recordLatencySample(source, tmp);
}

void FrameHub::resetLatencyMetrics(FrameSource source) {
    const size_t idx = static_cast<size_t>(source);
    if (idx >= slots_.size()) return;
    auto& slot = slots_[idx];
    std::lock_guard<std::mutex> lock(slot.mtx);
    slot.latency_metrics.reset();
}

void FrameHub::resetAllLatencyMetrics() {
    for (auto& slot : slots_) {
        std::lock_guard<std::mutex> lock(slot.mtx);
        slot.latency_metrics.reset();
    }
}

} // namespace pipeline
