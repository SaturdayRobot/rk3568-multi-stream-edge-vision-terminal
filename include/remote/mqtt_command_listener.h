#pragma once

#include "command_handler.h"
#include <string>
#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <functional>

#ifdef HAVE_MOSQUITTO
#include <mosquitto.h>
#endif

namespace remote {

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
    struct Config {
        bool enable = false;
        std::string host = "127.0.0.1";
        int port = 1883;
        std::string username;
        std::string password;
        std::string client_id = "rk3568_remote";
        int keepalive = 60;
        int qos = 1;
        bool tls_enable = false;
        std::string ca_file;
        std::string cert_file;
        std::string key_file;
        bool tls_insecure = false;
        bool allow_anonymous = false;

        // Topic 配置
        std::string device_id;
        std::string command_topic;      // 接收命令
        std::string config_topic;       // 接收配置
        std::string status_topic;       // 上报状态
        std::string result_topic;       // 上报结果
        std::string telemetry_topic;    // 上报遥测

        // 状态上报间隔
        int status_report_interval_sec = 30;
        int telemetry_report_interval_sec = 60;
    };

    // 构造/析构
    MQTTCommandListener(
        const Config& config,
        CommandHandler* cmd_handler
    );
    ~MQTTCommandListener();

    // 启动监听
    bool start();

    // 停止监听
    void stop();

    // 检查是否连接
    bool isConnected() const;

    // 发布状态
    bool publishStatus(const nlohmann::json& status);

    // 发布遥测数据
    bool publishTelemetry(const nlohmann::json& telemetry);

    // 发布事件
    bool publishEvent(const nlohmann::json& event);

    // 发布 OTA 结果
    bool publishOTAResult(const std::string& cmd_id, bool success, const std::string& message);

    // 获取统计信息
    struct Stats {
        uint64_t messages_received = 0;
        uint64_t messages_sent = 0;
        uint64_t commands_processed = 0;
        uint64_t commands_failed = 0;
        uint64_t reconnect_count = 0;
        int64_t last_message_time = 0;
    };
    Stats getStats() const;

    // 获取配置
    const Config& getConfig() const { return config_; }

private:
    // MQTT 事件循环
    void mqttLoop();

    // 处理接收到的消息
    void handleMessage(const std::string& topic, const std::string& payload);

    // 处理命令消息
    void handleCommandMessage(const std::string& payload);

    // 处理配置消息
    void handleConfigMessage(const std::string& payload);

    // 状态上报循环
    void statusReportLoop();

    // 设置订阅
    void setupSubscriptions();

    // 连接MQTT Broker
    bool connectBroker();

    // 断开MQTT连接
    void disconnectBroker();

    // 生成Topic路径
    std::string makeTopicPath(const std::string& suffix) const;

private:
    Config config_;
    CommandHandler* cmd_handler_;

    std::atomic<bool> running_{false};
    std::atomic<bool> connected_{false};
    std::thread worker_thread_;
    std::thread status_thread_;

    std::mutex mqtt_mutex_;
    std::condition_variable mqtt_cv_;

#ifdef HAVE_MOSQUITTO
    void* client_ = nullptr;
    bool loop_started_ = false;
#endif

    // 统计
    std::atomic<uint64_t> messages_received_{0};
    std::atomic<uint64_t> messages_sent_{0};
    std::atomic<uint64_t> commands_processed_{0};
    std::atomic<uint64_t> commands_failed_{0};
    std::atomic<uint64_t> reconnect_count_{0};
    std::atomic<int64_t> last_message_time_{0};

    std::mutex stats_mutex_;
};

// ============================================================================
// MQTT 命令通道配置加载 (从 sensors.ini)
// ============================================================================
inline bool loadMQTTCommandConfig(const std::string& ini_path, MQTTCommandListener::Config& out) {
    // TODO: 实现从 INI 文件加载配置
    // 参考 mqtt_uploader.cpp 的 loadFromIni
    return false;
}

} // namespace remote
