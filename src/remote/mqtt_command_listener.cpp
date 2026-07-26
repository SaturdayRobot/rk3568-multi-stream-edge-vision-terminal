#include "remote/mqtt_command_listener.h"
#include "remote/command_handler.h"
#include "remote/paths.h"

#include <iostream>
#include <chrono>
#include <thread>
#include <mutex>
#include <condition_variable>

#ifdef HAVE_MOSQUITTO
#include <mosquitto.h>
#endif

namespace {

#ifdef HAVE_MOSQUITTO
// MQTT 回调函数
void onConnect(struct mosquitto*, void* userdata, int rc) {
    auto* listener = static_cast<remote::MQTTCommandListener*>(userdata);
    if (listener) {
        listener->handleConnectEvent(rc);
    }
}

void onDisconnect(struct mosquitto*, void* userdata, int rc) {
    auto* listener = static_cast<remote::MQTTCommandListener*>(userdata);
    if (listener) {
        listener->handleDisconnectEvent(rc);
    }
}

void onMessage(struct mosquitto*, void* userdata, const struct mosquitto_message* message) {
    if (!userdata || !message || !message->payload) return;

    auto* listener = static_cast<remote::MQTTCommandListener*>(userdata);
    std::string topic(message->topic ? message->topic : "");
    std::string payload(static_cast<char*>(message->payload), message->payloadlen);

    listener->handleMessage(topic, payload);
}
#endif

} // namespace

