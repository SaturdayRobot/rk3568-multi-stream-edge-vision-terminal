/**
 * @file recording_metadata.h
 * @brief 录制元数据定义
 *
 * 定义录制完成后的元数据结构，用于在录制事件与持久化/上传模块之间传递信息。
 * 此元数据结构不包含本地数据库 ID，由下游模块负责关联。
 */

#pragma once

#include <cstdint>
#include <string>

namespace recording {

/**
 * @brief 录制元数据结构体
 *
 * 在事件录制完成后产生，由可选的持久化或上传消费者使用。
 * 设计原则：
 * - 不包含本地数据库 ID，下游模块自行关联
 * - 包含时间戳信息用于事件对齐和统计
 * - 包含文件大小用于存储管理和清理策略
 * - 包含录制完成标志用于区分正常结束和异常中断
 *
 * @note 所有时间字段使用不同的时钟源：
 *       - real time (毫秒): 供人类阅读和日志分析
 *       - monotonic (纳秒): 用于内部调度和超时判断
 */
struct RecordingMetadata {
    std::string file_path;              ///< 录制文件的绝对路径，用于定位和访问
    std::string event_types;            ///< 触发录制的告警类型列表，逗号分隔（如 "person,fire"）
    int camera_id = -1;                 ///< 摄像头 ID，-1 表示无效或未知
    int64_t start_real_ms = 0;          ///< 录制开始时间（墙上时钟，毫秒），用于人类可读日志
    int64_t end_real_ms = 0;            ///< 录制结束时间（墙上时钟，毫秒），用于人类可读日志
    int64_t trigger_real_ms = 0;        ///< 事件触发时间（墙上时钟，毫秒），用于事件关联
    uint64_t file_size_bytes = 0;       ///< 录制文件大小（字节），用于存储管理和清理策略
    bool complete = false;              ///< 录制是否正常完成，false 表示异常中断（如磁盘满）
};

}  // namespace recording
