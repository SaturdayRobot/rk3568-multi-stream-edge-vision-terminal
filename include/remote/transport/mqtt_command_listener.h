/**
 * @file mqtt_command_listener.h
 * @brief MQTT 命令通道
 *
 * 功能：
 *   - 订阅云端命令主题
 *   - 接收并解析命令消息
 *   - 分发给 CommandHandler 处理
 *   - 上报命令执行结果
 *   - 定期上报设备状态
 */

#pragma once

#include "remote/command/command_handler.h"  // 命令处理器
#include <string>  // 标准字符串
#include <atomic>  // 原子变量
#include <thread>  // 线程
#include <mutex>  // 互斥锁
#include <condition_variable>  // 条件变量
#include <functional>  // std::function

#ifdef HAVE_MOSQUITTO  // 如果编译时包含Mosquitto库
#include <mosquitto.h>  // Mosquitto MQTT客户端库
#endif

namespace remote {  // 远程管理模块命名空间

// ============================================================================
// MQTTCommandListener: MQTT 命令通道
//
// 功能：
//   - 订阅云端命令主题
//   - 接收并解析命令消息
//   - 分发给 CommandHandler 处理
//   - 上报命令执行结果
//   - 定期上报设备状态
// ============================================================================
class MQTTCommandListener {
public:
    // MQTT 配置
    struct Config {  // MQTT连接和订阅配置参数
        bool enable = false;  // 是否启用MQTT功能
        std::string host = "127.0.0.1";  // MQTT Broker地址
        int port = 1883;  // MQTT Broker端口
        std::string username;  // 用户名（可选）
        std::string password;  // 密码（可选）
        std::string client_id = "rk3568_remote";  // MQTT客户端ID
        int keepalive = 60;  // 心跳间隔（秒）
        int qos = 1;  // 默认服务质量等级（0=最多一次，1=至少一次，2=恰好一次）
        bool tls_enable = false;  // 是否启用TLS加密
        std::string ca_file;  // CA证书文件路径
        std::string cert_file;  // 客户端证书文件路径
        std::string key_file;  // 客户端私钥文件路径
        bool tls_insecure = false;  // 是否跳过证书验证（生产环境应禁用）
        bool allow_anonymous = false;  // 是否允许匿名连接（生产环境应禁用）

        // Topic 配置
        std::string device_id;  // 设备ID，用于拼接Topic路径
        std::string command_topic;      // 接收命令：从云端订阅此主题接收命令
        std::string config_topic;       // 接收配置：从云端订阅此主题接收配置更新
        std::string status_topic;       // 上报状态：定期发布设备状态到云端
        std::string result_topic;       // 上报结果：发布命令执行结果
        std::string telemetry_topic;    // 上报遥测：发布运行时遥测数据

        // 状态上报间隔
        int status_report_interval_sec = 30;  // 状态上报间隔（秒）
        int telemetry_report_interval_sec = 60;  // 遥测上报间隔（秒）
    };

    // 构造/析构
    MQTTCommandListener(  // 构造函数
        const Config& config,  // MQTT配置参数
        CommandHandler* cmd_handler  // 命令处理器指针
    );
    ~MQTTCommandListener();  // 析构函数，停止所有线程

    // 启动监听
    bool start();  // 启动MQTT连接和消息监听线程

    // 停止监听
    void stop();  // 断开MQTT连接并停止所有线程

    // 检查是否连接
    bool isConnected() const;  // 返回MQTT连接状态

    // 发布状态
    bool publishStatus(const nlohmann::json& status);  // 发布设备状态到status_topic

    // 发布遥测数据
    bool publishTelemetry(const nlohmann::json& telemetry);  // 发布遥测数据到telemetry_topic

    // 发布事件
    bool publishEvent(const nlohmann::json& event);  // 发布事件到events_topic

    // 发布 OTA 结果
    bool publishOTAResult(const std::string& cmd_id, bool success, const std::string& message);  // 发布OTA操作结果

