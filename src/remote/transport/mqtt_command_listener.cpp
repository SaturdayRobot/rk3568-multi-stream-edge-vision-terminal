#include "remote/transport/mqtt_command_listener.h"
#include "remote/command/command_handler.h"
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
// MQTT 回调函数（静态 C 风格回调，需要将 userdata 转换为类指针）

// 连接成功回调：Mosquitto 库在连接建立后调用此函数
void onConnect(struct mosquitto*, void* userdata, int rc) {
    auto* listener = static_cast<remote::MQTTCommandListener*>(userdata);  // 提取类指针
    if (listener) {
        listener->handleConnectEvent(rc);  // 转发给成员函数处理
    }
}

// 断开连接回调：Mosquitto 库在连接断开后调用此函数
void onDisconnect(struct mosquitto*, void* userdata, int rc) {
    auto* listener = static_cast<remote::MQTTCommandListener*>(userdata);
    if (listener) {
        listener->handleDisconnectEvent(rc);  // 转发给成员函数处理
    }
}

// 消息到达回调：Mosquitto 库在收到消息时调用此函数
void onMessage(struct mosquitto*, void* userdata, const struct mosquitto_message* message) {
    if (!userdata || !message || !message->payload) return;  // 空指针检查，防止崩溃

    auto* listener = static_cast<remote::MQTTCommandListener*>(userdata);
    std::string topic(message->topic ? message->topic : "");  // 安全提取主题
    std::string payload(static_cast<char*>(message->payload), message->payloadlen);  // 构造字符串

    listener->handleMessage(topic, payload);  // 转发给成员函数处理
}
#endif

} // namespace

