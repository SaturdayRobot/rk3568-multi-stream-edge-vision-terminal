/**
 * @file config_manager.h
 * @brief 配置文件远程管理
 *
 * 功能：
 *   - 接收云端下发的配置文件
 *   - SHA256 校验
 *   - 配置备份
 *   - 配置验证
 *   - 配置回滚
 *   - 配置版本管理
 */

#pragma once

#include "remote/command/error_codes.h"  // 错误码定义
#include "remote/command/command_types.h"  // 命令类型定义
#include <string>  // 标准字符串
#include <vector>  // 动态数组
#include <functional>  // 函数对象
#include <mutex>  // 互斥锁

namespace remote {  // 远程管理模块命名空间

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
    using ProgressCallback = std::function<void(int percent, const std::string& status)>;  // 配置更新进度回调函数：通知调用者当前更新进度百分比和状态描述
    // 结果回调：success, message
    using ResultCallback = std::function<void(bool success, const std::string& message)>;  // 配置更新结果回调函数：通知更新成功或失败及详细原因

    // 配置版本信息
    struct ConfigVersion {  // 配置版本元数据：记录每个备份版本的信息，用于版本追踪和回滚
        std::string version;  // 版本号：如"v1.2.0"，用于版本标识和回滚选择
        std::string hash;  // 配置内容的SHA256哈希值：用于校验配置完整性和去重
        std::string file_path;  // 备份文件路径：存储历史版本配置文件的绝对路径
        int64_t created_at = 0;  // 创建时间戳（毫秒）：记录版本创建时刻，用于版本排序
        std::string changelog;  // 变更说明：描述该版本配置的主要变更内容，便于问题排查
    };

    // 配置更新结果
    struct UpdateResult {  // 配置更新结果：封装配置更新操作的结果信息
        bool success = false;  // 是否成功：标识更新操作是否顺利完成
        ErrorCode error_code = ErrorCode::SUCCESS;  // 错误码：详细错误类型，成功时为SUCCESS
        std::string message;  // 结果消息：成功或失败的详细描述信息
        std::string backup_path;  // 备份文件路径：旧配置的备份路径，可用于回滚
        std::string applied_version;  // 已应用的版本号：更新后配置的版本标识
    };

    // 构造/析构
    ConfigManager();  // 构造函数，使用默认路径
    ~ConfigManager();  // 析构函数

    // 初始化
    // @param config_dir 配置目录
    // @param config_file 当前配置文件路径
    // @return true: 成功
    bool initialize(const std::string& config_dir, const std::string& config_file);  // 初始化配置管理器

    // 应用新配置
    // @param new_config_content 新配置文件内容 (INI格式)
    // @param checksum SHA256校验和
    // @param version 版本号 (可选)
    // @param changelog 变更说明 (可选)
    // @param on_progress 进度回调
    // @param on_result 结果回调
    void applyConfig(  // 应用新配置文件
        const std::string& new_config_content,  // 新配置文件内容
        const std::string& checksum,  // SHA256校验和
        const std::string& version = "",  // 版本号
        const std::string& changelog = "",  // 变更说明
        ProgressCallback on_progress = nullptr,  // 进度回调
        ResultCallback on_result = nullptr  // 结果回调
    );

    // 应用远程URL配置
    // @param url 配置文件下载URL
    // @param checksum SHA256校验和
    // @param version 版本号
    // @param on_progress 进度回调
    // @param on_result 结果回调
    void applyConfigFromUrl(  // 从URL下载并应用配置
        const std::string& url,  // 下载URL
        const std::string& checksum,  // SHA256校验和
        const std::string& version = "",  // 版本号
        ProgressCallback on_progress = nullptr,  // 进度回调
        ResultCallback on_result = nullptr  // 结果回调
    );

    // 回滚到指定版本
    // @param version 版本号 (空表示回滚到上一个版本)
    // @param on_result 结果回调
    void rollback(const std::string& version = "", ResultCallback on_result = nullptr);  // 回滚配置

    // 获取当前配置哈希
    std::string getCurrentConfigHash() const;  // 返回当前配置的SHA256哈希

    // 获取当前配置版本
    std::string getCurrentVersion() const;  // 返回当前配置版本号

    // 获取配置版本历史
    std::vector<ConfigVersion> getVersionHistory() const;  // 返回版本历史列表

    // 校验配置语法
    // @param config_content 配置内容
    // @param error_msg 错误信息输出
    // @return true: 有效
    bool validateConfig(const std::string& config_content, std::string* error_msg = nullptr) const;  // 验证INI语法

    // 获取当前配置文件路径
    std::string getConfigFilePath() const;  // 返回当前配置文件路径

    // 检查是否需要重启服务才能生效
    bool requiresRestart() const;  // 返回是否需要重启

private:
    // 下载配置文件
    bool downloadConfig(const std::string& url, std::string& output_path);  // 使用curl下载配置文件

    // 校验SHA256
    bool verifyChecksum(const std::string& content, const std::string& expected_hash);  // 验证内容哈希

    // 计算SHA256
    std::string computeChecksum(const std::string& content);  // 计算内容哈希

    // 备份当前配置
    bool backupCurrentConfig(const std::string& version, const std::string& changelog);  // 创建配置备份

    // 应用配置到文件
    bool applyConfigToFile(const std::string& new_config_path);  // 写入配置文件

    // 清理旧备份 (保留最近N个)
    void cleanupOldBackups(int keep_count = 5);  // 删除多余的备份

    // 通知结果
    void notifyResult(bool success, ErrorCode code, const std::string& message);  // 触发结果回调

    // 从INI内容提取版本 (如果有)
    std::string extractVersionFromConfig(const std::string& content) const;  // 从配置中提取版本号

    // 检查配置是否需要重启
    bool checkRequiresRestart(const std::string& old_content, const std::string& new_content) const;  // 判断是否需要重启

private:
    std::string config_dir_;  // 配置目录路径：存储配置文件和备份文件的根目录
    std::string current_config_path_;  // 当前配置文件路径：正在使用的配置文件的完整路径
    std::string current_version_;  // 当前版本号：当前配置的版本标识符
    std::string current_hash_;  // 当前配置哈希：当前配置文件内容的SHA256值
    std::vector<ConfigVersion> version_history_;  // 版本历史列表：所有备份版本的元数据记录
    std::vector<std::string> backup_paths_;  // 备份文件路径列表：所有备份文件的路径，用于清理旧备份
    bool requires_restart_ = false;  // 是否需要重启标志：标识新配置是否需要重启服务才能生效
    mutable std::mutex mutex_;  // 保护内部状态的互斥锁：线程安全保护，支持多线程并发访问
    ProgressCallback progress_callback_;  // 进度回调函数：异步通知配置更新的当前进度
    ResultCallback result_callback_;  // 结果回调函数：异步通知配置更新的最终结果
};

} // namespace remote  // 结束远程管理命名空间
