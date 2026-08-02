/**
 * @file error_codes.h
 * @brief OTA 与远程管理错误码定义
 *
 * 定义远程管理模块的错误码，按类别分组。
 */

#pragma once

#include <string>  // 标准字符串类型

namespace remote {  // 远程管理模块命名空间

// ============================================================================
// OTA 与远程管理错误码定义
// ============================================================================
enum class ErrorCode : int {  // 错误码枚举：所有远程管理操作的错误状态，使用区间划分不同类别
    SUCCESS = 0,  // 成功：无错误

    // 下载错误 (1000-1999)：网络下载相关错误
    DOWNLOAD_FAILED = 1001,    // 下载失败：网络连接或下载过程出错
    DOWNLOAD_TIMEOUT = 1002,   // 下载超时：下载响应超时未完成
    NETWORK_UNAVAILABLE = 1003,  // 网络不可用：设备无网络连接
    HTTP_ERROR = 1004,         // HTTP错误：服务器返回非200状态码

    // 校验错误 (2000-2999)：数据完整性校验错误
    CHECKSUM_MISMATCH = 2001,  // 校验和不匹配：文件内容与预期SHA256不符
    SIGNATURE_INVALID = 2002,  // 签名无效：命令签名验证失败
    PLATFORM_MISMATCH = 2003,  // 平台不匹配：模型/固件与RK3568不兼容
    VERSION_INVALID = 2004,    // 版本无效：版本号格式或值不合法
    INVALID_MANIFEST = 2005,   // 清单无效：模型元数据清单格式错误

    // 安装错误 (3000-3999)：OTA安装过程错误
    DISK_SPACE_INSUFFICIENT = 3001,  // 磁盘空间不足：存储空间不够
    INSTALL_SCRIPT_FAILED = 3002,   // 安装脚本失败：执行安装脚本出错
    BACKUP_FAILED = 3003,           // 备份失败：无法备份当前文件
    ROLLBACK_FAILED = 3004,         // 回滚失败：无法恢复到之前版本
    EXTRACT_FAILED = 3005,          // 解压失败：压缩包解压出错
    VALIDATION_FAILED = 3006,       // 验证失败：安装后验证未通过

    // 配置错误 (4000-4999)：配置文件相关错误
    CONFIG_PARSE_FAILED = 4001,     // 配置解析失败：INI格式解析错误
    CONFIG_INVALID = 4002,          // 配置无效：配置内容不符合规范
    CONFIG_BACKUP_FAILED = 4003,    // 配置备份失败：无法备份当前配置
    CONFIG_RESTORE_FAILED = 4004,   // 配置恢复失败：无法从备份恢复配置

    // 模型错误 (5000-5999)：AI模型相关错误
    MODEL_LOAD_FAILED = 5001,       // 模型加载失败：无法将模型加载到推理引擎
    MODEL_NOT_FOUND = 5002,         // 模型未找到：指定的模型文件不存在
    MODEL_INFERENCE_ERROR = 5003,   // 模型推理错误：模型运行时出错

    // 权限/认证错误 (6000-6999)：安全认证相关错误
    PERMISSION_DENIED = 6001,       // 权限拒绝：操作权限不足
    CREDENTIAL_EXPIRED = 6002,      // 凭据过期：认证凭据已过期
    AUTH_FAILED = 6003,             // 认证失败：用户名密码或证书验证失败

    // 系统错误 (7000-7999)：一般系统级错误
    SERVICE_RESTART_FAILED = 7001,  // 服务重启失败：无法重启应用程序
    REBOOT_FAILED = 7002,           // 重启失败：无法重启设备
    INTERNAL_ERROR = 7003,          // 内部错误：未知内部错误
    FILE_NOT_FOUND = 7004,          // 文件未找到：指定文件不存在
    DIRECTORY_NOT_FOUND = 7005,     // 目录未找到：指定目录不存在
    OPERATION_CANCELLED = 7006,     // 操作取消：用户或系统取消操作
    TIMEOUT = 7007                  // 超时：操作超时未完成
};

// 获取错误码对应的描述字符串
inline const char* errorToString(ErrorCode code) {  // 将错误码转换为可读描述
    switch (code) {
        case ErrorCode::SUCCESS: return "Success";  // 成功
        case ErrorCode::DOWNLOAD_FAILED: return "Download failed";  // 下载失败
        case ErrorCode::DOWNLOAD_TIMEOUT: return "Download timeout";  // 下载超时
        case ErrorCode::NETWORK_UNAVAILABLE: return "Network unavailable";  // 网络不可用
        case ErrorCode::HTTP_ERROR: return "HTTP error";  // HTTP错误
        case ErrorCode::CHECKSUM_MISMATCH: return "Checksum mismatch";  // 校验和不匹配
        case ErrorCode::SIGNATURE_INVALID: return "Signature invalid";  // 签名无效
        case ErrorCode::PLATFORM_MISMATCH: return "Platform mismatch";  // 平台不匹配
        case ErrorCode::VERSION_INVALID: return "Version invalid";  // 版本无效
        case ErrorCode::INVALID_MANIFEST: return "Invalid manifest";  // 清单无效
        case ErrorCode::DISK_SPACE_INSUFFICIENT: return "Disk space insufficient";  // 磁盘空间不足
        case ErrorCode::INSTALL_SCRIPT_FAILED: return "Install script failed";  // 安装脚本失败
        case ErrorCode::BACKUP_FAILED: return "Backup failed";  // 备份失败
        case ErrorCode::ROLLBACK_FAILED: return "Rollback failed";  // 回滚失败
        case ErrorCode::EXTRACT_FAILED: return "Extract failed";  // 解压失败
        case ErrorCode::VALIDATION_FAILED: return "Validation failed";  // 验证失败
        case ErrorCode::CONFIG_PARSE_FAILED: return "Config parse failed";  // 配置解析失败
        case ErrorCode::CONFIG_INVALID: return "Config invalid";  // 配置无效
        case ErrorCode::CONFIG_BACKUP_FAILED: return "Config backup failed";  // 配置备份失败
        case ErrorCode::CONFIG_RESTORE_FAILED: return "Config restore failed";  // 配置恢复失败
        case ErrorCode::MODEL_LOAD_FAILED: return "Model load failed";  // 模型加载失败
        case ErrorCode::MODEL_NOT_FOUND: return "Model not found";  // 模型未找到
        case ErrorCode::MODEL_INFERENCE_ERROR: return "Model inference error";  // 模型推理错误
        case ErrorCode::PERMISSION_DENIED: return "Permission denied";  // 权限拒绝
        case ErrorCode::CREDENTIAL_EXPIRED: return "Credential expired";  // 凭据过期
        case ErrorCode::AUTH_FAILED: return "Authentication failed";  // 认证失败
        case ErrorCode::SERVICE_RESTART_FAILED: return "Service restart failed";  // 服务重启失败
        case ErrorCode::REBOOT_FAILED: return "Reboot failed";  // 重启失败
        case ErrorCode::INTERNAL_ERROR: return "Internal error";  // 内部错误
        case ErrorCode::FILE_NOT_FOUND: return "File not found";  // 文件未找到
        case ErrorCode::DIRECTORY_NOT_FOUND: return "Directory not found";  // 目录未找到
        case ErrorCode::OPERATION_CANCELLED: return "Operation cancelled";  // 操作取消
        case ErrorCode::TIMEOUT: return "Operation timeout";  // 操作超时
        default: return "Unknown error";  // 未知错误
    }
}

} // namespace remote  // 结束远程管理命名空间
