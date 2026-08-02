/**
 * @file diagnostics_collector.h
 * @brief 诊断包收集器
 *
 * 功能：
 *   - 收集系统信息
 *   - 收集应用日志
 *   - 收集配置和状态
 *   - 打包为 tar.gz
 */

#pragma once

#include "remote/command/error_codes.h"  // 错误码定义
#include <string>  // 标准字符串类型
#include <vector>  // 动态数组容器
#include <functional>  // 函数对象和std::function

namespace remote {  // 远程管理模块命名空间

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
    // 进度回调：当前进度百分比和状态描述
    using ProgressCallback = std::function<void(int percent, const std::string& status)>;
    // 结果回调：是否成功、输出文件路径、消息
    using ResultCallback = std::function<void(bool success, const std::string& output_path, const std::string& message)>;

    // 诊断包信息
    struct DiagnosticPackage {  // 诊断包元数据
        std::string path;  // 诊断包文件路径（.tar.gz）
        int64_t size_bytes = 0;  // 文件大小（字节）
        int64_t created_at = 0;  // 创建时间戳（毫秒）
        std::string device_id;  // 设备ID
        std::string app_version;  // 应用版本
    };

    // 构造/析构
    DiagnosticsCollector();  // 构造函数，使用默认输出目录
    ~DiagnosticsCollector();  // 析构函数，清理临时目录

    // 初始化
    bool initialize(const std::string& output_dir, const std::string& device_id);  // 设置输出目录和设备ID

    // 收集诊断包（异步）
    // @param include_logs 是否包含日志
    // @param include_config 是否包含配置
    // @param include_metrics 是否包含指标
    // @param on_progress 进度回调
    // @param on_result 结果回调
    void collect(  // 异步收集诊断包，在后台线程执行
        bool include_logs = true,  // 是否收集日志文件
        bool include_config = true,  // 是否收集配置文件
        bool include_metrics = true,  // 是否收集运行时指标
        ProgressCallback on_progress = nullptr,  // 进度回调函数
        ResultCallback on_result = nullptr  // 结果回调函数
    );

    // 同步收集
    bool collectSync(  // 同步收集诊断包，在调用线程执行
        bool include_logs = true,  // 是否收集日志文件
        bool include_config = true,  // 是否收集配置文件
        bool include_metrics = true,  // 是否收集运行时指标
        ProgressCallback on_progress = nullptr  // 进度回调函数
    );

    // 获取最新诊断包
    DiagnosticPackage getLatestPackage() const;  // 返回最近生成的诊断包信息

    // 列出所有诊断包
    std::vector<DiagnosticPackage> listPackages(size_t max_count = 10) const;  // 返回按时间排序的诊断包列表

    // 清理旧诊断包
    void cleanupOldPackages(int keep_count = 5);  // 删除多余的旧诊断包，只保留最近的N个

    // 获取设备信息
    std::string getDeviceInfo() const;  // 返回设备基本信息字符串

    // 获取系统信息
    std::string getSystemInfo() const;  // 返回CPU、内存、内核版本等系统信息

    // 获取应用日志
    std::string getAppLogs(int max_lines = 1000) const;  // 返回最近N行应用日志

    // 获取配置内容
    std::string getConfigContent() const;  // 返回当前配置文件内容

    // 获取运行时指标
    std::string getRuntimeMetrics() const;  // 返回系统负载、磁盘使用等指标

private:
    // 创建临时目录
    bool createTempDir();  // 在/tmp下创建临时诊断目录

    // 收集系统信息
    bool collectSystemInfo(const std::string& dir);  // 将系统信息写入指定目录

    // 收集应用信息
    bool collectAppInfo(const std::string& dir);  // 将应用进程信息写入指定目录

    // 收集日志
    bool collectLogs(const std::string& dir);  // 复制日志文件到指定目录

    // 收集配置
    bool collectConfig(const std::string& dir);  // 复制配置文件到指定目录

    // 收集指标
    bool collectMetrics(const std::string& dir);  // 将运行时指标写入指定目录

    // 收集模型信息
    bool collectModelInfo(const std::string& dir);  // 将模型文件列表写入指定目录

    // 打包
    bool createArchive(const std::string& dir, const std::string& output_path);  // 将目录打包为tar.gz

    // 清理临时目录
    void cleanupTempDir();  // 删除临时诊断目录

    // 执行Shell命令并获取输出
    std::string execCommand(const std::string& cmd) const;  // 执行系统命令并返回输出

private:
    std::string output_dir_;  // 诊断包输出目录
    std::string temp_dir_;  // 临时工作目录
    std::string device_id_;  // 设备ID
    std::string app_version_;  // 应用版本
    DiagnosticPackage latest_package_;  // 最新的诊断包信息
};

} // namespace remote  // 结束远程管理命名空间
