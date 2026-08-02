/**
 * @file metrics_collector.cpp
 * @brief 运行时指标文件原子写入实现
 */

#include "monitoring/metrics_collector.h"

#include <cstdio>
#include <fstream>
#include <string>

namespace monitoring {

bool MetricsFileWriter::write(const std::string& json) {
    const std::string temporary_path =
        std::string(kMetricsFilePath) + ".tmp";
    {
        std::ofstream output(
            temporary_path,
            std::ios::out | std::ios::trunc);
        if (!output) return false;
        output << json;
        output.close();
        if (output.fail()) {
            std::remove(temporary_path.c_str());
            return false;
        }
    }

    if (std::rename(
            temporary_path.c_str(),
            kMetricsFilePath) != 0) {
        std::remove(temporary_path.c_str());
        return false;
    }
    return true;
}

}  // namespace monitoring