namespace remote {

// ============================================================================
// 构造函数
// ============================================================================
MQTTCommandListener::MQTTCommandListener(
    const Config& config,
    CommandHandler* cmd_handler)
    : config_(config)
    , cmd_handler_(cmd_handler) {
}

// ============================================================================
// 析构函数
// ============================================================================
MQTTCommandListener::~MQTTCommandListener() {
    stop();
}

// ============================================================================
// 启动
// ============================================================================
bool MQTTCommandListener::start() {
    if (running_.load()) {
        return true;
    }

    if (!config_.enable) {
        std::cout << "MQTTCommandListener: disabled in config" << std::endl;
        return true;
    }

#ifdef HAVE_MOSQUITTO
    // 初始化 mosquitto
    mosquitto_lib_init();

    client_ = mosquitto_new(config_.client_id.c_str(), true, this);
    if (!client_) {
        std::cerr << "MQTTCommandListener: failed to create client" << std::endl;
        return false;
    }

    // 设置回调
    auto* client = static_cast<mosquitto*>(client_);
    mosquitto_connect_callback_set(client, ::onConnect);
    mosquitto_disconnect_callback_set(client, ::onDisconnect);
    mosquitto_message_callback_set(client, ::onMessage);

    // 设置遗嘱消息
    std::string will_topic = makeTopicPath("status");
    std::string will_payload = "{\"device_id\":\"" + config_.device_id + "\",\"online\":false}";
    mosquitto_will_set(client, will_topic.c_str(),
                       static_cast<int>(will_payload.size()), will_payload.c_str(), 1, true);

    running_ = true;

    // 启动 MQTT 循环线程
    worker_thread_ = std::thread([this]() { mqttLoop(); });

    // 启动状态上报线程
    status_thread_ = std::thread([this]() { statusReportLoop(); });

    return true;
#else
    std::cerr << "MQTTCommandListener: mosquitto not available" << std::endl;
    return false;
#endif
}

// ============================================================================
// 停止
// ============================================================================
void MQTTCommandListener::stop() {
    if (!running_.load()) {
        return;
    }

    running_ = false;
    mqtt_cv_.notify_all();

    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    if (status_thread_.joinable()) {
        status_thread_.join();
    }

#ifdef HAVE_MOSQUITTO
    disconnectBroker();
#endif
}

// ============================================================================
// 检查连接状态
// ============================================================================
bool MQTTCommandListener::isConnected() const {
    return connected_.load();
}

// ============================================================================
// 发布状态
// ============================================================================
bool MQTTCommandListener::publishStatus(const nlohmann::json& status) {
    std::string topic = makeTopicPath("status");
    std::string payload = status.dump();
    return publishToTopic(topic, payload, config_.qos, true);
}

// ============================================================================
// 发布遥测
// ============================================================================
bool MQTTCommandListener::publishTelemetry(const nlohmann::json& telemetry) {
    std::string topic = makeTopicPath("telemetry");
    std::string payload = telemetry.dump();
    return publishToTopic(topic, payload, config_.qos, false);
}

// ============================================================================
// 发布事件
// ============================================================================
bool MQTTCommandListener::publishEvent(const nlohmann::json& event) {
    std::string topic = makeTopicPath("events");
    std::string payload = event.dump();
    return publishToTopic(topic, payload, config_.qos, false);
}

// ============================================================================
// 发布 OTA 结果
// ============================================================================
bool MQTTCommandListener::publishOTAResult(const std::string& cmd_id, bool success, const std::string& message) {
    nlohmann::json result;
    result["cmd_id"] = cmd_id;
    result["success"] = success;
    result["message"] = message;
    result["timestamp"] = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    std::string topic = makeTopicPath("ota/result/" + cmd_id);
    return publishToTopic(topic, result.dump(), config_.qos, false);
}

// ============================================================================
// 获取统计
// ============================================================================
MQTTCommandListener::Stats MQTTCommandListener::getStats() const {
    std::lock_guard<std::mutex> lock(stats_mutex_);
    Stats stats;
    stats.messages_received = messages_received_.load();
    stats.messages_sent = messages_sent_.load();
    stats.commands_processed = commands_processed_.load();
    stats.commands_failed = commands_failed_.load();
    stats.reconnect_count = reconnect_count_.load();
    stats.last_message_time = last_message_time_.load();
    return stats;
}

// ============================================================================
// MQTT 循环
// ============================================================================
void MQTTCommandListener::mqttLoop() {
#ifdef HAVE_MOSQUITTO
    while (running_.load()) {
        if (!connected_.load()) {
            reconnect_count_.fetch_add(1, std::memory_order_relaxed);
            if (!connectBroker()) {
                // 连接失败，等待后重试
                std::unique_lock<std::mutex> lk(mqtt_mutex_);
                mqtt_cv_.wait_for(lk, std::chrono::seconds(5), [this]() {
                    return !running_.load();
                });
                continue;
            }
        }

        // 保持连接
        if (loop_started_) {
            auto* client = static_cast<mosquitto*>(client_);
            int rc = mosquitto_loop(100, 1);
            if (rc != MOSQ_ERR_SUCCESS) {
                std::cerr << "MQTTCommandListener: loop error: " << rc << std::endl;
                connected_.store(false);
            }
        }
    }
#endif
}

// ============================================================================
// 处理消息
// ============================================================================
void MQTTCommandListener::handleMessage(const std::string& topic, const std::string& payload) {
    messages_received_.fetch_add(1, std::memory_order_relaxed);
    last_message_time_.store(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count(),
        std::memory_order_relaxed
    );

    // 判断消息类型
    std::string expected_command = makeTopicPath("command");
    std::string expected_config = makeTopicPath("config");

    if (topic == expected_command) {
        handleCommandMessage(payload);
    } else if (topic == expected_config) {
        handleConfigMessage(payload);
    } else if (topic.find("command") != std::string::npos) {
        handleCommandMessage(payload);
    } else if (topic.find("config") != std::string::npos) {
        handleConfigMessage(payload);
    }
}

// ============================================================================
// 处理命令消息
// ============================================================================
void MQTTCommandListener::handleCommandMessage(const std::string& payload) {
    if (!cmd_handler_) return;

    try {
        cmd_handler_->handleCommand(payload, [this](const nlohmann::json& response) {
            // 发送响应
            std::string topic = makeTopicPath("command/response");
            publishToTopic(topic, response.dump(), config_.qos, false);
        });
        commands_processed_.fetch_add(1, std::memory_order_relaxed);
    } catch (const std::exception& e) {
        std::cerr << "MQTTCommandListener: command parse error: " << e.what() << std::endl;
        commands_failed_.fetch_add(1, std::memory_order_relaxed);
    }
}

// ============================================================================
// 处理配置消息
// ============================================================================
void MQTTCommandListener::handleConfigMessage(const std::string& payload) {
    if (!cmd_handler_) return;

    try {
        // 配置消息格式: {"type":"config_update","payload":{...}}
        auto json = nlohmann::json::parse(payload);
        if (json.contains("type") && json["type"] == "config_update") {
            nlohmann::json cmd;
            cmd["cmd_type"] = "config_update";
            cmd["cmd_id"] = json.value("cmd_id", "");
            if (cmd["cmd_id"].empty()) {
                cmd["cmd_id"] = "cfg_" + std::to_string(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count());
            }
            cmd["payload"] = json.value("payload", nlohmann::json::object());

            cmd_handler_->handleCommand(cmd.dump(), nullptr);
            commands_processed_.fetch_add(1, std::memory_order_relaxed);
        }
    } catch (const std::exception& e) {
        std::cerr << "MQTTCommandListener: config parse error: " << e.what() << std::endl;
        commands_failed_.fetch_add(1, std::memory_order_relaxed);
    }
}

// ============================================================================
// 状态上报循环
// ============================================================================
void MQTTCommandListener::statusReportLoop() {
    while (running_.load()) {
        // 等待上报间隔
        std::unique_lock<std::mutex> lk(mqtt_mutex_);
        mqtt_cv_.wait_for(lk, std::chrono::seconds(config_.status_report_interval_sec), [this]() {
            return !running_.load();
        });

        if (!running_.load()) break;

        // 上报状态
        if (cmd_handler_ && connected_.load()) {
            auto status = cmd_handler_->getDeviceStatus();
            publishStatus(status);
        }
    }
}

// ============================================================================
// 设置订阅
// ============================================================================
void MQTTCommandListener::setupSubscriptions() {
#ifdef HAVE_MOSQUITTO
    if (!client_) return;

    auto* mosq = static_cast<mosquitto*>(client_);

    // 订阅命令主题
    std::string command_topic = makeTopicPath("command");
    int rc = mosquitto_subscribe(mosq, nullptr, command_topic.c_str(), config_.qos);
    if (rc != MOSQ_ERR_SUCCESS) {
        std::cerr << "MQTTCommandListener: failed to subscribe to " << command_topic << std::endl;
    } else {
        std::cout << "MQTTCommandListener: subscribed to " << command_topic << std::endl;
    }

    // 订阅配置主题
    std::string config_topic = makeTopicPath("config");
    rc = mosquitto_subscribe(mosq, nullptr, config_topic.c_str(), config_.qos);
    if (rc != MOSQ_ERR_SUCCESS) {
        std::cerr << "MQTTCommandListener: failed to subscribe to " << config_topic << std::endl;
    } else {
        std::cout << "MQTTCommandListener: subscribed to " << config_topic << std::endl;
    }
#endif
}

// ============================================================================
// 连接 Broker
// ============================================================================
bool MQTTCommandListener::connectBroker() {
#ifdef HAVE_MOSQUITTO
    if (!client_) return false;

    auto* mosq = static_cast<mosquitto*>(client_);

    // TLS 配置
    if (config_.tls_enable) {
        mosquitto_tls_set(mosq,
            config_.ca_file.empty() ? nullptr : config_.ca_file.c_str(),
            nullptr,
            config_.cert_file.empty() ? nullptr : config_.cert_file.c_str(),
            config_.key_file.empty() ? nullptr : config_.key_file.c_str(),
            nullptr);
        mosquitto_tls_insecure_set(mosq, config_.tls_insecure);
    }

    // 用户名/密码
    if (!config_.username.empty()) {
        mosquitto_username_pw_set(mosq, config_.username.c_str(),
            config_.password.empty() ? nullptr : config_.password.c_str());
    }

    // 设置自动重连
    mosquitto_reconnect_delay_set(mosq, 1, 30, true);

    // 连接
    int rc = mosquitto_connect(mosq, config_.host.c_str(), config_.port, config_.keepalive);
    if (rc != MOSQ_ERR_SUCCESS) {
        std::cerr << "MQTTCommandListener: connect failed: " << rc << std::endl;
        return false;
    }

    // 启动循环
    if (!loop_started_) {
        rc = mosquitto_loop_start(mosq);
        if (rc != MOSQ_ERR_SUCCESS) {
            std::cerr << "MQTTCommandListener: failed to start loop: " << rc << std::endl;
            mosquitto_disconnect(mosq);
            return false;
        }
        loop_started_ = true;
    }

    return true;
#else
    return false;
#endif
}

// ============================================================================
// 断开连接
// ============================================================================
void MQTTCommandListener::disconnectBroker() {
#ifdef HAVE_MOSQUITTO
    connected_.store(false);

    if (client_) {
        auto* mosq = static_cast<mosquitto*>(client_);

        if (loop_started_) {
            mosquitto_loop_stop(mosq, true);
            loop_started_ = false;
        }

        mosquitto_disconnect(mosq);
        mosquitto_destroy(mosq);
        client_ = nullptr;
    }

    mosquitto_lib_cleanup();
#endif
}

// ============================================================================
// 发布到主题
// ============================================================================
bool MQTTCommandListener::publishToTopic(const std::string& topic, const std::string& payload, int qos, bool retain) {
#ifdef HAVE_MOSQUITTO
    if (!client_ || !connected_.load()) {
        return false;
    }

    int rc = mosquitto_publish(
        static_cast<mosquitto*>(client_),
        nullptr,
        topic.c_str(),
        static_cast<int>(payload.size()),
        payload.c_str(),
        qos,
        retain
    );

    if (rc == MOSQ_ERR_SUCCESS) {
        messages_sent_.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    return false;
#else
    return false;
#endif
}

// ============================================================================
// 生成 Topic 路径
// ============================================================================
std::string MQTTCommandListener::makeTopicPath(const std::string& suffix) const {
    if (config_.device_id.empty()) {
        return "devices/unknown/" + suffix;
    }
    return "devices/" + config_.device_id + "/" + suffix;
}

// ============================================================================
// 连接事件处理
// ============================================================================
void MQTTCommandListener::handleConnectEvent(int rc) {
#ifdef HAVE_MOSQUITTO
    bool ok = (rc == 0);
    connected_.store(ok);

    if (ok) {
        std::cout << "MQTTCommandListener: connected" << std::endl;
        setupSubscriptions();

        // 发布上线状态
        std::string status_topic = makeTopicPath("status");
        std::string payload = "{\"device_id\":\"" + config_.device_id + "\",\"online\":true}";
        publishToTopic(status_topic, payload, 1, true);
    } else {
        std::cerr << "MQTTCommandListener: connect failed with code " << rc << std::endl;
    }
#endif
}

// ============================================================================
// 断连事件处理
// ============================================================================
void MQTTCommandListener::handleDisconnectEvent(int) {
    connected_.store(false);
    std::cout << "MQTTCommandListener: disconnected" << std::endl;
}

} // namespace remote
