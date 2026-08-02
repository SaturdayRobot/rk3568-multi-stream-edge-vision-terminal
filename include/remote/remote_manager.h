#pragma once

#include "remote/update/config_manager.h"  // 配置管理器
#include "remote/update/model_manager.h"  // 模型管理器
#include "remote/update/label_manager.h"  // 标签管理器
#include "remote/command/command_handler.h"  // 命令处理器
#include "remote/transport/mqtt_command_listener.h"  // MQTT命令通道
#include "remote/diagnostics/diagnostics_collector.h"  // 诊断收集器
#include "remote/transport/remote_ipc_server.h"  // IPC服务器
#include "remote/paths.h"  // 路径常量

#include <memory>  // 智能指针
#include <atomic>  // 原子变量
#include <functional>  // std::function
#include <mutex>  // 互斥锁
#include <map>  // 映射容器
#include <vector>  // 动态数组
#include <nlohmann/json.hpp>  // JSON处理库

namespace remote {  // 远程管理模块命名空间

// ============================================================================
// RemoteManager: 远程 OTA 与管理统一管理器
//
// 整合所有远程管理组件，提供统一的初始化、运行、关闭接口，
// 并实现 OPS-003 窄接口管理适配器，与 edge-agent 进程解耦隔离。
// ============================================================================
class RemoteManager {
public:
    // 构造函数
    RemoteManager();  // 创建远程管理器实例
    ~RemoteManager();  // 析构函数，清理所有组件

    // 初始化所有远程管理组件
    // @param device_id 设备唯一标识符，用于MQTT Topic和命令路由
    // @param app_version 应用版本号，用于版本协商和OTA判断
    // @param fw_version 固件版本号，用于版本协商和OTA判断
    // @param config_path 配置文件路径（INI格式）
    // @param model_dir 模型文件存放目录
    // @param mqtt_config MQTT连接和订阅配置
    // @return true: 初始化成功; false: 初始化失败
    bool initialize(  // 初始化所有子组件
        const std::string& device_id,  // 设备ID
        const std::string& app_version,  // 应用版本
        const std::string& fw_version,  // 固件版本
        const std::string& config_path,  // 配置文件路径
        const std::string& model_dir,  // 模型目录
        const MQTTCommandListener::Config& mqtt_config  // MQTT配置
    );

    // 模块化独立进程/组件加载接口 (从配置文件自动加载设备参数与安全校验后的 MQTT 配置)
    // 支持作为独立 edge-agent 进程或集成组件直接部署
    // @param config_path 配置文件路径，自动解析所有远程管理参数
    // @param model_dir 模型目录路径
    // @param app_version 应用版本号
    // @return true: 加载成功; false: 加载失败
    bool initializeFromConfig(  // 从配置文件初始化
        const std::string& config_path,  // 配置文件路径
        const std::string& model_dir = "/userdata/rk3568_inspection_terminal/models",  // 模型目录
        const std::string& app_version = "1.0.0"  // 应用版本
    );

    // MQTT 安全配置严格校验 (SEC-001)
    // @param config 待校验的 MQTT 配置
    // @param error_msg 校验失败时的错误原因
    // @return true: 校验通过; false: 失败闭环 (fail closed)
    static bool validateMQTTConfig(  // 验证MQTT配置安全性
        const MQTTCommandListener::Config& config,  // 待验证的配置
        std::string& error_msg  // 错误消息输出
    );

    // 从 INI 配置文件读取并严格校验 MQTT 配置
    // 强制要求 [mqtt] 显式定义所有安全键值 (host, port, tls_enable, allow_anonymous 等)
    // @param config_path INI配置文件路径
    // @param out_config 输出解析后的MQTT配置
    // @param error_msg 错误消息输出
    // @return true: 解析并校验成功; false: 失败
    static bool loadAndValidateMQTTConfig(  // 从INI加载并验证MQTT配置
        const std::string& config_path,  // 配置文件路径
        MQTTCommandListener::Config& out_config,  // 输出配置
        std::string& error_msg  // 错误消息
    );

