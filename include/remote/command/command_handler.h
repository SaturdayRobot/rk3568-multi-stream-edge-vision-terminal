/**
 * @file command_handler.h
 * @brief 命令处理器
 *
 * 功能：
 *   - 解析和分发云端下发的命令
 *   - 调用相应的管理器执行
 *   - 命令执行进度和结果回调
 *   - 命令历史记录
 */

#pragma once

#include "remote/command/command_types.h"  // 命令类型和状态定义
#include "remote/command/error_codes.h"  // 错误码定义
#include "remote/command/command_verifier.h"  // 命令验签器
#include "remote/update/config_manager.h"  // 配置管理器
#include "remote/update/model_manager.h"  // 模型管理器
#include "remote/update/label_manager.h"  // 标签管理器
#include <nlohmann/json.hpp>  // JSON处理库
#include <functional>  // std::function函数对象
#include <memory>  // std::unique_ptr智能指针
#include <mutex>  // 互斥锁
#include <atomic>  // 原子变量

namespace remote {  // 远程管理模块命名空间

// ============================================================================
// CommandHandler: 命令处理器
//
// 功能：
//   - 解析和分发云端下发的命令
//   - 调用相应的管理器执行
//   - 命令执行进度和结果回调
//   - 命令历史记录
// ============================================================================
class CommandHandler {
public:
    // 响应回调：命令处理完成后回调，参数为响应JSON
    using ResponseCallback = std::function<void(const nlohmann::json& response)>;
    // MQTT发布回调：用于发布消息到MQTT，参数为topic、payload、qos、retain
    using MqttPublishCallback = std::function<bool(const std::string& topic, const std::string& payload, int qos, bool retain)>;
    // 服务重启回调：用于触发服务重启
    using RestartServiceCallback = std::function<void()>;
    // 设备重启回调：用于触发设备重启
    using RebootCallback = std::function<void()>;

    // 构造/析构
    CommandHandler(  // 构造函数：传入配置、模型、标签管理器的指针
        ConfigManager* config_mgr,  // 配置管理器指针
        ModelManager* model_mgr,  // 模型管理器指针
        LabelManager* label_mgr  // 标签管理器指针
    );
    ~CommandHandler();  // 析构函数：清理资源

    // 设置回调函数
    void setMqttPublishCallback(MqttPublishCallback callback);  // 设置MQTT发布回调，用于发送命令响应
    void setRestartServiceCallback(RestartServiceCallback callback);  // 设置服务重启回调，收到重启命令时调用
    void setRebootCallback(RebootCallback callback);  // 设置设备重启回调，收到重启设备命令时调用
    void setCommandVerifier(std::unique_ptr<CommandVerifier> verifier);  // 设置命令验签器，用于验证命令签名

    // 设置设备信息
    void setDeviceInfo(const std::string& device_id, const std::string& app_version, const std::string& fw_version);  // 保存设备ID和应用版本信息

    // 处理命令
    // @param command_json 命令JSON字符串
    // @param on_response 响应回调
    void handleCommand(const std::string& command_json, ResponseCallback on_response);  // 处理JSON字符串格式的命令

    // 处理命令 (已解析格式)
    void handleCommand(const Command& command, ResponseCallback on_response);  // 处理已解析的Command结构命令

    // 发送命令进度
    void sendProgress(const std::string& cmd_id, int percent, const std::string& status);  // 发送命令执行进度到MQTT

    // 发送命令结果
    void sendResult(const std::string& cmd_id, bool success, ErrorCode code, const std::string& message);  // 发送命令执行结果到MQTT

    // 发送命令进度到指定主题
    void sendProgressToTopic(const std::string& cmd_id, const std::string& topic, int percent, const std::string& status);  // 发送到自定义MQTT主题

    // 发送命令结果到指定主题
    void sendResultToTopic(const std::string& cmd_id, const std::string& topic, bool success, ErrorCode code, const std::string& message);  // 发送到自定义MQTT主题

