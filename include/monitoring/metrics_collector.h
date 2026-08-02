/**
 * @file metrics_collector.h
 * @brief 运行时指标文件的单一原子写入出口
 *
 * 指标采集和 JSON 组装由 app/runtime_monitor 负责。本模块只负责将已经
 * 组装完成的快照原子写入固定路径，避免出现第二套统计状态和多个写入者。
 *
 * @note 使用原子写入（临时文件 + rename）保证读取方不会看到半份 JSON
 * @note 写入路径固定为 /tmp/rk3568_app_metrics.json
 */

#pragma once

#include <string>

namespace monitoring {

/**
 * @brief 指标文件原子写入器
 *
 * 负责将运行时指标 JSON 数据原子地写入文件系统。
 * 采用"写临时文件 + rename"的原子写入模式，确保：
 * - 写入过程中读取方不会看到不完整的 JSON
 * - 文件系统崩溃也不会留下损坏的文件
 *
 * @note 本类所有成员均为 static，仅作为命名空间替代，不保留状态
 */
class MetricsFileWriter {
public:
    /** @brief 指标文件的目标路径（固定值，不可配置） */
    static constexpr const char* kMetricsFilePath =
        "/tmp/rk3568_app_metrics.json";  // JSON 格式的运行时指标文件

    /**
     * @brief 将完整 JSON 快照原子写入指标文件
     *
     * 实现采用两阶段写入策略：
     * 1. 先写入同目录下的临时文件（.tmp 后缀）
     * 2. 然后调用 rename() 原子替换目标文件
     *
     * rename() 在 POSIX 系统上是原子操作（同一文件系统内），
     * 因此读取方要么看到旧文件，要么看到新文件，绝不会看到半份 JSON。
     *
     * @param json 完整的 JSON 字符串，必须是格式正确的 JSON 对象
     * @return bool 写入成功返回 true，失败返回 false
     *
     * @retval true  成功写入目标文件
     * @retval false 写入失败（可能是磁盘满、权限不足等）
     *
     * @note 写入失败时会自动清理临时文件
     * @note 目标文件不存在时会自动创建
     */
    static bool write(const std::string& json);
};

}  // namespace monitoring
