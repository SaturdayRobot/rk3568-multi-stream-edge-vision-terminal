#pragma once

#include "error_codes.h"
#include <string>
#include <vector>
#include <functional>

namespace remote {

// ============================================================================
// DiagnosticsCollector: 诊断包收集器
//
// 功能：
//   - 收集系统信息
//   - 收集应用日志
//   - 收集配置和状态
//   - 打包为 tar.gz
// ============================================================================
class DiagnosticsCollector {
public:
    using ProgressCallback = std::function<void(int percent, const std::string& status)>;
    using ResultCallback = std::function<void(bool success, const std::string& output_path, const std::string& message)>;

    // 诊断包信息
    struct DiagnosticPackage {
        std::string path;
        int64_t size_bytes = 0;
        int64_t created_at = 0;
        std::string device_id;
        std::string app_version;
    };

    // 构造/析构
    DiagnosticsCollector();
    ~DiagnosticsCollector();

    // 初始化
    bool initialize(const std::string& output_dir, const std::string& device_id);

    // 收集诊断包
    // @param include_logs 是否包含日志
    // @param include_config 是否包含配置
    // @param include_metrics 是否包含指标
    // @param on_progress 进度回调
    // @param on_result 结果回调
    void collect(
        bool include_logs = true,
        bool include_config = true,
        bool include_metrics = true,
        ProgressCallback on_progress = nullptr,
        ResultCallback on_result = nullptr
    );

    // 同步收集
    bool collectSync(
        bool include_logs = true,
        bool include_config = true,
        bool include_metrics = true,
        ProgressCallback on_progress = nullptr
    );

    // 获取最新诊断包
    DiagnosticPackage getLatestPackage() const;

    // 列出所有诊断包
    std::vector<DiagnosticPackage> listPackages(size_t max_count = 10) const;

    // 清理旧诊断包
    void cleanupOldPackages(int keep_count = 5);

    // 获取设备信息
    std::string getDeviceInfo() const;

    // 获取系统信息
    std::string getSystemInfo() const;

    // 获取应用日志
    std::string getAppLogs(int max_lines = 1000) const;

    // 获取配置内容
    std::string getConfigContent() const;

    // 获取运行时指标
    std::string getRuntimeMetrics() const;

private:
    // 创建临时目录
    bool createTempDir();

    // 收集系统信息
    bool collectSystemInfo(const std::string& dir);

    // 收集应用信息
    bool collectAppInfo(const std::string& dir);

    // 收集日志
    bool collectLogs(const std::string& dir);

    // 收集配置
    bool collectConfig(const std::string& dir);

    // 收集指标
    bool collectMetrics(const std::string& dir);

    // 收集模型信息
    bool collectModelInfo(const std::string& dir);

    // 打包
    bool createArchive(const std::string& dir, const std::string& output_path);

    // 清理临时目录
    void cleanupTempDir();

    // 执行Shell命令并获取输出
    std::string execCommand(const std::string& cmd) const;

private:
    std::string output_dir_;
    std::string temp_dir_;
    std::string device_id_;
    DiagnosticPackage latest_package_;
};

} // namespace remote
