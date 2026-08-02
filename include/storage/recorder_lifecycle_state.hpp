/**
 * @file recorder_lifecycle_state.hpp
 * @brief 录制生命周期状态模板
 *
 * 定义录制器从空闲到录制再到完成的完整状态机。
 * 使用模板参数支持不同类型的事件（如告警类型、检测类型）。
 */

#pragma once

#include <cstdint>
#include <set>
#include <string>

namespace recording {

/**
 * @brief 录制生命周期状态模板
 *
 * 状态机说明：
 * - 空闲状态 (idle): 所有状态字段均为初始值，表示无正在进行的录制
 * - 待录制 (start_requested): 已收到录制请求，等待触发条件满足
 * - 录制中 (recording): 正在录制视频片段
 *
 * 字段分组：
 * - 录制控制: recording, start_requested
 * - 定时约束: trigger_mono_ns, deadline_mono_ns, clip_limit_mono_ns
 * - 实际时间: trigger_real_ms, clip_start_real_ms
 * - 录制上下文: trigger_camera_id, event_types, final_path
 *
 * @tparam EventType 事件类型（如 std::string 表示告警类型名称）
 */
template <typename EventType>
struct RecorderLifecycleState {
    bool recording = false;              ///< 是否正在录制，true 表示正在写入视频文件
    bool start_requested = false;        ///< 是否已请求开始录制，等待触发条件满足
    int64_t trigger_mono_ns = 0;         ///< 事件触发时刻（单调时钟，纳秒），用于超时判断
    int64_t deadline_mono_ns = 0;        ///< 录制截止时刻（单调时钟，纳秒），超时后自动停止
    int64_t clip_limit_mono_ns = 0;      ///< 片段最大时长（单调时钟，纳秒），防止单片段过长
    int64_t trigger_real_ms = 0;         ///< 事件触发时间（墙上时钟，毫秒），写入元数据
    int64_t clip_start_real_ms = 0;      ///< 当前片段开始时间（墙上时钟，毫秒），用于计算时长
    int trigger_camera_id = -1;          ///< 触发录制的摄像头 ID，-1 表示无效
    std::set<EventType> event_types;     ///< 触发录制的事件类型集合，支持多类型同时录制
    std::string final_path;              ///< 录制文件的最终路径，录制完成后由外部设置

    /**
     * @brief 重置所有状态字段为空闲状态
     *
     * 用于录制结束后或发生错误时清理状态。
     * 重置后 idle() 应返回 true。
     */
    void reset() {
        recording = false;               // 停止录制
        start_requested = false;         // 清除开始请求
        trigger_mono_ns = 0;             // 清零触发时间
        deadline_mono_ns = 0;            // 清零截止时间
        clip_limit_mono_ns = 0;          // 清零片段限制
        trigger_real_ms = 0;             // 清零实际时间
        clip_start_real_ms = 0;          // 清零片段开始时间
        trigger_camera_id = -1;          // 重置摄像头 ID
        event_types.clear();             // 清空事件类型集合
        final_path.clear();              // 清空文件路径
    }

    /**
     * @brief 检查是否处于完全空闲状态
     *
     * 空闲状态定义：所有状态字段均为初始值，表示没有正在进行的录制活动。
     * 用于判断是否可以开始新的录制。
     *
     * @return true 表示完全空闲，可以开始新录制；false 表示有进行中的活动
     */
    bool idle() const {
        return !recording && !start_requested &&
               trigger_mono_ns == 0 && deadline_mono_ns == 0 &&
               clip_limit_mono_ns == 0 && trigger_real_ms == 0 &&
               clip_start_real_ms == 0 && trigger_camera_id == -1 &&
               event_types.empty() &&
               final_path.empty();
    }
};

}  // namespace recording
