#pragma once

#include <string>

namespace remote {

// ============================================================================
// 远程 OTA 与管理功能路径常量
// ============================================================================
struct Paths {
    // 基础目录
    static constexpr const char* kAppDir = "/userdata/rk3568_inspection_terminal";
    static constexpr const char* kModelDir = "/userdata/rk3568_inspection_terminal/models";
    static constexpr const char* kConfigDir = "/userdata/rk3568_inspection_terminal/config";
    static constexpr const char* kStagingDir = "/userdata/rk3568_inspection_terminal/staging";
    static constexpr const char* kBackupDir = "/userdata/rk3568_inspection_terminal/backup";
    static constexpr const char* kCredentialsDir = "/userdata/rk3568_inspection_terminal/credentials";
    static constexpr const char* kDiagnosticsDir = "/userdata/rk3568_inspection_terminal/diagnostics";

    // 配置文件
    static constexpr const char* kConfigFile = "/userdata/rk3568_inspection_terminal/config/sensors.ini";
    static constexpr const char* kConfigBackupDir = "/userdata/rk3568_inspection_terminal/config/backup";

    // 模型子目录
    static constexpr const char* kCocoModelDir = "/userdata/rk3568_inspection_terminal/models/coco";
    static constexpr const char* kFireModelDir = "/userdata/rk3568_inspection_terminal/models/fire";
    static constexpr const char* kPpeModelDir = "/userdata/rk3568_inspection_terminal/models/ppe";

    // 日志
    static constexpr const char* kOtaLogFile = "/userdata/rk3568_inspection_terminal/logs/ota.log";
    static constexpr const char* kDiagnosticsLogFile = "/userdata/rk3568_inspection_terminal/logs/diagnostics.log";
};

} // namespace remote
