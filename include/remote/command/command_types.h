/**
 * @file command_types.h
 * @brief 远程命令类型定义
 *
 * 定义远程管理模块支持的命令类型、优先级和结果状态。
 */

#pragma once

#include "remote/command/error_codes.h"  // 错误码定义
#include <string>  // 标准字符串类型

namespace remote {  // 远程管理模块命名空间

// ============================================================================
// 命令类型枚举
// ============================================================================
enum class CommandType {  // 命令类型：配置、模型、标签、系统、诊断等各类远程命令
    // 配置管理
    CONFIG_UPDATE,           // 配置更新：云端下发新配置文件替换当前配置
    CONFIG_GET,              // 获取当前配置：查询设备当前使用的配置信息
    CONFIG_ROLLBACK,         // 配置回滚：将配置恢复到之前的版本
    CONFIG_VALIDATE,         // 配置校验：验证配置文件语法和合法性

    // 模型管理
    MODEL_UPDATE,            // 模型更新：下载并安装新的AI检测模型
    MODEL_ROLLBACK,          // 模型回滚：恢复到之前版本的模型文件
    MODEL_GET_INFO,         // 获取模型信息：查询已安装模型的版本和状态

    // 标签管理
    LABEL_UPDATE,           // 标签更新：更新检测类别标签文件

    // 应用管理
    APP_UPGRADE,            // 应用升级：更新应用程序本体
    APP_CHECK_UPDATE,       // 检查更新：查询是否有新版本可用
    APP_GET_VERSION,        // 获取版本：查询当前应用版本号

    // 系统管理
    RESTART_SERVICE,        // 重启服务：重新启动视频AI推理服务
    REBOOT_DEVICE,          // 重启设备：重启整个RK3568设备
    FACTORY_RESET,          // 恢复出厂设置：清除所有用户数据恢复默认状态

    // 诊断
    COLLECT_DIAGNOSTICS,    // 收集诊断包：收集系统日志、配置等信息用于故障排查
    GET_DEVICE_INFO,        // 获取设备信息：查询硬件信息、固件版本等

    // 状态
    GET_STATUS,             // 获取设备状态：查询设备运行状态、健康指标等

    UNKNOWN                 // 未知命令类型：无法识别的命令
};

// 命令优先级
enum class CommandPriority {  // 命令执行优先级：影响命令队列中的处理顺序
    LOW = 0,      // 低优先级：可延迟处理，如统计上报
    NORMAL = 1,   // 普通优先级：常规命令，如配置查询
    HIGH = 2,     // 高优先级：紧急命令，如紧急停止
    CRITICAL = 3  // 紧急优先级：最高优先，如故障恢复
};

// 命令结果状态
enum class CommandStatus {  // 命令执行结果状态：跟踪命令从下发到完成的全过程
    PENDING,      // 待处理：命令已接收，等待执行
    IN_PROGRESS,  // 执行中：命令正在执行中
    SUCCESS,      // 成功：命令执行成功完成
    FAILED,       // 失败：命令执行失败
    CANCELLED,    // 已取消：命令被用户或系统取消
    TIMEOUT       // 超时：命令执行超时未完成
};

// 命令结构
struct Command {  // 远程命令数据结构：包含命令的所有元数据和负载
    std::string cmd_id;           // 命令唯一ID：用于命令追踪、去重和处理结果关联
    CommandType type = CommandType::UNKNOWN;  // 命令类型：决定命令的处理逻辑和执行方式
    CommandPriority priority = CommandPriority::NORMAL;  // 优先级：影响命令队列中的处理顺序，高优先级先执行
    int64_t timestamp = 0;        // 命令下发时间戳：毫秒级Unix时间戳，用于超时判断和日志排序
    int64_t timeout_ms = 300000; // 命令超时时间：默认5分钟超时，超时后命令自动失败
    std::string payload_json;     // 命令负载：JSON格式的命令参数和内容，如URL、版本号等
    std::string checksum;         // 校验和：命令内容的SHA256校验值，用于防篡改验证
    std::string signature;       // 签名：命令的HMAC签名，用于云端身份验证
};

// 命令结果
struct CommandResult {  // 命令执行结果：记录命令执行后的状态和输出
    std::string cmd_id;  // 对应的命令ID：关联到原始命令，用于结果追踪
    CommandStatus status = CommandStatus::PENDING;  // 执行状态：跟踪命令从待处理到完成的各个阶段
    ErrorCode error_code = ErrorCode::SUCCESS;  // 错误码：详细错误类型代码，0表示成功
    std::string error_message;  // 错误信息：失败时的详细原因描述，便于排查问题
    int progress_percent = 0;  // 执行进度：0-100百分比，用于长时间操作的进度展示
    std::string result_json;     // 结果数据：JSON格式的执行结果，包含命令返回的详细信息
    int64_t completed_at = 0;    // 完成时间戳：毫秒级Unix时间戳，记录命令完成时刻
};

// 解析命令类型字符串
inline CommandType parseCommandType(const std::string& type_str) {  // 将字符串转换为命令类型枚举：用于解析云端下发的命令名称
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
    return CommandType::UNKNOWN;  // 无法识别的命令类型
}

// 获取命令类型字符串
inline const char* commandTypeToString(CommandType type) {  // 将命令类型枚举转换为字符串：用于日志记录、调试输出和协议通信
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

} // namespace remote  // 结束远程管理命名空间