    // 发布到指定 Topic，用于命令进度/结果等精确路由
    bool publishRaw(const std::string& topic, const std::string& payload, int qos, bool retain);  // 通用发布接口

    // 获取统计信息
    struct Stats {  // MQTT通信统计
        uint64_t messages_received = 0;  // 接收的消息总数
        uint64_t messages_sent = 0;  // 发送的消息总数
        uint64_t commands_processed = 0;  // 处理的命令总数
        uint64_t commands_failed = 0;  // 处理失败的命令数
        uint64_t reconnect_count = 0;  // 重连次数
        int64_t last_message_time = 0;  // 最后一次消息时间戳
    };
    Stats getStats() const;  // 获取通信统计

    // 获取配置
    const Config& getConfig() const { return config_; }  // 返回当前MQTT配置

    // Mosquitto C 回调入口。回调函数在本类外部定义，因此必须是公开接口
    void handleConnectEvent(int rc);  // 连接成功/失败回调
    void handleDisconnectEvent(int rc);  // 断开连接回调
    void handleMessage(const std::string& topic, const std::string& payload);  // 消息接收回调

private:
    // MQTT 事件循环
    void mqttLoop();  // MQTT主循环，处理连接和消息收发

    // 处理命令消息
    void handleCommandMessage(const std::string& payload);  // 解析并分发命令消息

    // 处理配置消息
    void handleConfigMessage(const std::string& payload);  // 解析并处理配置消息

    // 状态上报循环
    void statusReportLoop();  // 定期状态上报线程

    // 设置订阅
    void setupSubscriptions();  // 订阅command和config主题

    // 连接MQTT Broker
    bool connectBroker();  // 建立MQTT连接

    // 断开MQTT连接
    void disconnectBroker();  // 断开MQTT连接并清理资源

    // 生成Topic路径
    std::string makeTopicPath(const std::string& suffix) const;  // 拼接完整Topic路径

    // 发布到指定主题（内部实现）
    bool publishToTopic(const std::string& topic, const std::string& payload, int qos, bool retain);  // MQTT发布实现

private:
    Config config_;  // MQTT配置
    CommandHandler* cmd_handler_;  // 命令处理器指针（不拥有）

    std::atomic<bool> running_{false};  // 运行状态标志
    std::atomic<bool> connected_{false};  // 连接状态标志
    std::thread worker_thread_;  // MQTT主循环线程
    std::thread status_thread_;  // 状态上报线程

    std::mutex mqtt_mutex_;  // 保护MQTT操作的互斥锁
    std::condition_variable mqtt_cv_;  // MQTT条件变量，用于线程同步

#ifdef HAVE_MOSQUITTO
    void* client_ = nullptr;  // Mosquitto客户端句柄
    bool loop_started_ = false;  // 循环是否已启动
#endif

    // 统计
    std::atomic<uint64_t> messages_received_{0};  // 接收消息计数
    std::atomic<uint64_t> messages_sent_{0};  // 发送消息计数
    std::atomic<uint64_t> commands_processed_{0};  // 处理命令计数
    std::atomic<uint64_t> commands_failed_{0};  // 失败命令计数
    std::atomic<uint64_t> reconnect_count_{0};  // 重连次数计数
    std::atomic<int64_t> last_message_time_{0};  // 最后消息时间

    std::mutex stats_mutex_;  // 保护统计数据的互斥锁
};

// ============================================================================
// MQTT 命令通道配置加载 (从 sensors.ini)
// ============================================================================
inline bool loadMQTTCommandConfig(const std::string& ini_path, MQTTCommandListener::Config& out) {
    // TODO: 实现从 INI 文件加载配置
    // 参考 mqtt_uploader.cpp 的 loadFromIni
    return false;  // 占位实现，待完善
}

} // namespace remote  // 结束远程管理命名空间
