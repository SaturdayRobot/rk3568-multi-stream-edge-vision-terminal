/**
 * @file metrics_collector.cpp
 * @brief 运行时指标文件原子写入实现
 *
 * 实现 MetricsFileWriter::write() 静态方法，提供原子写入能力。
 * 本文件仅包含文件写入逻辑，不包含任何指标采集逻辑。
 */

#include "monitoring/metrics_collector.h"

#include <cstdio>      // 标准 C 文件操作: std::remove, std::rename
#include <fstream>     // C++ 文件流: std::ofstream
#include <string>      // 字符串处理

namespace monitoring {

/**
 * @brief 将 JSON 数据原子写入指标文件
 *
 * 实现细节：
 * 1. 构造临时文件路径：在目标路径后加 ".tmp" 后缀
 *    例如：/tmp/rk3568_app_metrics.json -> /tmp/rk3568_app_metrics.json.tmp
 *
 * 2. 第一阶段 - 写入临时文件：
 *    - 使用 std::ofstream 以截断模式打开临时文件
 *    - 写入完整的 JSON 字符串
 *    - 关闭文件后检查 failbit（写入错误或格式化错误）
 *    - 若检查失败，手动删除临时文件并返回 false
 *
 * 3. 第二阶段 - 原子替换：
 *    - 调用 std::rename() 将临时文件重命名为目标文件
 *    - rename() 在同一文件系统内是原子操作
 *    - 成功则文件更新完成，失败则删除临时文件并返回 false
 *
 * @param json 完整的 JSON 字符串（必须是有效的 JSON 格式）
 * @return bool 写入成功返回 true，失败返回 false
 */
bool MetricsFileWriter::write(const std::string& json) {
    // Step 1: 构造临时文件路径
    // 临时文件与目标文件在同一目录，确保 rename 可以正常工作
    const std::string temporary_path =
        std::string(kMetricsFilePath) + ".tmp";  // 添加 .tmp 后缀

    // Step 2: 写入临时文件（使用作用域确保文件流及时关闭）
    {
        // 以截断模式（std::ios::trunc）打开，删除已有内容
        // 使用二进制模式？不，JSON 是文本，文本模式足够
        std::ofstream output(
            temporary_path,             // 临时文件路径
            std::ios::out | std::ios::trunc);  // 覆盖写入，清除旧内容

        // 检查文件是否成功打开（权限、磁盘空间等）
        if (!output) return false;  // 打开失败，直接返回

        // 写入 JSON 数据
        output << json;  // 写入完整 JSON 字符串

        // 显式关闭文件，确保所有数据刷入磁盘缓冲区
        output.close();

        // 检查写入过程中是否发生错误
        // failbit 会在以下情况置位：
        // - 格式化错误（不适用于 operator<<）
        // - 底层 I/O 操作失败
        if (output.fail()) {
            // 写入失败，清理临时文件，避免留下垃圾文件
            std::remove(temporary_path.c_str());
            return false;
        }
        // 文件流析构时会自动关闭，但显式 close() 后立即检查状态更安全
    }  // 文件流在此处析构（如果还未关闭）

    // Step 3: 原子替换目标文件
    // rename() 的原子性保证：
    // - 同一文件系统内，rename 是原子操作
    // - 读取方要么看到旧文件内容，要么看到新文件内容
    // - 不会出现"部分更新的文件"
    if (std::rename(
            temporary_path.c_str(),  // 源文件（临时文件）
            kMetricsFilePath) != 0) {  // 目标文件（覆盖）
        // rename 失败（如跨文件系统、目标文件被占用等）
        // 清理临时文件
        std::remove(temporary_path.c_str());
        return false;
    }

    // 写入成功
    return true;
}

}  // namespace monitoring
