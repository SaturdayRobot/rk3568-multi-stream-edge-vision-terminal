#include "storage/event_recorder.h"
#include "storage/recording_uploader.h"

#include <algorithm>    // std::max, std::count, std::sort
#include <chrono>       // 系统时钟和高精度计时
#include <cstdio>       // C 标准 IO（兼容 FFmpeg C API）
#include <cstring>      // std::memcpy 用于复制编解码头数据
#include <filesystem>   // 目录创建、文件重命名、文件大小查询
#include <iomanip>      // std::put_time 用于格式化时间字符串
#include <iostream>     // 控制台输出调试信息
#include <sstream>      // 字符串流，用于拼接文件名和类型名称
#include <sys/statvfs.h> // statvfs 系统调用，获取磁盘空间信息

// FFmpeg C API —— 用于 MP4 复用（muxing）
extern "C" {
#include <libavformat/avformat.h> // AVFormatContext, avformat_alloc_output_context2 等
#include <libavutil/avutil.h>     // AVRational, av_rescale_q 等工具宏
#include <libavutil/mem.h>        // av_mallocz 内存分配
#include <libavutil/opt.h>        // av_dict_set 字典选项设置
}

#include "platform/runtime/thread_runtime.h" // 线程运行时配置（设置线程名称和调度策略）

namespace recording {
namespace {

// 获取当前系统真实时间的毫秒值（自 Unix 纪元起）
// 返回值: 毫秒级 Unix 时间戳
int64_t nowRealMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count(); // system_clock 返回墙上时间（可被 NTP 调整）
}

// 事件窗口使用原始采集时钟；媒体 PTS 只负责恒定帧率播放。
// 兼容旧调用方未填写 capture_mono_ns 的编码包。
int64_t packetCaptureNs(const EncodedPacket& packet) {
    return packet.capture_mono_ns > 0 ? packet.capture_mono_ns : packet.pts_ns;
}

// 将毫秒时间戳转换为文件名友好的日期时间字符串（YYYYMMDD_HHMMSS 格式）
// 参数 real_ms: 真实时间的毫秒值
// 返回值: 如 "20260105_143025" 格式的时间字符串
std::string timestampForFile(int64_t real_ms) {
    const std::time_t value = static_cast<std::time_t>(real_ms / 1000); // 毫秒转秒
    std::tm local{};
    localtime_r(&value, &local); // 线程安全的本地时间转换
    std::ostringstream out;
    out << std::put_time(&local, "%Y%m%d_%H%M%S"); // 格式化为紧凑时间串
    return out.str();
}

// 将事件类型集合拼接为字符串，用于文件名或元数据
// 参数 types: 事件类型集合
// 参数 separator: 分隔符（如 "_" 用于文件名，"," 用于元数据）
// 返回值: 以分隔符连接的 事件类型名称字符串
std::string joinTypes(const std::set<EventType>& types, const char* separator) {
    std::ostringstream out;
    bool first = true;
    for (const auto type : types) {
        if (!first) out << separator; // 非首项时加入分隔符
        first = false;
        out << eventTypeName(type);   // 将枚举转为可读名称
    }
    return out.str();
}

uint64_t detectionKey(EventType type, int camera_id) {
    return (static_cast<uint64_t>(static_cast<uint8_t>(type)) << 32) |
           static_cast<uint32_t>(camera_id);
}

}  // namespace

// 将 EventType 枚举转换为对应的可读字符串名称
// 参数 type: 事件类型枚举值
// 返回值: C 字符串，未知类型返回 "Unknown"
const char* eventTypeName(EventType type) {
    switch (type) {
    case EventType::Person:          return "Person";          // 人员检测事件
    case EventType::Cat:             return "Cat";             // 猫检测事件
    case EventType::Dog:             return "Dog";             // 狗检测事件
    case EventType::Fire:            return "Fire";            // 火焰检测事件
    case EventType::Smoke:           return "Smoke";           // 烟雾检测事件
    case EventType::Ppe:             return "Ppe";             // 安全防护装备事件
    case EventType::SiloVolume:      return "SiloVolume";      // 料仓容积事件
    case EventType::WasteSackLevel:  return "WasteSackLevel";  // 废料袋料位事件
    case EventType::Handle:          return "Handle";          // 手柄操作事件
    case EventType::TrafficLed:      return "TrafficLed";      // 交通信号灯事件
    case EventType::SensorAlarm:     return "SensorAlarm";     // 传感器告警事件
    case EventType::ManualTrigger:   return "Manual";          // 手动触发事件
    case EventType::RtspDisconnected: return "RtspDisconnected"; // RTSP 断开事件
    }
    return "Unknown"; // 未识别的枚举值，返回未知标识
}