    // 从 INI 配置文件读取命令验签配置
    // 远程管理启用时必须显式开启命令验签并配置密钥文件
    // @param config_path INI配置文件路径
    // @param device_id 设备ID，用于验签配置
    // @param out_config 输出解析后的验签配置
    // @param error_msg 错误消息输出
    // @return true: 解析并校验成功; false: 失败
    static bool loadAndValidateCommandVerifierConfig(  // 从INI加载并验证验签配置
        const std::string& config_path,  // 配置文件路径
        const std::string& device_id,  // 设备ID
        CommandVerifier::Config& out_config,  // 输出配置
        std::string& error_msg  // 错误消息
    );

    // 启动远程管理服务
    // @return true: 启动成功; false: 启动失败
    bool start();  // 启动MQTT监听和IPC服务

    // 停止远程管理服务
    void stop();  // 停止所有子组件

    // 检查是否运行
    // @return true: 正在运行; false: 已停止
    bool isRunning() const { return running_.load(); }  // 返回运行状态

    // 获取组件指针 (内部直接交互)
    ConfigManager* configManager() { return config_mgr_.get(); }  // 获取配置管理器
    ModelManager* modelManager() { return model_mgr_.get(); }  // 获取模型管理器
    LabelManager* labelManager() { return label_mgr_.get(); }  // 获取标签管理器
    CommandHandler* commandHandler() { return cmd_handler_.get(); }  // 获取命令处理器
    MQTTCommandListener* mqttListener() { return mqtt_listener_.get(); }  // 获取MQTT监听器
    DiagnosticsCollector* diagnosticsCollector() { return diagnostics_.get(); }  // 获取诊断收集器
    RemoteIPCServer* ipcServer() { return ipc_server_.get(); }  // 获取IPC服务器

    // ============================================================================
    // OPS-003 窄接口管理适配器 (不暴露 InferenceService/ModelRegistry Raw Pointers)
    // ============================================================================

    // 1. 查询健康与版本信息
    // @return JSON格式的健康和版本信息
    nlohmann::json queryHealthAndVersion() const;  // 返回设备健康状态和应用版本

    // 2. 校验/审计候选模型文件
    // @param model_path 待校验的模型文件路径
    // @param expected_sha256 期望的SHA256校验值
    // @param model_name 模型名称（可选）
    // @return JSON格式的审计结果
    nlohmann::json auditCandidateModel(  // 审计候选模型完整性
        const std::string& model_path,  // 模型路径
        const std::string& expected_sha256,  // 期望哈希
        const std::string& model_name = ""  // 模型名称
    ) const;

    // 3. 创建与 warm-up 新代次模型 context (Staging 预热)
    // @param model_name 模型名称
    // @param staging_path 预热模型文件路径
    // @param expected_sha256 期望的SHA256校验值
    // @return JSON格式的预热结果
    nlohmann::json createAndWarmupModelContext(  // 预热新模型上下文
        const std::string& model_name,  // 模型名称
        const std::string& staging_path,  // 预热路径
        const std::string& expected_sha256  // 期望哈希
    );

    // 4. 触发原子代次切换 (Hot-swap Generation Switch)
    // @param model_name 模型名称
    // @param new_model_path 新模型文件路径
    // @return JSON格式的切换结果
    nlohmann::json triggerAtomicGenerationSwitch(  // 触发原子代次切换
        const std::string& model_name,  // 模型名称
        const std::string& new_model_path  // 新模型路径
    );

    // 5. 查询代次切换结果与历史记录
    // @param switch_id 切换ID（空表示查询最新）
    // @return JSON格式的切换历史
    nlohmann::json querySwitchResult(const std::string& switch_id = "") const;  // 查询切换结果

    // 6. IPC 请求处理分配入口
    // @param request IPC请求数据
    // @return IPC响应数据
    RemoteIPCServer::Response handleIPCRequest(const RemoteIPCServer::Request& request);  // 处理IPC请求