    // 获取待处理的命令数量
    size_t pendingCommandCount() const;  // 返回状态为PENDING或IN_PROGRESS的命令数

    // 获取命令历史
    std::vector<CommandResult> getCommandHistory(size_t max_count = 100) const;  // 获取最近的命令执行历史

    // 取消命令
    bool cancelCommand(const std::string& cmd_id);  // 取消指定ID的命令，只能取消PENDING状态的命令

    // 获取设备状态JSON
    nlohmann::json getDeviceStatus() const;  // 获取设备运行状态信息

    // 获取设备信息JSON
    nlohmann::json getDeviceInfo() const;  // 获取设备硬件信息

private:
    // 处理配置更新命令
    void handleConfigUpdate(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);  // 调用ConfigManager更新配置

    // 处理配置获取命令
    void handleConfigGet(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);  // 查询当前配置信息

    // 处理配置回滚命令
    void handleConfigRollback(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);  // 回滚到之前版本的配置

    // 处理模型更新命令
    void handleModelUpdate(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);  // 调用ModelManager更新模型

    // 处理模型回滚命令
    void handleModelRollback(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);  // 回滚到之前版本的模型

    // 处理模型信息查询
    void handleModelGetInfo(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);  // 查询已安装模型信息

    // 处理标签更新命令
    void handleLabelUpdate(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);  // 调用LabelManager更新标签

    // 处理服务重启命令
    void handleRestartService(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);  // 延迟2秒后调用重启回调

    // 处理设备重启命令
    void handleRebootDevice(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);  // 延迟3秒后调用重启设备回调

    // 处理诊断收集命令
    void handleCollectDiagnostics(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);  // 收集系统诊断信息

    // 处理状态查询命令
    void handleGetStatus(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);  // 返回设备状态JSON

    // 处理设备信息查询
    void handleGetDeviceInfo(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);  // 返回设备硬件信息JSON

    // 解析命令JSON
    bool parseCommand(const nlohmann::json& json, Command& out_cmd);  // 将JSON解析为Command结构

    // 创建响应JSON
    nlohmann::json createResponse(const Command& cmd, CommandStatus status, bool success, const std::string& message);  // 生成标准响应格式

    // 记录命令结果
    void recordCommandResult(const CommandResult& result);  // 将结果添加到历史记录

    // 生成命令ID
    std::string generateCommandId() const;  // 生成唯一命令ID（时间戳+随机数）

    // 获取运行时间（秒）
    int64_t getUptimeSeconds() const;  // 从/proc/uptime读取系统运行时间

    // 生成MQTT Topic路径
    std::string makeTopicPath(const std::string& suffix) const;  // 拼接"devices/{device_id}/{suffix}"

private:
    ConfigManager* config_mgr_;  // 配置管理器指针（不拥有）
    ModelManager* model_mgr_;  // 模型管理器指针（不拥有）
    LabelManager* label_mgr_;  // 标签管理器指针（不拥有）

    MqttPublishCallback mqtt_publish_;  // MQTT发布回调函数
    RestartServiceCallback restart_service_;  // 服务重启回调函数
    RebootCallback reboot_device_;  // 设备重启回调函数
    std::unique_ptr<CommandVerifier> command_verifier_;  // 命令验签器（拥有）

    std::string device_id_;  // 设备唯一标识
    std::string app_version_;  // 应用版本号
    std::string fw_version_;  // 固件版本号

    std::vector<CommandResult> command_history_;  // 命令历史记录
    std::atomic<bool> running_;  // 运行状态标志
    mutable std::mutex mutex_;  // 保护内部状态的互斥锁
    mutable std::mutex history_mutex_;  // 保护命令历史的互斥锁
    size_t max_history_size_ = 100;  // 最大历史记录条数
};

} // namespace remote  // 结束远程管理命名空间
