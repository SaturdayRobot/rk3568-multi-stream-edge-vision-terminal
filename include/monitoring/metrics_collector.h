/**
 * @file metrics_collector.h
 * @brief 运行时指标文件的单一原子写入出口
 *
 * 指标采集和 JSON 组装由 app/runtime_monitor 负责。本模块只负责将已经
 * 组装完成的快照原子写入固定路径，避免出现第二套统计状态和多个写入者。
 */

#pragma once

#include <string>

namespace monitoring {

class MetricsFileWriter {
public:
    static constexpr const char* kMetricsFilePath =
        "/tmp/rk3568_app_metrics.json";

    /**
     * @brief 将完整 JSON 快照原子写入指标文件。
     *
     * 先写同目录临时文件，再 rename 覆盖目标文件，读取方不会看到半份 JSON。
     */
    static bool write(const std::string& json);
};

}  // namespace monitoring