    // 7. IPC Server 显式控制接口
    // @param socket_path Socket文件路径（可选）
    // @return true: 启动成功; false: 启动失败
    bool startIPCServer(const std::string& socket_path = "/tmp/video_ai_ipc.sock");  // 启动IPC服务器
    void stopIPCServer();  // 停止IPC服务器

    // 发布设备状态
    void publishStatus();  // 通过MQTT发布设备状态

    // 发布事件
    // @param event 事件JSON数据
    void publishEvent(const nlohmann::json& event);  // 通过MQTT发布事件

    // 设置重启服务回调
    // @param callback 重启服务回调函数
    void setRestartServiceCallback(std::function<void()> callback);  // 设置服务重启回调

    // 设置重启设备回调
    // @param callback 重启设备回调函数
    void setRebootCallback(std::function<void()> callback);  // 设置设备重启回调

    // 获取统计信息
    struct Stats {  // 远程管理统计
        uint64_t ota_commands_received = 0;  // 接收的OTA命令总数
        uint64_t ota_commands_success = 0;  // 成功的OTA命令数
        uint64_t ota_commands_failed = 0;  // 失败的OTA命令数
        uint64_t diagnostics_generated = 0;  // 生成的诊断包数量
        bool mqtt_connected = false;  // MQTT连接状态
        bool ipc_server_running = false;  // IPC服务器运行状态
        uint64_t ipc_requests_total = 0;  // IPC请求总数
    };
    Stats getStats() const;  // 获取统计信息

private:
    // 创建目录结构
    // @return true: 创建成功; false: 创建失败
    bool createDirectories();  // 创建远程管理所需目录

    // 初始化目录路径
    void initializePaths();  // 初始化Paths常量

private:
    std::unique_ptr<ConfigManager> config_mgr_;  // 配置管理器
    std::unique_ptr<ModelManager> model_mgr_;  // 模型管理器
    std::unique_ptr<LabelManager> label_mgr_;  // 标签管理器
    std::unique_ptr<CommandHandler> cmd_handler_;  // 命令处理器
    std::unique_ptr<MQTTCommandListener> mqtt_listener_;  // MQTT监听器
    std::unique_ptr<DiagnosticsCollector> diagnostics_;  // 诊断收集器
    std::unique_ptr<RemoteIPCServer> ipc_server_;  // IPC服务器

    std::string device_id_;  // 设备ID
    std::string app_version_;  // 应用版本
    std::string fw_version_;  // 固件版本
    CommandVerifier::Config command_verifier_config_;  // 命令验签配置

    std::atomic<bool> running_{false};  // 运行状态标志
    std::atomic<bool> initialized_{false};  // 初始化状态标志

    // 统计
    std::atomic<uint64_t> ota_commands_received_{0};  // OTA命令计数
    std::atomic<uint64_t> ota_commands_success_{0};  // 成功计数
    std::atomic<uint64_t> ota_commands_failed_{0};  // 失败计数
    std::atomic<uint64_t> diagnostics_generated_{0};  // 诊断包计数

    // OPS-003 Generation 跟踪
    struct GenerationInfo {  // 代次信息
        uint64_t active_generation = 1;  // 当前代次号
        std::string active_version = "1.0.0";  // 当前版本
        std::string active_path;  // 当前模型路径
        int64_t last_switched_at = 0;  // 最后切换时间
        std::string last_switch_id;  // 最后切换ID
    };
    mutable std::mutex generation_mutex_;  // 保护代次映射的互斥锁
    std::map<std::string, GenerationInfo> generation_map_;  // 模型代次映射

    struct SwitchRecord {  // 切换记录
        std::string switch_id;  // 切换ID
        std::string model_name;  // 模型名称
        uint64_t generation = 0;  // 代次号
        std::string old_path;  // 旧路径
        std::string new_path;  // 新路径
        bool success = false;  // 是否成功
        std::string message;  // 结果消息
        int64_t timestamp = 0;  // 时间戳
    };
    std::vector<SwitchRecord> switch_history_;  // 切换历史记录
};

} // namespace remote  // 结束远程管理命名空间
