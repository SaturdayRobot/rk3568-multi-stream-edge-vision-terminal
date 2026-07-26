#pragma once

#include "error_codes.h"
#include "command_types.h"
#include <string>
#include <vector>
#include <functional>
#include <mutex>

namespace remote {

// ============================================================================
// ConfigManager: 配置文件远程管理
//
// 功能：
//   - 接收云端下发的配置文件
//   - SHA256 校验
//   - 配置备份
//   - 配置验证
//   - 配置回滚
//   - 配置版本管理
// ============================================================================
class ConfigManager {
public:
    // 进度回调：percent (0-100), status message
    using ProgressCallback = std::function<void(int percent, const std::string& status)>;
    // 结果回调：success, message
    using ResultCallback = std::function<void(bool success, const std::string& message)>;

    // 配置版本信息
    struct ConfigVersion {
        std::string version;
        std::string hash;
        std::string file_path;
        int64_t created_at = 0;
        std::string changelog;
    };

    // 配置更新结果
    struct UpdateResult {
        bool success = false;
        ErrorCode error_code = ErrorCode::SUCCESS;
        std::string message;
        std::string backup_path;
        std::string applied_version;
    };

    // 构造/析构
    ConfigManager();
    ~ConfigManager();

    // 初始化
    // @param config_dir 配置目录
    // @param config_file 当前配置文件路径
    // @return true: 成功
    bool initialize(const std::string& config_dir, const std::string& config_file);

    // 应用新配置
    // @param new_config_content 新配置文件内容 (INI格式)
    // @param checksum SHA256校验和
    // @param version 版本号 (可选)
    // @param changelog 变更说明 (可选)
    // @param on_progress 进度回调
    // @param on_result 结果回调
    void applyConfig(
        const std::string& new_config_content,
        const std::string& checksum,
        const std::string& version = "",
        const std::string& changelog = "",
        ProgressCallback on_progress = nullptr,
        ResultCallback on_result = nullptr
    );

    // 应用远程URL配置
    // @param url 配置文件下载URL
    // @param checksum SHA256校验和
    // @param version 版本号
    // @param on_progress 进度回调
    // @param on_result 结果回调
    void applyConfigFromUrl(
        const std::string& url,
        const std::string& checksum,
        const std::string& version = "",
        ProgressCallback on_progress = nullptr,
        ResultCallback on_result = nullptr
    );

    // 回滚到指定版本
    // @param version 版本号 (空表示回滚到上一个版本)
    // @param on_result 结果回调
    void rollback(const std::string& version = "", ResultCallback on_result = nullptr);

    // 获取当前配置哈希
    std::string getCurrentConfigHash() const;

    // 获取当前配置版本
    std::string getCurrentVersion() const;

    // 获取配置版本历史
    std::vector<ConfigVersion> getVersionHistory() const;

    // 校验配置语法
    // @param config_content 配置内容
    // @param error_msg 错误信息输出
    // @return true: 有效
    bool validateConfig(const std::string& config_content, std::string* error_msg = nullptr) const;

    // 获取当前配置文件路径
    std::string getConfigFilePath() const;

    // 检查是否需要重启服务才能生效
    bool requiresRestart() const;

private:
    // 下载配置文件
    bool downloadConfig(const std::string& url, std::string& output_path);

    // 校验SHA256
    bool verifyChecksum(const std::string& content, const std::string& expected_hash);

    // 计算SHA256
    std::string computeChecksum(const std::string& content);

    // 备份当前配置
    bool backupCurrentConfig(const std::string& version, const std::string& changelog);

    // 应用配置到文件
    bool applyConfigToFile(const std::string& new_config_path);

    // 清理旧备份 (保留最近N个)
    void cleanupOldBackups(int keep_count = 5);

    // 通知结果
    void notifyResult(bool success, ErrorCode code, const std::string& message);

    // 从INI内容提取版本 (如果有)
    std::string extractVersionFromConfig(const std::string& content) const;

    // 检查配置是否需要重启
    bool checkRequiresRestart(const std::string& old_content, const std::string& new_content) const;

private:
    std::string config_dir_;
    std::string current_config_path_;
    std::string current_version_;
    std::string current_hash_;
    std::vector<ConfigVersion> version_history_;
    std::vector<std::string> backup_paths_;
    bool requires_restart_ = false;
    mutable std::mutex mutex_;
    ProgressCallback progress_callback_;
    ResultCallback result_callback_;
};

} // namespace remote
