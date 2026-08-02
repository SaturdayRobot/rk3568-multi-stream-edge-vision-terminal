/**
 * @file paths.h
 * @brief 远程 OTA 与管理功能路径常量
 *
 * 定义远程管理模块使用的所有目录和文件路径。
 */

#pragma once

#include <string>  // 标准字符串类型

namespace remote {  // 远程管理模块命名空间

// ============================================================================
// 远程 OTA 与管理功能路径常量
// ============================================================================
struct Paths {
    // 基础目录
    static constexpr const char* kAppDir = "/userdata/rk3568_inspection_terminal";  // 应用根目录
    static constexpr const char* kModelDir = "/userdata/rk3568_inspection_terminal/models";  // 模型文件目录
    static constexpr const char* kConfigDir = "/userdata/rk3568_inspection_terminal/config";  // 配置文件目录
    static constexpr const char* kStagingDir = "/userdata/rk3568_inspection_terminal/staging";  // 模型更新暂存目录
    static constexpr const char* kBackupDir = "/userdata/rk3568_inspection_terminal/backup";  // 备份文件目录
    static constexpr const char* kCredentialsDir = "/userdata/rk3568_inspection_terminal/credentials";  // 证书凭据目录
    static constexpr const char* kDiagnosticsDir = "/userdata/rk3568_inspection_terminal/diagnostics";  // 诊断数据目录

    // 配置文件
    static constexpr const char* kConfigFile = "/userdata/rk3568_inspection_terminal/config/sensors.ini";  // 主配置文件路径
    static constexpr const char* kConfigBackupDir = "/userdata/rk3568_inspection_terminal/config/backup";  // 配置备份目录

    // 模型子目录
    static constexpr const char* kCocoModelDir = "/userdata/rk3568_inspection_terminal/models/coco";  // COCO检测模型目录
    static constexpr const char* kFireModelDir = "/userdata/rk3568_inspection_terminal/models/fire";  // 烟火检测模型目录
    static constexpr const char* kPpeModelDir = "/userdata/rk3568_inspection_terminal/models/ppe";  // PPE安全装备检测模型目录

    // 日志
    static constexpr const char* kOtaLogFile = "/userdata/rk3568_inspection_terminal/logs/ota.log";  // OTA操作日志文件
    static constexpr const char* kDiagnosticsLogFile = "/userdata/rk3568_inspection_terminal/logs/diagnostics.log";  // 诊断日志文件
};

} // namespace remote  // 结束远程管理命名空间
