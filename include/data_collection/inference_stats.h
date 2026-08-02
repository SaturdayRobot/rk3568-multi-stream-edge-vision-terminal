/**
 * @file inference_stats.h
 * @brief 推理统计数据结构定义
 *
 * 定义推理结果的统计信息，用于：
 * 1. 推理回调传递给上层
 * 2. MQTT 上报数据封装
 */

#pragma once

#include <cstdint>
#include <string>

namespace data_lifecycle {

// ============================================================================
// InferenceStats 结构体 —— 单帧推理统计信息
//
// 记录每一帧推理的产出（各类检测对象的数量）和推理执行状态。
// 用于推理回调和 MQTT 上报。
// ============================================================================
struct InferenceStats {
    int stream_id = 0;               // 视频流 ID，区分多路输入
    int person_count = 0;            // 本帧检测到的人员数量
    int cat_count = 0;               // 本帧检测到的猫数量
    int dog_count = 0;               // 本帧检测到的狗数量
    int fire_count = 0;              // 本帧检测到的火焰数量
    int smoke_count = 0;             // 本帧检测到的烟雾数量
    int ppe_count = 0;               // 本帧检测到的安全防护装备数量
    bool infer_executed = true;      // 本帧是否实际执行了推理（true=正常推理）
    bool infer_skipped = false;      // 本帧是否跳过了推理（true=因某种原因跳过）
    bool detection_reused = false;   // 本帧是否复用了上一帧的检测结果（节省推理资源）
    std::string infer_skip_reason;   // 推理跳过原因（如 "thermal"/"interval"/"service_not_ready"/"infer_failed"）
    std::int64_t ts_ms = 0;          // 事件时间戳（毫秒），使用真实系统时间
    std::int64_t capture_mono_ns = 0; // 触发推理的采集帧单调时间（纳秒），不受 NTP 校时影响，用于事件录像边界计算
};

} // namespace data_lifecycle
