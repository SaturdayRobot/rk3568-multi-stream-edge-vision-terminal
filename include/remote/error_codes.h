#pragma once

#include <string>

namespace remote {

// ============================================================================
// OTA 与远程管理错误码定义
// ============================================================================
enum class ErrorCode : int {
    SUCCESS = 0,

    // 下载错误 (1000-1999)
    DOWNLOAD_FAILED = 1001,
    DOWNLOAD_TIMEOUT = 1002,
    NETWORK_UNAVAILABLE = 1003,
    HTTP_ERROR = 1004,

    // 校验错误 (2000-2999)
    CHECKSUM_MISMATCH = 2001,
    SIGNATURE_INVALID = 2002,
    PLATFORM_MISMATCH = 2003,
    VERSION_INVALID = 2004,
    INVALID_MANIFEST = 2005,

    // 安装错误 (3000-3999)
    DISK_SPACE_INSUFFICIENT = 3001,
    INSTALL_SCRIPT_FAILED = 3002,
    BACKUP_FAILED = 3003,
    ROLLBACK_FAILED = 3004,
    EXTRACT_FAILED = 3005,
    VALIDATION_FAILED = 3006,

    // 配置错误 (4000-4999)
    CONFIG_PARSE_FAILED = 4001,
    CONFIG_INVALID = 4002,
    CONFIG_BACKUP_FAILED = 4003,
    CONFIG_RESTORE_FAILED = 4004,

    // 模型错误 (5000-5999)
    MODEL_LOAD_FAILED = 5001,
    MODEL_NOT_FOUND = 5002,
    MODEL_INFERENCE_ERROR = 5003,

    // 权限/认证错误 (6000-6999)
    PERMISSION_DENIED = 6001,
    CREDENTIAL_EXPIRED = 6002,
    AUTH_FAILED = 6003,

    // 系统错误 (7000-7999)
    SERVICE_RESTART_FAILED = 7001,
    REBOOT_FAILED = 7002,
    INTERNAL_ERROR = 7003,
    FILE_NOT_FOUND = 7004,
    DIRECTORY_NOT_FOUND = 7005,
    OPERATION_CANCELLED = 7006,
    TIMEOUT = 7007
};

// 获取错误码对应的描述字符串
inline const char* errorToString(ErrorCode code) {
    switch (code) {
        case ErrorCode::SUCCESS: return "Success";
        case ErrorCode::DOWNLOAD_FAILED: return "Download failed";
        case ErrorCode::DOWNLOAD_TIMEOUT: return "Download timeout";
        case ErrorCode::NETWORK_UNAVAILABLE: return "Network unavailable";
        case ErrorCode::HTTP_ERROR: return "HTTP error";
        case ErrorCode::CHECKSUM_MISMATCH: return "Checksum mismatch";
        case ErrorCode::SIGNATURE_INVALID: return "Signature invalid";
        case ErrorCode::PLATFORM_MISMATCH: return "Platform mismatch";
        case ErrorCode::VERSION_INVALID: return "Version invalid";
        case ErrorCode::INVALID_MANIFEST: return "Invalid manifest";
        case ErrorCode::DISK_SPACE_INSUFFICIENT: return "Disk space insufficient";
        case ErrorCode::INSTALL_SCRIPT_FAILED: return "Install script failed";
        case ErrorCode::BACKUP_FAILED: return "Backup failed";
        case ErrorCode::ROLLBACK_FAILED: return "Rollback failed";
        case ErrorCode::EXTRACT_FAILED: return "Extract failed";
        case ErrorCode::VALIDATION_FAILED: return "Validation failed";
        case ErrorCode::CONFIG_PARSE_FAILED: return "Config parse failed";
        case ErrorCode::CONFIG_INVALID: return "Config invalid";
        case ErrorCode::CONFIG_BACKUP_FAILED: return "Config backup failed";
        case ErrorCode::CONFIG_RESTORE_FAILED: return "Config restore failed";
        case ErrorCode::MODEL_LOAD_FAILED: return "Model load failed";
        case ErrorCode::MODEL_NOT_FOUND: return "Model not found";
        case ErrorCode::MODEL_INFERENCE_ERROR: return "Model inference error";
        case ErrorCode::PERMISSION_DENIED: return "Permission denied";
        case ErrorCode::CREDENTIAL_EXPIRED: return "Credential expired";
        case ErrorCode::AUTH_FAILED: return "Authentication failed";
        case ErrorCode::SERVICE_RESTART_FAILED: return "Service restart failed";
        case ErrorCode::REBOOT_FAILED: return "Reboot failed";
        case ErrorCode::INTERNAL_ERROR: return "Internal error";
        case ErrorCode::FILE_NOT_FOUND: return "File not found";
        case ErrorCode::DIRECTORY_NOT_FOUND: return "Directory not found";
        case ErrorCode::OPERATION_CANCELLED: return "Operation cancelled";
        case ErrorCode::TIMEOUT: return "Operation timeout";
        default: return "Unknown error";
    }
}

} // namespace remote