namespace remote {

// ============================================================================
// 构造函数
// ============================================================================
MQTTCommandListener::MQTTCommandListener(
    const Config& config,
    CommandHandler* cmd_handler)  // 接收命令处理器指针，用于处理收到的命令
    : config_(config)  // 初始化配置成员
    , cmd_handler_(cmd_handler) {  // 初始化命令处理器成员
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
    if (running_.load()) {  // 检查是否已启动，防止重复启动
        return true;
    }

    if (!config_.enable) {  // 检查配置中是否启用 MQTT
        std::cout << "MQTTCommandListener: disabled in config" << std::endl;
        return true;  // 返回 true 表示正常（只是被禁用）
    }

#ifdef HAVE_MOSQUITTO
    mosquitto_lib_init();  // 初始化 mosquitto 库（必须先调用）

    // 创建 MQTT 客户端实例，clean_session=true 表示非持久会话，this 作为 userdata 传递给回调
    client_ = mosquitto_new(config_.client_id.c_str(), true, this);
    if (!client_) {
        std::cerr << "MQTTCommandListener: failed to create client" << std::endl;
        return false;
    }

    // 设置连接/断开/消息回调函数
    auto* client = static_cast<mosquitto*>(client_);
    mosquitto_connect_callback_set(client, ::onConnect);       // 连接成功回调
    mosquitto_disconnect_callback_set(client, ::onDisconnect);  // 断开连接回调
    mosquitto_message_callback_set(client, ::onMessage);        // 消息到达回调

    // 设置遗嘱消息（Will）：设备异常断开时自动发布，用于云端检测设备离线
    std::string will_topic = makeTopicPath("status");
    std::string will_payload = "{\"device_id\":\"" + config_.device_id + "\",\"online\":false}";
    mosquitto_will_set(client, will_topic.c_str(),
                       static_cast<int>(will_payload.size()), will_payload.c_str(), 1, true);  // QoS=1, retain=true

    running_.store(true);  // 标记为运行状态，必须在启动线程前设置

    // 启动 MQTT 循环线程：处理网络 I/O、消息收发、重连等
    worker_thread_ = std::thread([this]() { mqttLoop(); });

    // 启动状态上报线程：定期向云端报告设备状态
    status_thread_ = std::thread([this]() { statusReportLoop(); });

    return true;
#else
    std::cerr << "MQTTCommandListener: mosquitto not available" << std::endl;
    return false;  // 编译时没有 mosquitto 库
#endif
}

// ============================================================================
// 停止
// ============================================================================
void MQTTCommandListener::stop() {
    if (!running_.load()) {  // 检查是否已在停止状态
        return;
    }

    running_.store(false);  // 标记为停止状态，通知所有循环退出
    mqtt_cv_.notify_all();  // 唤醒所有等待中的条件变量，防止线程卡住

    if (worker_thread_.joinable()) {  // 等待 MQTT 循环线程结束
        worker_thread_.join();
    }
    if (status_thread_.joinable()) {  // 等待状态上报线程结束
        status_thread_.join();
    }

#ifdef HAVE_MOSQUITTO
    disconnectBroker();  // 断开 MQTT 连接并清理资源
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

bool MQTTCommandListener::publishRaw(const std::string& topic, const std::string& payload, int qos, bool retain) {
    return publishToTopic(topic, payload, qos, retain);
}

// ============================================================================
// 获取统计
// ============================================================================
// 获取统计信息（线程安全，需要加锁保护）
MQTTCommandListener::Stats MQTTCommandListener::getStats() const {
    std::lock_guard<std::mutex> lock(stats_mutex_);  // 加锁保护统计数据的一致性
    Stats stats;
    stats.messages_received = messages_received_.load();   // 已接收消息数
    stats.messages_sent = messages_sent_.load();         // 已发送消息数
    stats.commands_processed = commands_processed_.load(); // 已处理命令数
    stats.commands_failed = commands_failed_.load();     // 失败命令数
    stats.reconnect_count = reconnect_count_.load();      // 重连次数
    stats.last_message_time = last_message_time_.load();  // 最后消息时间戳
    return stats;
}

// ============================================================================
// MQTT 循环
// ============================================================================
// MQTT 循环：处理网络 I/O、消息收发、自动重连（运行在独立线程）
void MQTTCommandListener::mqttLoop() {
#ifdef HAVE_MOSQUITTO
    while (running_.load()) {  // 主循环：running_ 为 false 时退出
        if (!connected_.load()) {  // 未连接时尝试重连
            reconnect_count_.fetch_add(1, std::memory_order_relaxed);  // 记录重连次数
            if (!connectBroker()) {
                // 连接失败，等待 5 秒后重试（避免疯狂重连消耗资源）
                std::unique_lock<std::mutex> lk(mqtt_mutex_);
                mqtt_cv_.wait_for(lk, std::chrono::seconds(5), [this]() {
                    return !running_.load();  // 等待时被通知或超时则返回
                });
                continue;
            }
        }

        // 已连接时调用 mosquitto_loop 处理网络 I/O（100ms 超时）
        if (loop_started_) {
            auto* client = static_cast<mosquitto*>(client_);
            int rc = mosquitto_loop(100, 1);  // timeout=100ms, max_packets=1
            if (rc != MOSQ_ERR_SUCCESS) {
                std::cerr << "MQTTCommandListener: loop error: " << rc << std::endl;
                connected_.store(false);  // 循环错误表示连接已断开，标记状态
            }
        }
    }
#endif
}

// ============================================================================
// 处理消息
// ============================================================================
// 消息分发：根据主题将消息路由到对应的处理器
void MQTTCommandListener::handleMessage(const std::string& topic, const std::string& payload) {
    messages_received_.fetch_add(1, std::memory_order_relaxed);  // 递增接收消息计数
    last_message_time_.store(  // 记录最后消息时间（用于健康检查）
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count(),
        std::memory_order_relaxed
    );

    // 生成预期的命令和配置主题路径
    std::string expected_command = makeTopicPath("command");  // "devices/{device_id}/command"
    std::string expected_config = makeTopicPath("config");     // "devices/{device_id}/config"

    // 根据主题类型分发到不同处理器
    if (topic == expected_command) {
        handleCommandMessage(payload);  // 处理命令消息
    } else if (topic == expected_config) {
        handleConfigMessage(payload);   // 处理配置消息
    }
}

// ============================================================================
// 处理命令消息
// ============================================================================
// 处理云端下发的命令消息
void MQTTCommandListener::handleCommandMessage(const std::string& payload) {
    if (!cmd_handler_) return;  // 检查命令处理器是否注册

    try {
        // 调用命令处理器执行命令，通过回调发送响应到 "command/response" 主题
        cmd_handler_->handleCommand(payload, [this](const nlohmann::json& response) {
            std::string topic = makeTopicPath("command/response");  // 响应主题
            publishToTopic(topic, response.dump(), config_.qos, false);  // 发送响应
        });
        commands_processed_.fetch_add(1, std::memory_order_relaxed);  // 成功计数
    } catch (const std::exception& e) {
        std::cerr << "MQTTCommandListener: command parse error: " << e.what() << std::endl;
        commands_failed_.fetch_add(1, std::memory_order_relaxed);  // 失败计数
    }
}

// ============================================================================
// 处理配置消息
// ============================================================================
// 处理云端下发的配置消息（需要 cmd_type 字段验证）
void MQTTCommandListener::handleConfigMessage(const std::string& payload) {
    if (!cmd_handler_) return;  // 检查命令处理器是否注册

    try {
        auto json = nlohmann::json::parse(payload);  // 解析 JSON 配置
        if (json.contains("cmd_type")) {  // 检查是否有 cmd_type 字段（安全验证）
            // 通过回调发送响应
            cmd_handler_->handleCommand(payload, [this](const nlohmann::json& response) {
                std::string topic = makeTopicPath("command/response");
                publishToTopic(topic, response.dump(), config_.qos, false);
            });
            commands_processed_.fetch_add(1, std::memory_order_relaxed);  // 成功计数
        } else {
            // 没有 cmd_type 的遗留配置消息被拒绝（安全策略）
            std::cerr << "MQTTCommandListener: unsigned legacy config message rejected" << std::endl;
            commands_failed_.fetch_add(1, std::memory_order_relaxed);  // 失败计数
        }
    } catch (const std::exception& e) {
        std::cerr << "MQTTCommandListener: config parse error: " << e.what() << std::endl;
        commands_failed_.fetch_add(1, std::memory_order_relaxed);  // 失败计数
    }
}

// ============================================================================
// 状态上报循环
// ============================================================================
// 状态上报循环：定期向云端报告设备状态（运行在独立线程）
void MQTTCommandListener::statusReportLoop() {
    while (running_.load()) {
        // 等待上报间隔时间（使用条件变量等待，可被 stop() 唤醒）
        std::unique_lock<std::mutex> lk(mqtt_mutex_);
        mqtt_cv_.wait_for(lk, std::chrono::seconds(config_.status_report_interval_sec), [this]() {
            return !running_.load();  // 等待时被通知或超时则返回
        });

        if (!running_.load()) break;  // 收到停止信号，退出循环

        // 上报设备状态（需要连接正常且命令处理器已注册）
        if (cmd_handler_ && connected_.load()) {
            auto status = cmd_handler_->getDeviceStatus();  // 获取设备状态
            publishStatus(status);  // 发布到 MQTT
        }
    }
}

// ============================================================================
// 设置订阅
// ============================================================================
// 设置订阅：订阅命令和配置主题（在连接成功后调用）
void MQTTCommandListener::setupSubscriptions() {
#ifdef HAVE_MOSQUITTO
    if (!client_) return;  // 检查客户端是否有效

    auto* mosq = static_cast<mosquitto*>(client_);

    // 订阅命令主题 "devices/{device_id}/command"
    std::string command_topic = makeTopicPath("command");
    int rc = mosquitto_subscribe(mosq, nullptr, command_topic.c_str(), config_.qos);  // nullptr 表示自动生成消息 ID
    if (rc != MOSQ_ERR_SUCCESS) {
        std::cerr << "MQTTCommandListener: failed to subscribe to " << command_topic << std::endl;
    } else {
        std::cout << "MQTTCommandListener: subscribed to " << command_topic << std::endl;
    }

    // 订阅配置主题 "devices/{device_id}/config"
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
// 连接 MQTT Broker：配置 TLS、认证信息并建立连接
bool MQTTCommandListener::connectBroker() {
#ifdef HAVE_MOSQUITTO
    if (!client_) return false;  // 客户端未初始化

    auto* mosq = static_cast<mosquitto*>(client_);

    // TLS 配置：加载 CA 证书、客户端证书和私钥（可选）
    if (config_.tls_enable) {
        mosquitto_tls_set(mosq,
            config_.ca_file.empty() ? nullptr : config_.ca_file.c_str(),  // CA 证书
            nullptr,  // CA 证书路径（已废弃）
            config_.cert_file.empty() ? nullptr : config_.cert_file.c_str(),  // 客户端证书
            config_.key_file.empty() ? nullptr : config_.key_file.c_str(),  // 私钥
            nullptr);  // 密码回调
        mosquitto_tls_insecure_set(mosq, config_.tls_insecure);  // 是否跳过证书验证
    }

    // 用户名/密码认证（可选）
    if (!config_.username.empty()) {
        mosquitto_username_pw_set(mosq, config_.username.c_str(),
            config_.password.empty() ? nullptr : config_.password.c_str());
    }

    // 设置自动重连：初始延迟 1 秒，最大延迟 30 秒，指数退避启用
    mosquitto_reconnect_delay_set(mosq, 1, 30, true);

    // 连接到 MQTT Broker
    int rc = mosquitto_connect(mosq, config_.host.c_str(), config_.port, config_.keepalive);
    if (rc != MOSQ_ERR_SUCCESS) {
        std::cerr << "MQTTCommandListener: connect failed: " << rc << std::endl;
        return false;
    }

    // 启动后台线程处理网络 I/O（只需启动一次）
    if (!loop_started_) {
        rc = mosquitto_loop_start(mosq);
        if (rc != MOSQ_ERR_SUCCESS) {
            std::cerr << "MQTTCommandListener: failed to start loop: " << rc << std::endl;
            mosquitto_disconnect(mosq);  // 连接失败，清理连接
            return false;
        }
        loop_started_ = true;  // 标记循环已启动
    }

    return true;
#else
    return false;  // 无 mosquitto 库支持
#endif
}

// ============================================================================
// 断开连接
// ============================================================================
// 断开 MQTT Broker：停止循环、断开连接并销毁客户端
void MQTTCommandListener::disconnectBroker() {
#ifdef HAVE_MOSQUITTO
    connected_.store(false);  // 标记为断开状态

    if (client_) {
        auto* mosq = static_cast<mosquitto*>(client_);

        if (loop_started_) {
            mosquitto_loop_stop(mosq, true);  // 停止后台网络线程（true=阻塞等待线程结束）
            loop_started_ = false;
        }

        mosquitto_disconnect(mosq);  // 主动断开连接
        mosquitto_destroy(mosq);     // 销毁客户端实例，释放资源
        client_ = nullptr;  // 清空指针
    }

    mosquitto_lib_cleanup();  // 清理 mosquitto 库
#endif
}

// ============================================================================
// 发布到主题
// ============================================================================
// 发布消息到指定 MQTT 主题
bool MQTTCommandListener::publishToTopic(const std::string& topic, const std::string& payload, int qos, bool retain) {
#ifdef HAVE_MOSQUITTO
    if (!client_ || !connected_.load()) {  // 检查客户端有效性和连接状态
        return false;
    }

    // 调用 mosquitto_publish 发布消息
    int rc = mosquitto_publish(
        static_cast<mosquitto*>(client_),
        nullptr,  // nullptr 表示自动生成消息 ID
        topic.c_str(),  // 主题名称
        static_cast<int>(payload.size()),  // 消息大小
        payload.c_str(),  // 消息内容
        qos,  // 服务质量等级 (0, 1, 2)
        retain  // 是否保留消息
    );

    if (rc == MOSQ_ERR_SUCCESS) {
        messages_sent_.fetch_add(1, std::memory_order_relaxed);  // 成功计数
        return true;
    }

    return false;  // 发布失败
#else
    return false;
#endif
}

// ============================================================================
// 生成 Topic 路径
// ============================================================================
// 生成 MQTT Topic 路径：格式为 "devices/{device_id}/{suffix}"
std::string MQTTCommandListener::makeTopicPath(const std::string& suffix) const {
    if (config_.device_id.empty()) {
        return "devices/unknown/" + suffix;  // 设备 ID 为空时使用 unknown
    }
    return "devices/" + config_.device_id + "/" + suffix;  // 完整路径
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