// ============================================================================
// EventRecorder::Muxer 类实现 —— FFmpeg MP4 复用器
//
// 职责：将 H.264 裸流帧封装为 MP4 容器格式。
// 使用 FFmpeg 的 libavformat 库，输出分片 MP4（fragmented MP4），
// 即使录制异常中断，已写入的片段也可以播放。
// ============================================================================
class EventRecorder::Muxer {
public:
    // 析构函数：自动关闭并释放 FFmpeg 资源，不写 trailer（异常关闭）
    ~Muxer() { close(false); }

    // 打开 MP4 复用器并写入文件头
    // 参数 temp_path: 临时文件路径（以 .part 结尾，完成后重命名）
    // 参数 header: H.264 编解码头数据（SPS + PPS），写入 extradata 供解码器使用
    // 参数 width: 视频帧宽度（像素）
    // 参数 height: 视频帧高度（像素）
    // 返回值: true=打开成功并写入头信息，false=失败
    bool open(const std::string& temp_path, const std::vector<uint8_t>& header,
              int width, int height) {
        close(false); // 先关闭之前可能残留的上下文
        // 创建 MP4 格式的输出上下文
        if (avformat_alloc_output_context2(&context_, nullptr, "mp4", temp_path.c_str()) < 0 ||
            !context_) {
            return false;
        }
        // 创建视频流
        AVStream* stream = avformat_new_stream(context_, nullptr);
        if (!stream) return false;
        // 设置时间基：90000 是 MP4 标准时间基（便于精确的 PTS/DTS 计算）
        stream->time_base = AVRational{1, 90000};
        stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;       // 视频流类型
        stream->codecpar->codec_id = AV_CODEC_ID_H264;           // H.264 编码
        stream->codecpar->width = width;                         // 帧宽度
        stream->codecpar->height = height;                       // 帧高度
        // 分配 extradata 空间并复制 H.264 编解码头（SPS/PPS）
        // + AV_INPUT_BUFFER_PADDING_SIZE 是 FFmpeg 的安全填充，防止读取越界
        stream->codecpar->extradata = static_cast<uint8_t*>(
            av_mallocz(header.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        if (!stream->codecpar->extradata) return false;
        std::memcpy(stream->codecpar->extradata, header.data(), header.size()); // 复制头数据
        stream->codecpar->extradata_size = static_cast<int>(header.size());     // 记录头大小

        // 打开输出文件（某些格式不需要文件 IO，通过 AVFMT_NOFILE 判断）
        if (!(context_->oformat->flags & AVFMT_NOFILE) &&
            avio_open(&context_->pb, temp_path.c_str(), AVIO_FLAG_WRITE) < 0) {
            return false;
        }
        // 设置分片 MP4 选项：每个关键帧处创建新的 moof 分片
        // frag_keyframe: 在关键帧处分片
        // empty_moov: 初始 moov 为空（适合流式写入）
        // default_base_moof: 使用默认的 moof 基准
        AVDictionary* options = nullptr;
        av_dict_set(&options, "movflags", "frag_keyframe+empty_moov+default_base_moof", 0);
        const int result = avformat_write_header(context_, &options); // 写入文件头（含 extradata）
        av_dict_free(&options); // 释放字典资源
        if (result < 0) return false;
        temp_path_ = temp_path;          // 记录临时路径
        header_written_ = true;          // 标记头已写入，允许后续写帧
        return true;
    }

    // 向 MP4 文件写入一帧编码数据
    // 参数 packet: 编码包（含数据、PTS、DTS、是否关键帧等）
    // 返回值: true=写入成功，false=失败
    bool write(const EncodedPacket& packet) {
        if (!context_ || !header_written_ || packet.data.empty()) return false;
        // 将第一个数据包的 PTS 作为时间基准，后续帧转为相对时间
        if (base_pts_ns_ < 0) base_pts_ns_ = packet.pts_ns;
        AVPacket output{};
        av_init_packet(&output);                     // 初始化 AVPacket
        // FFmpeg 旧 AVPacket ABI 使用可写指针，但 mux 路径只读应用持有的码流。
        output.data = const_cast<uint8_t*>(packet.data.data());
        output.size = static_cast<int>(packet.data.size()); // 帧数据大小
        output.stream_index = 0;                      // 视频流索引（始终为第一条流）
        // 时间基转换：纳秒基 -> 流时间基（90000）
        const AVRational ns_base{1, 1000000000};      // 纳秒时间基
        const AVRational stream_base{1, 90000};       // MP4 流时间基
        // pts = (当前包 pts - 基准 pts) 做时间基转换，确保不小于 0
        output.pts = av_rescale_q(std::max<int64_t>(0, packet.pts_ns - base_pts_ns_),
                                  ns_base, stream_base);
        // dts 同理（解码时间戳可能早于 pts）
        output.dts = av_rescale_q(std::max<int64_t>(0, packet.dts_ns - base_pts_ns_),
                                  ns_base, stream_base);
        // duration 最小为 1 个单位，避免为零导致播放器异常
        output.duration = std::max<int64_t>(1,
            av_rescale_q(packet.duration_ns, ns_base, stream_base));
        // 标记关键帧标志
        if (packet.key_frame) output.flags |= AV_PKT_FLAG_KEY;
        // 交错写入（对于只有一条视频流的 MP4 等同于直接写入）
        return av_interleaved_write_frame(context_, &output) >= 0;
    }

    // 关闭复用器，释放 FFmpeg 资源
    // 参数 write_trailer: true=写入 MP4 文件尾（正常关闭），false=跳过（异常中断）
    // 返回值: true=关闭成功，false=过程中有错误
    bool close(bool write_trailer) {
        if (!context_) return true; // 如果没有打开任何上下文，直接返回成功
        bool ok = true;
        if (header_written_ && write_trailer)
            ok = av_write_trailer(context_) >= 0; // 写入 moov 等尾部元数据
        if (!(context_->oformat->flags & AVFMT_NOFILE) && context_->pb) {
            if (avio_closep(&context_->pb) < 0) ok = false; // 关闭文件 IO
        }
        avformat_free_context(context_); // 释放整个 AVFormatContext
        context_ = nullptr;
        header_written_ = false;
        base_pts_ns_ = -1; // 重置时间基准
        return ok;
    }

private:
    AVFormatContext* context_ = nullptr; // FFmpeg 格式上下文（输出文件的抽象）
    bool header_written_ = false;        // 文件头是否已写入（标志位）
    int64_t base_pts_ns_ = -1;           // 时间基准（首个数据包的 PTS 纳秒值），-1 表示未设置
    std::string temp_path_;              // 临时文件路径（用于调试）
};

// ============================================================================
// EventRecorder 类实现
// ============================================================================

// 构造函数：保存配置并初始化编码包有界阻塞队列
// 参数 config: 录像器配置（包含所有可调参数）
EventRecorder::EventRecorder(RecorderConfig config)
    : config_(std::move(config)),
      packet_queue_(static_cast<size_t>(std::clamp(
                        config_.packet_queue_size, 32,
                        static_cast<int>(kMaxPacketQueueCapacity))),
                    pipeline::QueueMode::Bounded),
      pending_events_(static_cast<size_t>(std::clamp(
          config_.pending_event_capacity, 1,
          static_cast<int>(kMaxPendingEventCapacity)))),
      ring_(static_cast<size_t>(std::clamp(
          config_.ring_packet_capacity, 1,
          static_cast<int>(kMaxRingPacketCapacity)))),
      ring_bytes_capacity_(static_cast<size_t>(
          std::clamp(config_.ring_max_mb, 1, 512)) * 1024U * 1024U) {}

// 析构函数：停止录像器，等待工作线程结束
EventRecorder::~EventRecorder() { stop(); }

// 启动录像器：初始化编解码头信息、创建输出目录、启动工作线程
// 参数 codec_header: H.264 编解码头（SPS + PPS 二进制数据）
// 参数 width: 视频帧宽度（像素）
// 参数 height: 视频帧高度（像素）
// 返回值: true=启动成功或已启用配置, false=初始化失败
bool EventRecorder::start(const std::vector<uint8_t>& codec_header, int width, int height) {
    if (!config_.enabled) return true;  // 配置未启用，直接返回成功（避免无意义操作）
    if (running_.exchange(true)) return true; // 原子交换，已在运行则忽略本次调用
    lifecycle_.reset();
    muxer_.reset();
    codec_header_ = codec_header; // 保存编解码头数据
    width_ = width;              // 保存帧宽度
    height_ = height;            // 保存帧高度
    std::error_code error;
    // 创建输出目录（如果已存在则无影响）
    std::filesystem::create_directories(config_.output_dir, error);
    // 目录创建失败或编解码头为空则初始化失败
    if (error || codec_header_.empty()) {
        std::cerr << "[EventRecorder] initialization failed: " << error.message() << '\n';
        running_.store(false); // 恢复运行标志
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(event_mutex_);
        pending_events_.clear();
        detection_history_.clear();
        detection_latched_.clear();
    }
    packet_queue_.reset();       // 重置队列状态（丢弃残留数据）
    cleanupRetention();          // 启动时先清理旧文件，确保存储空间充足
    worker_ = std::thread(&EventRecorder::workerLoop, this); // 启动工作线程
    return true;
}

// 停止录像器：设置停止标志、关闭队列、等待工作线程结束
void EventRecorder::stop() {
    if (!running_.exchange(false)) return; // 原子设置为 false，返回旧值判断是否已在运行中
    packet_queue_.close(); // 关闭阻塞队列，使 workerLoop 中的 pop 能正常退出
    if (worker_.joinable()) worker_.join(); // 等待工作线程结束
    lifecycle_.reset();
    muxer_.reset();
}

// 提交编码包到内部队列（由编码器线程调用）
// 参数 packet: 编码包的共享指针，为空则不处理
void EventRecorder::submitPacket(std::shared_ptr<EncodedPacket> packet) {
    if (running_.load() && packet) packet_queue_.push(std::move(packet)); // 移动语义避免拷贝
}

// 直接触发事件（跳过检测确认逻辑，立即尝试开始录制）
// 参数 event: 事件信息（类型、时间戳、置信度、摄像头 ID）
void EventRecorder::trigger(const Event& event) {
    if (!running_.load()) return; // 录像器未运行，忽略
    std::lock_guard<std::mutex> lock(event_mutex_);
    enqueueEventLocked(event);
}

// 更新检测状态（带滑动窗口确认防抖）
// 参数 type: 事件类型
// 参数 detected: 当前帧的检测结果（true=检测到）
// 参数 mono_ns: 单调时钟纳秒值（用于 PTS 关联）
// 参数 real_ms: 真实时间毫秒值（用于文件命名）
// 参数 camera_id: 触发事件的摄像头 ID
void EventRecorder::updateDetection(EventType type, bool detected, int64_t mono_ns,
                                    int64_t real_ms, int camera_id) {
    if (!running_.load()) return;
    {
        std::lock_guard<std::mutex> lock(event_mutex_);
        const auto raw_type = static_cast<unsigned>(type);
        if (raw_type > static_cast<unsigned>(EventType::RtspDisconnected) ||
            camera_id < -1 || camera_id > 6) {
            dropped_events_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // 每个“事件类型 + 摄像头”维护独立窗口，真实多机位之间不会互相清除状态。
        const uint64_t key = detectionKey(type, camera_id);
        auto& history = detection_history_[key];
        history.push_back(detected); // 记录当前帧的检测结果
        // 保持窗口大小不超过 confirm_window（滑动窗口截断）
        while (history.size() > static_cast<size_t>(std::max(1, config_.confirm_window))) {
            history.pop_front(); // 丢弃最旧的记录
        }
        // 统计窗口内的正向检测次数
        const int positives = static_cast<int>(std::count(history.begin(), history.end(), true));
        auto& latched = detection_latched_[key];
        const bool confirmed =
            detected && positives >= std::max(1, config_.confirm_min_positive);
        // 只在阴性 -> 确认阳性的上升沿生成一次事件。持续阳性不再无限延长录像。
        if (confirmed && !latched) {
            enqueueEventLocked(Event{type, mono_ns, real_ms, 1.0F, camera_id});
            latched = true;
        } else if (positives == 0) {
            // 完整阴性窗口后重新布防，抑制单帧抖动导致重复触发。
            latched = false;
        }
    }
}

bool EventRecorder::enqueueEventLocked(const Event& event) {
    const auto raw_type = static_cast<unsigned>(event.type);
    if (raw_type > static_cast<unsigned>(EventType::RtspDisconnected) ||
        event.camera_id < -1 || event.camera_id > 6) {
        dropped_events_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    for (size_t index = 0; index < pending_events_.size(); ++index) {
        auto& pending = pending_events_[index];
        if (pending.type == event.type && pending.camera_id == event.camera_id) {
            pending = event;
            coalesced_events_.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }
    if (pending_events_.pushBackDropOld(event)) {
        dropped_events_.fetch_add(1, std::memory_order_relaxed);
    }
    return true;
}

// 设置录制完成回调函数
// 参数 callback: 回调函数，每次片段录制完成时调用
void EventRecorder::setCompletionCallback(CompletionCallback callback) {
    std::lock_guard<std::mutex> lock(event_mutex_);
    completion_callback_ = std::move(callback); // 移动语义，避免不必要的拷贝
}

// 设置录制上传器
// 参数 uploader: 上传器智能指针，nullptr 表示禁用上传
void EventRecorder::setUploader(std::shared_ptr<RecordingUploader> uploader) {
    std::lock_guard<std::mutex> lock(event_mutex_);
    uploader_ = uploader;
}

// ============================================================================
// 工作线程主循环
//
// 工作流程：
//   1. 检查队列溢出（drop count 变化），如果溢出则放弃当前录制并清空缓冲区
//   2. 消费待处理事件队列，更新录像截止时间
//   3. 消费编码包队列，追加到环形缓冲区
//   4. 如果已请求开始录制且当前包是关键帧，则开始录制（从环形缓冲区回溯写入）
//   5. 如果正在录制中，持续写入帧，到达截止时间后完成录制
// ============================================================================
void EventRecorder::workerLoop() {
    // 设置工作线程的运行时属性（名称="event_recorder"，调度策略标签="event-record"）
    utils::applyThreadRuntime("event_recorder", "event-record");
    uint64_t observed_drops = packet_queue_.dropCount(); // 记录当前丢弃计数
    while (running_.load() || !packet_queue_.empty()) {   // 只要运行中或队列非空就继续循环
        // --- 步骤 1: 检测队列溢出 ---
        const uint64_t current_drops = packet_queue_.dropCount();
        if (current_drops != observed_drops) { // 丢弃计数变化，说明发生了溢出
            std::cerr << "[EventRecorder] packet queue overflow, dropped="
                      << (current_drops - observed_drops) << ", resetting at next IDR\n";
            observed_drops = current_drops;
            if (lifecycle_.recording) finishRecording(false); // 异常中断当前录制
            clearRing();                             // 清空环形缓冲区（数据已不连续）
        }
        // --- 步骤 2: 消费待处理事件 ---
        size_t event_count = 0;
        {
            std::lock_guard<std::mutex> lock(event_mutex_);
            while (!pending_events_.empty() &&
                   event_count < event_drain_scratch_.size()) {
                event_drain_scratch_[event_count++] = pending_events_.front();
                pending_events_.popFront();
            }
        }
        for (size_t index = 0; index < event_count; ++index) {
            processEvent(event_drain_scratch_[index]);
        }

        // --- 步骤 3: 从编码包队列中取出一个包 ---
        std::shared_ptr<EncodedPacket> packet;
        // 带超时的阻塞弹出：100ms 超时用于定期检查 running_ 状态
        if (!packet_queue_.pop(packet, std::chrono::milliseconds(100))) continue;
        if (!packet) continue;                       // 空包跳过
        if (appendRingPacket(packet)) {
            trimRing();                               // 时间、包数和字节三重限制
        }

        // --- 步骤 4: 尝试开始录制（需在关键帧处启动） ---
        bool started_with_snapshot = false;
        if (lifecycle_.start_requested && !lifecycle_.recording)
            started_with_snapshot = beginRecording(packet); // 在下一个关键帧处启动录制

        // --- 步骤 5: 在录制中写入帧 ---
        if (lifecycle_.recording && !started_with_snapshot) {
            if (!muxer_->write(*packet)) { // 尝试写入当前帧
                std::cerr << "[EventRecorder] packet write failed, closing damaged clip\n";
                finishRecording(false);    // 写入失败则中断录制
                continue;
            }
        }
        // --- 步骤 6: 检查是否到达录制截止时间 ---
        if (lifecycle_.recording &&
            packetCaptureNs(*packet) >= lifecycle_.deadline_mono_ns) {
            finishRecording(true);
        }
    }
    // 退出循环后（stop 已调用），如果还在录制中则异常结束
    if (lifecycle_.recording) finishRecording(false);
    clearRing();
    lifecycle_.reset();
    muxer_.reset();
}

// 处理单个事件：将事件类型加入当前片段类型集合，更新录制截止时间
// 参数 event: 待处理的事件
void EventRecorder::processEvent(const Event& event) {
    lifecycle_.event_types.insert(event.type); // 记录该事件类型（用于文件名和元数据）
    // 计算新截止时间 = 事件触发时刻 + 事件后录制时长（秒转纳秒）
    const int64_t post_ns = static_cast<int64_t>(std::max(0, config_.post_seconds)) * 1000000000LL;
    const int64_t new_deadline = event.capture_mono_ns + post_ns;
    if (!lifecycle_.recording && !lifecycle_.start_requested) {
        // 首次事件：记录触发时刻和截止时间，设置开始请求标志
        lifecycle_.trigger_mono_ns = event.capture_mono_ns; // 触发时刻（单调时钟纳秒）
        lifecycle_.trigger_real_ms =
            event.capture_real_ms > 0 ? event.capture_real_ms : nowRealMs();
        lifecycle_.trigger_camera_id = event.camera_id;
        const int max_clip_seconds = std::max(
            std::max(1, config_.post_seconds), config_.max_clip_seconds);
        lifecycle_.clip_limit_mono_ns = event.capture_mono_ns +
            static_cast<int64_t>(max_clip_seconds) * 1000000000LL;
        lifecycle_.deadline_mono_ns =
            std::min(new_deadline, lifecycle_.clip_limit_mono_ns);
        lifecycle_.start_requested = true;         // 请求在下个关键帧开始录制
    } else {
        // 新事件可以延长片段，但永远不能越过首次触发时计算的硬截止时间。
        lifecycle_.deadline_mono_ns = std::min(
            std::max(lifecycle_.deadline_mono_ns, new_deadline),
            lifecycle_.clip_limit_mono_ns);
    }
}

// 开始录制：在环形缓冲区中定位起始帧，创建 Muxer 并写回历史帧
// 参数 current: 当前编码包（用于确定当前时间基准）
// 返回值: true=录制成功启动，false=未能启动（如找不到合适的关键帧）
bool EventRecorder::beginRecording(const std::shared_ptr<EncodedPacket>& current) {
    if (ring_.empty() || !current) return false;
    // 计算回溯目标时间 = 触发时刻 - 事件前录制时长（秒）
    const int64_t target = lifecycle_.trigger_mono_ns -
        static_cast<int64_t>(std::max(0, config_.pre_seconds)) * 1000000000LL;
    // 在环形缓冲区中寻找最合适的关键帧作为起始帧：
    // 优先选择 <= 目标时间的关键帧，确保录制片段能覆盖事件前内容
    size_t start = ring_.size(); // 默认为 ring_.size() 表示未找到
    for (size_t i = 0; i < ring_.size(); ++i) {
        if (ring_[i]->key_frame && packetCaptureNs(*ring_[i]) <= target) start = i;
    }
    // 如果找不到在目标之前的关键帧（目标时间太早），退而求其次使用最早的关键帧
    if (start == ring_.size()) {
        for (size_t i = 0; i < ring_.size(); ++i) {
            if (ring_[i]->key_frame) { start = i; break; }
        }
    }
    if (start == ring_.size()) return false; // 缓冲区中没有任何关键帧，无法开始录制

    // 生成输出文件名：时间戳 + 事件类型 + .mp4
    const std::string type_name = joinTypes(lifecycle_.event_types, "_");
    const std::string base =
        timestampForFile(lifecycle_.trigger_real_ms) + "_" + type_name + ".mp4";
    lifecycle_.final_path =
        (std::filesystem::path(config_.output_dir) / base).string();
    std::string temp_path = lifecycle_.final_path + ".part";
    // 创建 Muxer 并打开临时文件
    muxer_ = std::make_unique<Muxer>();
    if (!muxer_->open(temp_path, codec_header_, width_, height_)) {
        std::cerr << "[EventRecorder] cannot open " << temp_path << '\n';
        muxer_.reset(); // 释放 Muxer
        return false;
    }
    // 计算片段开始真实时间（反推：触发时间 - 起始帧与触发帧的时间差）
    lifecycle_.clip_start_real_ms = lifecycle_.trigger_real_ms -
        (lifecycle_.trigger_mono_ns - packetCaptureNs(*ring_[start])) / 1000000LL;
    // 将起始帧及其之后的环形缓冲区内容全部写入 MP4
    for (size_t i = start; i < ring_.size(); ++i) {
        if (!muxer_->write(*ring_[i])) {
            finishRecording(false); // 写入失败则中断
            return false;
        }
    }
    lifecycle_.recording = true;
    lifecycle_.start_requested = false;
    std::cout << "[EventRecorder] recording " << lifecycle_.final_path << '\n';
    return true;
}

// 完成录制：关闭 Muxer、重命名文件、触发回调、清理状态
// 参数 complete: true=正常完成, false=异常中断
void EventRecorder::finishRecording(bool complete) {
    if (!muxer_) return; // 没有活动的 Muxer，直接返回
    const bool trailer_ok = muxer_->close(complete); // 关闭复用器（complete 时写入 MP4 trailer）
    muxer_.reset(); // 释放 Muxer 实例
    const std::string temp_path = lifecycle_.final_path + ".part";
    bool renamed = false;
    if (complete && trailer_ok) {
        // 正常完成：将 .part 临时文件重命名为正式 .mp4 文件
        std::error_code error;
        std::filesystem::rename(temp_path, lifecycle_.final_path, error);
        renamed = !error; // 重命名成功则 renamed=true
        if (error) std::cerr << "[EventRecorder] rename failed: " << error.message() << '\n';
    }

    // 构建录制元数据
    RecordingMetadata metadata;
    metadata.file_path = renamed ? lifecycle_.final_path : temp_path;
    metadata.event_types = joinTypes(lifecycle_.event_types, ",");
    metadata.camera_id = lifecycle_.trigger_camera_id;
    metadata.start_real_ms = lifecycle_.clip_start_real_ms;
    metadata.end_real_ms = nowRealMs();                      // 片段结束时间（当前时刻）
    metadata.trigger_real_ms = lifecycle_.trigger_real_ms;
    metadata.complete = renamed;                             // 是否成功完成
    std::error_code error;
    metadata.file_size_bytes = std::filesystem::file_size(metadata.file_path, error); // 文件大小

    // 取出回调和上传器（在锁外调用，避免回调中死锁）
    CompletionCallback callback;
    std::shared_ptr<RecordingUploader> uploader;
    {
        std::lock_guard<std::mutex> lock(event_mutex_);
        callback = completion_callback_;
        uploader = uploader_;
    }

    if (callback) callback(metadata); // 触发录制完成回调

    // 异步上传到云端（仅上传完整录制的文件）
    if (uploader && renamed) {
        uploader->uploadAsync(metadata, metadata.file_path);
    }

    lifecycle_.recording = false;
    // 溢出或写入失败时保持事件状态，等待从下一个 IDR 帧重试录制
    const bool retry =
        !complete && running_.load() && lifecycle_.deadline_mono_ns > 0;
    lifecycle_.start_requested = retry;
    if (!retry) {
        lifecycle_.reset();
    } else {
        lifecycle_.clip_start_real_ms = 0;
        lifecycle_.final_path.clear();
    }
    if (!complete) clearRing();        // 异常中断时清空环形缓冲区（数据可能不连续）
    // 正常片段和异常 .part 都占用磁盘，结束写入后统一执行保留策略。
    cleanupRetention();
}

// 修剪环形缓冲区：移除超出缓存时长的旧帧，控制内存占用
void EventRecorder::trimRing() {
    if (ring_.size() < 2) return; // 少于 2 帧无需修剪
    // 最长缓存时长 = max(cache_seconds, pre_seconds + 2) 秒，取最大值确保有足够回溯数据
    const int64_t max_ns = static_cast<int64_t>(std::max(config_.cache_seconds,
        config_.pre_seconds + 2)) * 1000000000LL;
    // 从队列头部开始移除超出时间窗口的帧
    while (ring_.size() > 1 &&
           packetCaptureNs(*ring_.back()) - packetCaptureNs(*ring_.front()) > max_ns) {
        dropRingFront(false); // 时间窗正常淘汰，不计入容量超限
    }
}

bool EventRecorder::appendRingPacket(
        const std::shared_ptr<EncodedPacket>& packet) {
    if (!packet) return false;
    const size_t packet_bytes = packet->data.size();
    if (packet_bytes > ring_bytes_capacity_) {
        dropped_ring_packets_.fetch_add(1, std::memory_order_relaxed);
        dropped_ring_bytes_.fetch_add(packet_bytes, std::memory_order_relaxed);
        return false;
    }
    while (!ring_.empty() &&
           (ring_.full() ||
            ring_bytes_ > ring_bytes_capacity_ - packet_bytes)) {
        dropRingFront(true);
    }
    if (!ring_.pushBack(packet)) {
        dropped_ring_packets_.fetch_add(1, std::memory_order_relaxed);
        dropped_ring_bytes_.fetch_add(packet_bytes, std::memory_order_relaxed);
        return false;
    }
    ring_bytes_ += packet_bytes;
    ring_bytes_metric_.store(ring_bytes_, std::memory_order_relaxed);
    return true;
}

void EventRecorder::dropRingFront(bool capacity_drop) {
    if (ring_.empty()) return;
    const auto& packet = ring_.front();
    const size_t bytes = packet ? packet->data.size() : 0;
    ring_bytes_ = bytes > ring_bytes_ ? 0 : ring_bytes_ - bytes;
    if (capacity_drop) {
        dropped_ring_packets_.fetch_add(1, std::memory_order_relaxed);
        dropped_ring_bytes_.fetch_add(bytes, std::memory_order_relaxed);
    }
    ring_.popFront();
    ring_bytes_metric_.store(ring_bytes_, std::memory_order_relaxed);
}

void EventRecorder::clearRing() {
    ring_.clear();
    ring_bytes_ = 0;
    ring_bytes_metric_.store(0, std::memory_order_relaxed);
}

// 清理存储目录中的旧文件
// 按以下三个条件之一触发清理（先按时间排序，从最旧文件开始删除）：
//   1. 文件数量超过 max_files
//   2. 总存储空间超过 max_storage_mb
//   3. 磁盘空闲空间低于 min_free_space_mb
void EventRecorder::cleanupRetention() {
    namespace fs = std::filesystem;
    struct Entry { fs::path path; uint64_t size; fs::file_time_type time; }; // 文件条目（路径、大小、修改时间）
    std::vector<Entry> files;
    uint64_t total = 0;
    std::error_code error;
    // 完整 .mp4 和异常退出遗留的 .mp4.part 都必须计入限额。
    for (const auto& item : fs::directory_iterator(config_.output_dir, error)) {
        std::error_code item_error;
        if (!item.is_regular_file(item_error) || item_error) continue;
        const auto extension = item.path().extension();
        if (extension != ".mp4" && extension != ".part") continue;
        const uint64_t size = item.file_size(item_error);
        if (item_error) continue;
        const auto write_time = item.last_write_time(item_error);
        if (item_error) continue;
        files.push_back({item.path(), size, write_time});
        total += size; // 累加总大小
    }
    // 按修改时间升序排列（最旧的文件排在最前面）
    std::sort(files.begin(), files.end(), [](const Entry& a, const Entry& b) { return a.time < b.time; });
    // 计算最大允许存储字节数
    const uint64_t max_bytes = static_cast<uint64_t>(std::max(0, config_.max_storage_mb)) * 1024 * 1024;
    // 获取当前磁盘可用空间（字节）
    auto freeBytes = [&]() -> uint64_t {
        struct statvfs info{};
        return statvfs(config_.output_dir.c_str(), &info) == 0
            ? static_cast<uint64_t>(info.f_bavail) * info.f_frsize // 可用块数 x 块大小
            : UINT64_MAX; // statvfs 失败时返回最大值，确保不会因这个条件触发清理
    };
    const uint64_t min_free = static_cast<uint64_t>(std::max(0, config_.min_free_space_mb)) * 1024 * 1024;
    size_t index = 0; // 从最旧的文件开始逐个删除
    size_t removed_files = 0;
    uint64_t removed_bytes = 0;
    while (index < files.size() &&
           ((config_.max_files > 0 && files.size() - index > static_cast<size_t>(config_.max_files)) || // 超过文件数限制
            (max_bytes > 0 && total > max_bytes) ||     // 超过总存储大小限制
            freeBytes() < min_free)) {                   // 磁盘空闲空间不足
        std::error_code remove_error;
        if (fs::remove(files[index].path, remove_error) && !remove_error) {
            total -= files[index].size;
            removed_bytes += files[index].size;
            ++removed_files;
        } else if (remove_error) {
            std::cerr << "[EventRecorder] retention remove failed: "
                      << files[index].path << ": " << remove_error.message() << '\n';
        }
        ++index; // 继续下一个文件
    }
    if (removed_files > 0) {
        std::cout << "[EventRecorder] retention removed " << removed_files
                  << " file(s), " << (removed_bytes / (1024 * 1024))
                  << " MiB; remaining=" << (total / (1024 * 1024)) << " MiB\n";
    }
}

}  // namespace recording
