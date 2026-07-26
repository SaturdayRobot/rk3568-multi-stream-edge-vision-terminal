#pragma once

#include "remote/config_manager.h"
#include "remote/model_manager.h"
#include "remote/label_manager.h"
#include "remote/command_handler.h"
#include "remote/mqtt_command_listener.h"
#include "remote/diagnostics_collector.h"
#include "remote/remote_ipc_server.h"
#include "remote/paths.h"

#include <memory>
#include <atomic>
#include <functional>
#include <mutex>
#include <map>
#include <vector>
#include <nlohmann/json.hpp>

namespace remote {

// ============================================================================
// RemoteManager: 远程 OTA 与管理统一管理器
//
// 整合所有远程管理组件，提供统一的初始化、运行、关闭接口，
// 并实现 OPS-003 窄接口管理适配器，与 edge-agent 进程解耦隔离。
// ============================================================================
class RemoteManager {
public:
    // 构造函数
    RemoteManager();
    ~RemoteManager();

    // 初始化所有远程管理组件
    // @param device_id 设备ID
    // @param app_version 应用版本
    // @param fw_version 固件版本
    // @param config_path 配置文件路径
    // @param model_dir 模型目录
    // @param mqtt_config MQTT配置
    // @return true: 成功
    bool initialize(
        const std::string& device_id,
        const std::string& app_version,
        const std::string& fw_version,
        const std::string& config_path,
        const std::string& model_dir,
        const MQTTCommandListener::Config& mqtt_config
    );

    // 模块化独立进程/组件加载接口 (从配置文件自动加载设备参数与安全校验后的 MQTT 配置)
    // 支持作为独立 edge-agent 进程或集成组件直接部署
    bool initializeFromConfig(
        const std::string& config_path,
        const std::string& model_dir = "/userdata/rk3568_inspection_terminal/models",
        const std::string& app_version = "1.0.0"
    );

    // MQTT 安全配置严格校验 (SEC-001)
    // @param config 待校验的 MQTT 配置
    // @param error_msg 校验失败时的错误原因
    // @return true: 校验通过; false: 失败闭环 (fail closed)
    static bool validateMQTTConfig(
        const MQTTCommandListener::Config& config,
        std::string& error_msg
    );

    // 从 INI 配置文件读取并严格校验 MQTT 配置
    // 强制要求 [mqtt] 显式定义所有安全键值 (host, port, tls_enable, allow_anonymous 等)
    static bool loadAndValidateMQTTConfig(
        const std::string& config_path,
        MQTTCommandListener::Config& out_config,
        std::string& error_msg
    );

    // 启动远程管理服务
    bool start();

    // 停止远程管理服务
    void stop();

    // 检查是否运行
    bool isRunning() const { return running_.load(); }

    // 获取组件指针 (内部直接交互)
    ConfigManager* configManager() { return config_mgr_.get(); }
    ModelManager* modelManager() { return model_mgr_.get(); }
    LabelManager* labelManager() { return label_mgr_.get(); }
    CommandHandler* commandHandler() { return cmd_handler_.get(); }
    MQTTCommandListener* mqttListener() { return mqtt_listener_.get(); }
    DiagnosticsCollector* diagnosticsCollector() { return diagnostics_.get(); }
    RemoteIPCServer* ipcServer() { return ipc_server_.get(); }

    // ============================================================================
    // OPS-003 窄接口管理适配器 (不暴露 InferenceService/ModelRegistry Raw Pointers)
    // ============================================================================

    // 1. 查询健康与版本信息
    nlohmann::json queryHealthAndVersion() const;

    // 2. 校验/审计候选模型文件
    nlohmann::json auditCandidateModel(
        const std::string& model_path,
        const std::string& expected_sha256,
        const std::string& model_name = ""
    ) const;

    // 3. 创建与 warm-up 新代次模型 context (Staging 预热)
    nlohmann::json createAndWarmupModelContext(
        const std::string& model_name,
        const std::string& staging_path,
        const std::string& expected_sha256
    );

    // 4. 触发原子代次切换 (Hot-swap Generation Switch)
    nlohmann::json triggerAtomicGenerationSwitch(
        const std::string& model_name,
        const std::string& new_model_path
    );

    // 5. 查询代次切换结果与历史记录
    nlohmann::json querySwitchResult(const std::string& switch_id = "") const;

    // 6. IPC 请求处理分配入口
    RemoteIPCServer::Response handleIPCRequest(const RemoteIPCServer::Request& request);

    // 7. IPC Server 显式控制接口
    bool startIPCServer(const std::string& socket_path = "/tmp/video_ai_ipc.sock");
    void stopIPCServer();

    // 发布设备状态
    void publishStatus();

    // 发布事件
    void publishEvent(const nlohmann::json& event);

    // 设置重启服务回调
    void setRestartServiceCallback(std::function<void()> callback);

    // 设置重启设备回调
    void setRebootCallback(std::function<void()> callback);

    // 获取统计信息
    struct Stats {
        uint64_t ota_commands_received = 0;
        uint64_t ota_commands_success = 0;
        uint64_t ota_commands_failed = 0;
        uint64_t diagnostics_generated = 0;
        bool mqtt_connected = false;
        bool ipc_server_running = false;
        uint64_t ipc_requests_total = 0;
    };
    Stats getStats() const;

private:
    // 创建目录结构
    bool createDirectories();

    // 初始化目录路径
    void initializePaths();

private:
    std::unique_ptr<ConfigManager> config_mgr_;
    std::unique_ptr<ModelManager> model_mgr_;
    std::unique_ptr<LabelManager> label_mgr_;
    std::unique_ptr<CommandHandler> cmd_handler_;
    std::unique_ptr<MQTTCommandListener> mqtt_listener_;
    std::unique_ptr<DiagnosticsCollector> diagnostics_;
    std::unique_ptr<RemoteIPCServer> ipc_server_;

    std::string device_id_;
    std::string app_version_;
    std::string fw_version_;

    std::atomic<bool> running_{false};
    std::atomic<bool> initialized_{false};

    // 统计
    std::atomic<uint64_t> ota_commands_received_{0};
    std::atomic<uint64_t> ota_commands_success_{0};
    std::atomic<uint64_t> ota_commands_failed_{0};
    std::atomic<uint64_t> diagnostics_generated_{0};

    // OPS-003 Generation 跟踪
    struct GenerationInfo {
        uint64_t active_generation = 1;
        std::string active_version = "1.0.0";
        std::string active_path;
        int64_t last_switched_at = 0;
        std::string last_switch_id;
    };
    mutable std::mutex generation_mutex_;
    std::map<std::string, GenerationInfo> generation_map_;

    struct SwitchRecord {
        std::string switch_id;
        std::string model_name;
        uint64_t generation = 0;
        std::string old_path;
        std::string new_path;
        bool success = false;
        std::string message;
        int64_t timestamp = 0;
    };
    std::vector<SwitchRecord> switch_history_;
};

} // namespace remote
