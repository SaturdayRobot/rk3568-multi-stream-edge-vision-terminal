#pragma once

#include "error_codes.h"
#include <string>

namespace remote {

// ============================================================================
// 命令类型枚举
// ============================================================================
enum class CommandType {
    // 配置管理
    CONFIG_UPDATE,           // 配置更新
    CONFIG_GET,              // 获取当前配置
    CONFIG_ROLLBACK,         // 配置回滚
    CONFIG_VALIDATE,         // 配置校验

    // 模型管理
    MODEL_UPDATE,            // 模型更新
    MODEL_ROLLBACK,          // 模型回滚
    MODEL_GET_INFO,         // 获取模型信息

    // 标签管理
    LABEL_UPDATE,           // 标签更新

    // 应用管理
    APP_UPGRADE,            // 应用升级
    APP_CHECK_UPDATE,       // 检查更新
    APP_GET_VERSION,        // 获取版本

    // 系统管理
    RESTART_SERVICE,        // 重启服务
    REBOOT_DEVICE,          // 重启设备
    FACTORY_RESET,          // 恢复出厂设置

    // 诊断
    COLLECT_DIAGNOSTICS,    // 收集诊断包
    GET_DEVICE_INFO,        // 获取设备信息

    // 状态
    GET_STATUS,             // 获取设备状态

    UNKNOWN
};

// 命令优先级
enum class CommandPriority {
    LOW = 0,
    NORMAL = 1,
    HIGH = 2,
    CRITICAL = 3
};

// 命令结果状态
enum class CommandStatus {
    PENDING,      // 待处理
    IN_PROGRESS,  // 执行中
    SUCCESS,      // 成功
    FAILED,       // 失败
    CANCELLED,    // 已取消
    TIMEOUT       // 超时
};

// 命令结构
struct Command {
    std::string cmd_id;           // 命令唯一ID
    CommandType type = CommandType::UNKNOWN;
    CommandPriority priority = CommandPriority::NORMAL;
    int64_t timestamp = 0;        // 命令下发时间戳(ms)
    int64_t timeout_ms = 300000; // 默认5分钟超时
    std::string payload_json;     // 命令负载(JSON)
    std::string checksum;         // 校验和
    std::string signature;       // 签名(可选)
};

// 命令结果
struct CommandResult {
    std::string cmd_id;
    CommandStatus status = CommandStatus::PENDING;
    ErrorCode error_code = ErrorCode::SUCCESS;
    std::string error_message;
    int progress_percent = 0;
    std::string result_json;     // 结果数据(JSON)
    int64_t completed_at = 0;    // 完成时间戳
};

// 解析命令类型字符串
inline CommandType parseCommandType(const std::string& type_str) {
    if (type_str == "config_update") return CommandType::CONFIG_UPDATE;
    if (type_str == "config_get") return CommandType::CONFIG_GET;
    if (type_str == "config_rollback") return CommandType::CONFIG_ROLLBACK;
    if (type_str == "config_validate") return CommandType::CONFIG_VALIDATE;
    if (type_str == "model_update") return CommandType::MODEL_UPDATE;
    if (type_str == "model_rollback") return CommandType::MODEL_ROLLBACK;
    if (type_str == "model_get_info") return CommandType::MODEL_GET_INFO;
    if (type_str == "label_update") return CommandType::LABEL_UPDATE;
    if (type_str == "app_upgrade") return CommandType::APP_UPGRADE;
    if (type_str == "app_check_update") return CommandType::APP_CHECK_UPDATE;
    if (type_str == "app_get_version") return CommandType::APP_GET_VERSION;
    if (type_str == "restart_service") return CommandType::RESTART_SERVICE;
    if (type_str == "reboot_device") return CommandType::REBOOT_DEVICE;
    if (type_str == "factory_reset") return CommandType::FACTORY_RESET;
    if (type_str == "collect_diagnostics") return CommandType::COLLECT_DIAGNOSTICS;
    if (type_str == "get_device_info") return CommandType::GET_DEVICE_INFO;
    if (type_str == "get_status") return CommandType::GET_STATUS;
    return CommandType::UNKNOWN;
}

// 获取命令类型字符串
inline const char* commandTypeToString(CommandType type) {
    switch (type) {
        case CommandType::CONFIG_UPDATE: return "config_update";
        case CommandType::CONFIG_GET: return "config_get";
        case CommandType::CONFIG_ROLLBACK: return "config_rollback";
        case CommandType::CONFIG_VALIDATE: return "config_validate";
        case CommandType::MODEL_UPDATE: return "model_update";
        case CommandType::MODEL_ROLLBACK: return "model_rollback";
        case CommandType::MODEL_GET_INFO: return "model_get_info";
        case CommandType::LABEL_UPDATE: return "label_update";
        case CommandType::APP_UPGRADE: return "app_upgrade";
        case CommandType::APP_CHECK_UPDATE: return "app_check_update";
        case CommandType::APP_GET_VERSION: return "app_get_version";
        case CommandType::RESTART_SERVICE: return "restart_service";
        case CommandType::REBOOT_DEVICE: return "reboot_device";
        case CommandType::FACTORY_RESET: return "factory_reset";
        case CommandType::COLLECT_DIAGNOSTICS: return "collect_diagnostics";
        case CommandType::GET_DEVICE_INFO: return "get_device_info";
        case CommandType::GET_STATUS: return "get_status";
        default: return "unknown";
    }
}

} // namespace remote
