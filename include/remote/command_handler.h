#pragma once

#include "command_types.h"
#include "error_codes.h"
#include "config_manager.h"
#include "model_manager.h"
#include "label_manager.h"
#include <nlohmann/json.hpp>
#include <functional>
#include <memory>
#include <mutex>
#include <atomic>

namespace remote {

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
    // 响应回调
    using ResponseCallback = std::function<void(const nlohmann::json& response)>;
    // MQTT发布回调
    using MqttPublishCallback = std::function<bool(const std::string& topic, const std::string& payload, int qos, bool retain)>;
    // 服务重启回调
    using RestartServiceCallback = std::function<void()>;
    // 设备重启回调
    using RebootCallback = std::function<void()>;

    // 构造/析构
    CommandHandler(
        ConfigManager* config_mgr,
        ModelManager* model_mgr,
        LabelManager* label_mgr
    );
    ~CommandHandler();

    // 设置回调函数
    void setMqttPublishCallback(MqttPublishCallback callback);
    void setRestartServiceCallback(RestartServiceCallback callback);
    void setRebootCallback(RebootCallback callback);

    // 设置设备信息
    void setDeviceInfo(const std::string& device_id, const std::string& app_version, const std::string& fw_version);

    // 处理命令
    // @param command_json 命令JSON
    // @param on_response 响应回调
    void handleCommand(const std::string& command_json, ResponseCallback on_response);

    // 处理命令 (已解析格式)
    void handleCommand(const Command& command, ResponseCallback on_response);

    // 发送命令进度
    void sendProgress(const std::string& cmd_id, int percent, const std::string& status);

    // 发送命令结果
    void sendResult(const std::string& cmd_id, bool success, ErrorCode code, const std::string& message);

    // 发送命令进度到指定主题
    void sendProgressToTopic(const std::string& cmd_id, const std::string& topic, int percent, const std::string& status);

    // 发送命令结果到指定主题
    void sendResultToTopic(const std::string& cmd_id, const std::string& topic, bool success, ErrorCode code, const std::string& message);

    // 获取待处理的命令数量
    size_t pendingCommandCount() const;

    // 获取命令历史
    std::vector<CommandResult> getCommandHistory(size_t max_count = 100) const;

    // 取消命令
    bool cancelCommand(const std::string& cmd_id);

    // 获取设备状态JSON
    nlohmann::json getDeviceStatus() const;

    // 获取设备信息JSON
    nlohmann::json getDeviceInfo() const;

private:
    // 处理配置更新命令
    void handleConfigUpdate(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);

    // 处理配置获取命令
    void handleConfigGet(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);

    // 处理配置回滚命令
    void handleConfigRollback(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);

    // 处理模型更新命令
    void handleModelUpdate(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);

    // 处理模型回滚命令
    void handleModelRollback(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);

    // 处理模型信息查询
    void handleModelGetInfo(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);

    // 处理标签更新命令
    void handleLabelUpdate(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);

    // 处理服务重启命令
    void handleRestartService(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);

    // 处理设备重启命令
    void handleRebootDevice(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);

    // 处理诊断收集命令
    void handleCollectDiagnostics(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);

    // 处理状态查询命令
    void handleGetStatus(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);

    // 处理设备信息查询
    void handleGetDeviceInfo(const nlohmann::json& payload, const Command& cmd, ResponseCallback on_response);

    // 解析命令JSON
    bool parseCommand(const nlohmann::json& json, Command& out_cmd);

    // 创建响应JSON
    nlohmann::json createResponse(const Command& cmd, CommandStatus status, bool success, const std::string& message);

    // 记录命令结果
    void recordCommandResult(const CommandResult& result);

    // 生成命令ID
    std::string generateCommandId() const;

private:
    ConfigManager* config_mgr_;
    ModelManager* model_mgr_;
    LabelManager* label_mgr_;

    MqttPublishCallback mqtt_publish_;
    RestartServiceCallback restart_service_;
    RebootCallback reboot_device_;

    std::string device_id_;
    std::string app_version_;
    std::string fw_version_;

    std::vector<CommandResult> command_history_;
    std::atomic<bool> running_;
    mutable std::mutex mutex_;
    mutable std::mutex history_mutex_;
    size_t max_history_size_ = 100;
};

} // namespace remote
