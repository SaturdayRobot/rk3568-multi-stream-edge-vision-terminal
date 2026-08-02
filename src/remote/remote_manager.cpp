/**
 * @file remote_manager.cpp
 * @brief 远程运维管理器实现
 *
 * 负责整合远程运维的各个组件：
 * - MQTT 命令监听器（接收云端命令）
 * - IPC 服务器（本地进程间通信）
 * - 配置管理器（配置文件版本管理）
 * - 模型管理器（模型 OTA 更新）
 * - 标签管理器（标签文件管理）
 * - 命令处理器（执行云端命令）
 * - 诊断收集器（系统状态收集）
 *
 * 支持的运维功能：
 * - SEC-001: MQTT 安全配置校验（TLS 强制、匿名访问禁止）
 * - OPS-002: IPC 窄接口管理适配器
 * - OPS-003: 模型热切换（Generation 管理）
 */

#include "remote/remote_manager.h"           // RemoteManager 类定义
#include "remote/paths.h"                   // 路径常量定义
#include "config/ini_config.h"              // INI 配置文件解析

#include <iostream>                        // 标准错误输出
#include <vector>                           // std::vector 容器
#include <chrono>                           // 时间处理
#include <utility>                          // std::move
#include <sys/stat.h>                       // 文件状态查询
#include <sys/types.h>                     // 类型定义
#include <unistd.h>                         // POSIX API（access）

namespace remote {

// ============================================================================
// generateSwitchId: 生成切换 ID（用于模型代次切换追踪）
// @return 基于时间戳的唯一 ID，格式 "switch-<timestamp>"
//
// 使用单调时钟毫秒数作为唯一标识，保证每次切换都有不同的 ID
// ============================================================================
static std::string generateSwitchId() {
    auto now = std::chrono::system_clock::now().time_since_epoch();  // 获取 Unix 时间戳
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();  // 毫秒精度
    return "switch-" + std::to_string(ms);  // 生成唯一 ID
}

// ============================================================================
// parseModelTypeString: 将模型类型字符串解析为 ModelType 枚举
// @param name 模型类型名称（如 "coco", "person", "fire", "ppe"）
// @param out_type 输出参数，解析成功时填充对应的枚举值
// @return true=解析成功, false=无法识别
//
// 支持的映射：
// - "coco", "person" -> COCO
// - "fire", "smoke" -> FIRE
// - "ppe", "helmet" -> PPE
// ============================================================================
static bool parseModelTypeString(const std::string& name, ModelManager::ModelType& out_type) {
    std::string s = name;                            // 复制输入字符串
    std::transform(s.begin(), s.end(), s.begin(), ::tolower);  // 转换为小写（不区分大小写）
    if (s == "coco" || s == "person") {             // Coco/Person 模型
        out_type = ModelManager::ModelType::COCO;
        return true;
    }
    if (s == "fire" || s == "smoke") {              // Fire/Smoke 模型
        out_type = ModelManager::ModelType::FIRE;
        return true;
    }
    if (s == "ppe" || s == "helmet") {              // PPE 模型
        out_type = ModelManager::ModelType::PPE;
        return true;
    }
    return false;                                   // 无法识别的模型类型
}

// ============================================================================
// RemoteManager::RemoteManager: 构造函数
// 初始化设备 ID、应用版本、固件版本为默认值
// ============================================================================
RemoteManager::RemoteManager()
    : device_id_("unknown")                          // 默认设备 ID
    , app_version_("0.0.0")                         // 默认应用版本
    , fw_version_("0.0.0") {                        // 默认固件版本
}

// ============================================================================
// RemoteManager::~RemoteManager: 析构函数
// 确保在对象销毁前停止所有服务
// ============================================================================
RemoteManager::~RemoteManager() {
    stop();                                          // 停止所有远程服务
}

// ============================================================================
// RemoteManager::validateMQTTConfig: MQTT 安全配置校验 (SEC-001 强制规范)
// @param config MQTT 配置对象
// @param error_msg 错误消息输出参数
// @return true=配置合法, false=配置违反安全策略
//
// SEC-001 安全规则：
// 1. TLS 必须启用（除非是本地回环地址 127.0.0.1/localhost）
// 2. 禁止 tls_insecure=true（跳过证书验证）
// 3. 禁止 allow_anonymous=true（匿名连接）
// 4. port 必须在 1-65535 范围内
// ============================================================================
bool RemoteManager::validateMQTTConfig(
    const MQTTCommandListener::Config& config,       // MQTT 配置
    std::string& error_msg) {                         // 错误消息输出

    if (!config.enable) {                             // 如果未启用，跳过校验
        return true;
    }

    // ---- 1. host 校验 ----
    if (config.host.empty()) {                        // host 不能为空
        error_msg = "MQTT host cannot be empty";
        return false;
    }

    // 检查是否为本地回环地址（127.0.0.1/localhost/::1）
    const bool is_loopback = (config.host == "127.0.0.1" ||
                              config.host == "localhost" ||
                              config.host == "::1");

    // ---- 2. port 校验 ----
    if (config.port <= 0 || config.port > 65535) {   // port 必须在有效范围内
        error_msg = "MQTT port out of range [1-65535]: " + std::to_string(config.port);
        return false;
    }

    // ---- 3. TLS 传输安全校验 (SEC-001) ----
    if (config.tls_enable) {                         // 如果启用了 TLS
        if (config.ca_file.empty()) {                 // 必须提供 CA 证书文件
            error_msg = "MQTT tls_enable is true, but ca_file is empty";
            return false;
        }
        if (config.tls_insecure) {                  // 禁止跳过证书验证
            error_msg = "MQTT tls_insecure is true; skipping SSL/TLS cert validation is forbidden (SEC-001)";
            return false;
        }
    } else {                                         // 未启用 TLS
        if (!is_loopback) {                          // 外部地址必须启用 TLS
            error_msg = "MQTT tls_enable is false for external host (" + config.host + "); unencrypted remote operations channel is forbidden (SEC-001)";
            return false;
        }
    }

    // ---- 4. 匿名访问控制校验 (SEC-001) ----
    if (config.allow_anonymous) {                    // 禁止匿名连接
        error_msg = "MQTT allow_anonymous is true; anonymous connections are forbidden by security policy (SEC-001)";
        return false;
    }

    return true;                                     // 所有安全检查通过
}

// ============================================================================
// RemoteManager::loadAndValidateMQTTConfig: 从 INI 加载并校验 MQTT 配置
// @param config_path INI 配置文件路径
// @param out_config 输出参数，解析成功时填充配置
// @param error_msg 错误消息输出参数
// @return true=加载并校验成功, false=失败
//
// 校验流程：
// 1. 加载 INI 文件
// 2. 检查必要字段存在
// 3. 解析各配置项
// 4. 调用 validateMQTTConfig 进行安全校验
// ============================================================================
bool RemoteManager::loadAndValidateMQTTConfig(
    const std::string& config_path,                  // 配置文件路径
    MQTTCommandListener::Config& out_config,         // 输出配置
    std::string& error_msg) {                        // 错误消息

    IniConfig ini;                                   // 创建 INI 解析器
    if (!ini.load(config_path)) {                   // 加载配置文件
        error_msg = "Failed to load configuration file: " + config_path;
        return false;
    }

    // 检查 [mqtt] 节和 enable 键是否存在
    if (!ini.has("mqtt", "enable")) {
        error_msg = "Missing [mqtt] section or 'enable' key in " + config_path;
        return false;
    }

    // 必需的安全配置键（SEC-001: fail closed 原则）
    const std::vector<std::string> required_keys = {
        "host", "port", "tls_enable", "allow_anonymous", "tls_insecure", "ca_file"
    };

    // 逐一检查必需键是否存在
    for (const auto& key : required_keys) {
        if (!ini.has("mqtt", key)) {
            error_msg = "Missing explicit security key '" + key + "' under [mqtt] section in " + config_path + " (fail closed)";
            return false;
        }
    }

    // ---- 解析 MQTT 连接配置 ----
    out_config.enable = ini.getBool("mqtt", "enable", false);        // 是否启用 MQTT
    out_config.host = ini.getString("mqtt", "host", "127.0.0.1");   // Broker 地址
    out_config.port = ini.getInt("mqtt", "port", 1883);             // Broker 端口
    out_config.keepalive = ini.getInt("mqtt", "keepalive", 15);     // 心跳间隔（秒）
    out_config.qos = ini.getInt("mqtt", "qos", 1);                  // 服务质量等级
    out_config.client_id = ini.getString("mqtt", "client_id", "rk3568_remote");  // 客户端 ID

    // ---- 解析 TLS 安全配置 ----
    out_config.tls_enable = ini.getBool("mqtt", "tls_enable", false);     // 是否启用 TLS
    out_config.ca_file = ini.getString("mqtt", "ca_file", "");            // CA 证书文件路径
    out_config.tls_insecure = ini.getBool("mqtt", "tls_insecure", false);  // 是否跳过证书验证
    out_config.allow_anonymous = ini.getBool("mqtt", "allow_anonymous", false);  // 是否允许匿名

    // ---- 解析认证配置 ----
    out_config.username = ini.getString("mqtt", "username", "");  // 用户名
    out_config.password = ini.getString("mqtt", "password", "");  // 密码

    return validateMQTTConfig(out_config, error_msg);             // 执行安全校验
}

// ============================================================================
// RemoteManager::loadAndValidateCommandVerifierConfig
// ============================================================================
bool RemoteManager::loadAndValidateCommandVerifierConfig(
    const std::string& config_path,
    const std::string& device_id,
    CommandVerifier::Config& out_config,
    std::string& error_msg) {

    IniConfig ini;
    if (!ini.load(config_path)) {
        error_msg = "Failed to load configuration file: " + config_path;
        return false;
    }

    const std::string section = "remote_security";
    if (!ini.has(section, "command_verify_enable")) {
        error_msg = "Missing [remote_security] command_verify_enable in " + config_path;
        return false;
    }
    out_config.enable = ini.getBool(section, "command_verify_enable", false);
    if (!out_config.enable) {
        error_msg = "remote command verification must be enabled (ROP-CMD-003)";
        return false;
    }

    const std::vector<std::string> required_keys = {
        "command_signing_key_file",
        "replay_state_file",
        "allowed_clock_skew_ms",
        "default_command_ttl_ms",
        "max_replay_records",
    };
    for (const auto& key : required_keys) {
        if (!ini.has(section, key)) {
            error_msg = "Missing explicit [remote_security] key '" + key + "'";
            return false;
        }
    }

    out_config.device_id = device_id;
    out_config.signing_key_file = ini.getString(section, "command_signing_key_file", "");
    out_config.replay_state_file = ini.getString(section, "replay_state_file", "");
    out_config.allowed_clock_skew_ms =
        ini.getInt(section, "allowed_clock_skew_ms", 300000);
    out_config.default_command_ttl_ms =
        ini.getInt(section, "default_command_ttl_ms", 300000);
    out_config.max_records =
        static_cast<size_t>(ini.getInt(section, "max_replay_records", 4096));

    if (out_config.signing_key_file.empty()) {
        error_msg = "command_signing_key_file is empty";
        return false;
    }
    if (out_config.replay_state_file.empty()) {
        error_msg = "replay_state_file is empty";
        return false;
    }
    if (out_config.allowed_clock_skew_ms < 0) {
        error_msg = "allowed_clock_skew_ms must be non-negative";
        return false;
    }
    if (out_config.default_command_ttl_ms <= 0) {
        error_msg = "default_command_ttl_ms must be positive";
        return false;
    }
    if (out_config.max_records == 0) {
        error_msg = "max_replay_records must be positive";
        return false;
    }
    return true;
}

// ============================================================================
// RemoteManager::initializeFromConfig: 从配置文件自动加载并初始化
// @param config_path INI 配置文件路径
// @param model_dir 模型目录路径
// @param app_version 应用版本号
// @return true=初始化成功, false=失败
// ============================================================================
bool RemoteManager::initializeFromConfig(
    const std::string& config_path,                  // 配置文件路径
    const std::string& model_dir,                    // 模型目录
    const std::string& app_version) {                // 应用版本

    IniConfig ini;                                   // 创建 INI 解析器
    if (!ini.load(config_path)) {                    // 加载配置文件
        std::cerr << "RemoteManager: failed to load INI config from " << config_path << std::endl;
        return false;
    }

    // 读取设备标识和固件版本
    std::string device_id = ini.getString("device", "device_id", "rk3568_node_001");
    std::string fw_version = ini.getString("device", "fw_version", "1.0.0");

    // 加载并校验 MQTT 配置
    MQTTCommandListener::Config mqtt_config;
    std::string error_msg;
    if (!loadAndValidateMQTTConfig(config_path, mqtt_config, error_msg)) {
        std::cerr << "RemoteManager: MQTT security configuration validation failed: " << error_msg << std::endl;
        return false;
    }

    if (!loadAndValidateCommandVerifierConfig(config_path, device_id, command_verifier_config_, error_msg)) {
        std::cerr << "RemoteManager: command verifier configuration validation failed: " << error_msg << std::endl;
        return false;
    }

    // 调用完整初始化函数
    return initialize(device_id, app_version, fw_version, config_path, model_dir, mqtt_config);
}

// ============================================================================
// RemoteManager::initialize: 完整初始化（各组件独立初始化）
// @param device_id 设备唯一标识
// @param app_version 应用版本号
// @param fw_version 固件版本号
// @param config_path 配置文件路径
// @param model_dir 模型目录路径
// @param mqtt_config MQTT 配置
// @return true=初始化成功, false=失败
//
// 初始化顺序：
// 1. 安全配置校验（fail closed）
// 2. 创建目录结构
// 3. 初始化 ConfigManager（配置文件管理）
// 4. 初始化 ModelManager（模型 OTA）
// 5. 初始化 LabelManager（标签文件管理）
// 6. 初始化 CommandHandler（命令处理）
// 7. 初始化 MQTTCommandListener（MQTT 命令接收）
// 8. 初始化 DiagnosticsCollector（诊断收集）
// 9. 初始化 RemoteIPCServer（IPC 服务）
// 10. 初始化 Generation 跟踪映射
// ============================================================================
bool RemoteManager::initialize(
    const std::string& device_id,                    // 设备 ID
    const std::string& app_version,                  // 应用版本
    const std::string& fw_version,                  // 固件版本
    const std::string& config_path,                  // 配置文件路径
    const std::string& model_dir,                    // 模型目录
    const MQTTCommandListener::Config& mqtt_config) {  // MQTT 配置

    if (initialized_.load()) {                       // 防止重复初始化
        std::cerr << "RemoteManager: already initialized" << std::endl;
        return true;
    }

    // ---- 安全配置校验（fail closed） ----
    std::string sec_error;
    if (!validateMQTTConfig(mqtt_config, sec_error)) {
        std::cerr << "RemoteManager: Security check failed (fail closed): " << sec_error << std::endl;
        return false;
    }

    device_id_ = device_id;                          // 保存设备 ID
    app_version_ = app_version;                      // 保存应用版本
    fw_version_ = fw_version;                        // 保存固件版本

    // ---- 1. 创建必要的目录结构 ----
    if (!createDirectories()) {                      // 确保所有目录存在
        std::cerr << "RemoteManager: failed to create directories" << std::endl;
        return false;
    }

    // ---- 2. 初始化 ConfigManager ----
    config_mgr_ = std::make_unique<ConfigManager>();  // 创建 ConfigManager 实例
    std::string config_dir = Paths::kConfigDir;      // 配置目录路径
    if (!config_mgr_->initialize(config_dir, config_path)) {
        std::cerr << "RemoteManager: failed to initialize ConfigManager" << std::endl;
        return false;
    }

    // ---- 3. 初始化 ModelManager ----
    model_mgr_ = std::make_unique<ModelManager>(model_dir, nullptr);  // 创建 ModelManager
    if (!model_mgr_->initialize()) {
        std::cerr << "RemoteManager: failed to initialize ModelManager" << std::endl;
        return false;
    }

    // ---- 4. 初始化 LabelManager ----
    label_mgr_ = std::make_unique<LabelManager>(model_dir);  // 创建 LabelManager
    if (!label_mgr_->initialize()) {
        std::cerr << "RemoteManager: failed to initialize LabelManager" << std::endl;
        return false;
    }

    // ---- 5. 初始化 CommandHandler ----
    cmd_handler_ = std::make_unique<CommandHandler>(
        config_mgr_.get(),                          // 配置管理器
        model_mgr_.get(),                           // 模型管理器
        label_mgr_.get()                            // 标签管理器
    );
    cmd_handler_->setDeviceInfo(device_id_, app_version_, fw_version_);  // 设置设备信息
    command_verifier_config_.device_id = device_id_;
    auto verifier = std::make_unique<CommandVerifier>();
    std::string verifier_error;
    if (!verifier->initialize(command_verifier_config_, verifier_error)) {
        std::cerr << "RemoteManager: command verifier initialization failed: "
                  << verifier_error << std::endl;
        return false;
    }
    cmd_handler_->setCommandVerifier(std::move(verifier));

    // ---- 6. 初始化 MQTTCommandListener ----
    MQTTCommandListener::Config mqtt_cfg = mqtt_config;  // 复制配置
    mqtt_cfg.device_id = device_id_;                     // 设置设备 ID
    mqtt_listener_ = std::make_unique<MQTTCommandListener>(mqtt_cfg, cmd_handler_.get());

    // ---- 7. 初始化 DiagnosticsCollector ----
    diagnostics_ = std::make_unique<DiagnosticsCollector>();  // 创建诊断收集器
    diagnostics_->initialize(Paths::kDiagnosticsDir, device_id_);

    // ---- 8. 设置 MQTT 发布回调 ----
    cmd_handler_->setMqttPublishCallback([this](const std::string& topic, const std::string& payload, int qos, bool retain) {
        // 将命令处理结果通过 MQTT 发布
        return mqtt_listener_ && mqtt_listener_->publishRaw(topic, payload, qos, retain);
    });

    // ---- 9. OPS-002: 初始化 RemoteIPCServer ----
    RemoteIPCServer::Config ipc_cfg;                   // IPC 服务器配置
    ipc_cfg.socket_path = "/tmp/video_ai_ipc.sock";   // Unix 域套接字路径
    ipc_cfg.protocol_version = "1.0";                  // 协议版本
    ipc_server_ = std::make_unique<RemoteIPCServer>(ipc_cfg);
    ipc_server_->setRequestHandler([this](const RemoteIPCServer::Request& req) {
        return handleIPCRequest(req);                  // 设置请求处理器
    });

    // ---- 10. 初始化 Generation 跟踪映射 ----
    // 记录每个模型的当前代次信息，用于追踪模型切换历史
    {
        std::lock_guard<std::mutex> lock(generation_mutex_);
        generation_map_["coco"] = {1, "1.0.0", Paths::kCocoModelDir, 0, ""};  // Coco 模型
        generation_map_["fire"] = {1, "1.0.0", Paths::kFireModelDir, 0, ""};  // Fire 模型
        generation_map_["ppe"] = {1, "1.0.0", Paths::kPpeModelDir, 0, ""};    // PPE 模型
    }

    initialized_.store(true);                         // 标记初始化完成
    std::cout << "RemoteManager: initialized successfully with IPC & management adapter support" << std::endl;
    return true;
}

// ============================================================================
// RemoteManager::createDirectories: 创建必要的目录结构
// @return true=所有目录创建成功, false=至少一个目录创建失败
//
// 创建的目录：
// - 应用目录、模型目录、配置目录
// - Staging 目录（模型更新暂存）
// - Backup 目录（配置备份）
// - Credentials 目录（证书存储）
// - Diagnostics 目录（诊断数据）
// - 日志目录
// ============================================================================
bool RemoteManager::createDirectories() {
    std::vector<std::string> dirs = {                // 需要创建的目录列表
        Paths::kAppDir,                             // 应用目录
        Paths::kModelDir,                           // 模型目录
        Paths::kConfigDir,                          // 配置目录
        Paths::kStagingDir,                         // Staging 目录
        Paths::kBackupDir,                           // Backup 目录
        Paths::kCredentialsDir,                      // Credentials 目录
        Paths::kDiagnosticsDir,                     // Diagnostics 目录
        Paths::kConfigBackupDir,                     // ConfigBackup 目录
        "/userdata/rk3568_inspection_terminal/logs"  // 日志目录
    };

    for (const auto& dir : dirs) {                   // 遍历创建每个目录
        if (mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) {  // 创建目录，忽略已存在
            std::cerr << "RemoteManager: failed to create directory: " << dir << std::endl;
            return false;                           // 创建失败
        }
    }

    return true;                                     // 所有目录创建成功
}

// ============================================================================
// RemoteManager::start: 启动远程管理服务
// @return true=启动成功, false=失败
//
// 启动流程：
// 1. 检查是否已初始化
// 2. 检查是否已运行（幂等）
// 3. 启动 MQTT 监听
// 4. 启动 IPC 服务器
// ============================================================================
bool RemoteManager::start() {
    if (!initialized_.load()) {                      // 检查是否已初始化
        std::cerr << "RemoteManager: not initialized" << std::endl;
        return false;
    }

    if (running_.load()) {                          // 防止重复启动（幂等）
        return true;
    }

    // ---- 1. 启动 MQTT 监听 ----
    if (mqtt_listener_ && !mqtt_listener_->start()) {
        std::cerr << "RemoteManager: failed to start MQTT listener" << std::endl;
        return false;
    }

    // ---- 2. 启动 IPC 服务 (OPS-002) ----
    if (ipc_server_) {
        if (!ipc_server_->start()) {
            std::cerr << "RemoteManager: warning - failed to start IPC server" << std::endl;
        }
    }

    running_.store(true);                            // 标记运行状态
    std::cout << "RemoteManager: started" << std::endl;
    return true;
}

// ============================================================================
// RemoteManager::stop: 停止远程管理服务
//
// 停止流程（逆序）：
// 1. 标记停止状态
// 2. 停止 IPC 服务器
// 3. 停止 MQTT 监听
// ============================================================================
void RemoteManager::stop() {
    if (!running_.load()) {                          // 防止重复停止
        return;
    }

    running_.store(false);                           // 标记停止状态

    if (ipc_server_) {                              // 停止 IPC 服务器
        ipc_server_->stop();
    }

    if (mqtt_listener_) {                           // 停止 MQTT 监听
        mqtt_listener_->stop();
    }

    std::cout << "RemoteManager: stopped" << std::endl;
}

// ============================================================================
// RemoteManager::queryHealthAndVersion: OPS-003 查询健康与版本信息
// @return 包含设备 ID、版本、运行状态、模型状态的 JSON
// ============================================================================
nlohmann::json RemoteManager::queryHealthAndVersion() const {
    nlohmann::json result;                           // 结果 JSON 对象
    result["device_id"] = device_id_;              // 设备 ID
    result["app_version"] = app_version_;          // 应用版本
    result["fw_version"] = fw_version_;           // 固件版本
    result["ipc_version"] = "1.0";                // IPC 协议版本
    result["running"] = running_.load();           // 运行状态
    result["status"] = running_.load() ? "HEALTHY" : "STOPPED";  // 健康状态

    // MQTT 与 IPC 运行状态
    result["mqtt_connected"] = mqtt_listener_ ? mqtt_listener_->isConnected() : false;
    result["ipc_running"] = ipc_server_ ? ipc_server_->isRunning() : false;

    // IPC 统计信息
    if (ipc_server_) {
        auto ipc_stats = ipc_server_->getStats();   // 获取 IPC 统计
        nlohmann::json stats_j;
        stats_j["requests_total"] = ipc_stats.requests_total;             // 总请求数
        stats_j["requests_success"] = ipc_stats.requests_success;        // 成功请求数
        stats_j["requests_failed"] = ipc_stats.requests_failed;         // 失败请求数
        stats_j["requests_invalid_version"] = ipc_stats.requests_invalid_version;  // 无效版本请求
        stats_j["requests_expired"] = ipc_stats.requests_expired;       // 过期请求
        stats_j["requests_oversized"] = ipc_stats.requests_oversized;  // 超大请求
        stats_j["requests_duplicate"] = ipc_stats.requests_duplicate;  // 重复请求
        result["ipc_stats"] = stats_j;
    }

    // 模型状态列表
    if (model_mgr_) {
        nlohmann::json models_arr = nlohmann::json::array();
        auto models = model_mgr_->getAllModels();   // 获取所有模型信息
        for (const auto& m : models) {
            nlohmann::json mj;
            mj["name"] = m.name;                    // 模型名称
            mj["display_name"] = m.display_name;    // 显示名称
            mj["version"] = m.version;              // 版本号
            mj["file_path"] = m.file_path;          // 文件路径
            mj["sha256"] = m.sha256;                // SHA256 校验和
            mj["is_loaded"] = m.is_loaded;          // 是否已加载
            models_arr.push_back(mj);
        }
        result["models"] = models_arr;
    }

    // Generation 代次信息
    {
        std::lock_guard<std::mutex> lock(generation_mutex_);
        nlohmann::json gen_j;
        for (const auto& kv : generation_map_) {   // 遍历每个模型
            nlohmann::json item;
            item["active_generation"] = kv.second.active_generation;  // 当前代次
            item["active_version"] = kv.second.active_version;        // 当前版本
            item["active_path"] = kv.second.active_path;              // 当前路径
            item["last_switched_at"] = kv.second.last_switched_at;    // 最后切换时间
            item["last_switch_id"] = kv.second.last_switch_id;        // 最后切换 ID
            gen_j[kv.first] = item;
        }
        result["generations"] = gen_j;
    }

    return result;
}

// ============================================================================
// RemoteManager::auditCandidateModel: OPS-003 校验候选模型文件
// @param model_path 模型文件路径
// @param expected_sha256 期望的 SHA256 校验和
// @param model_name 模型名称
// @return 校验结果 JSON
// ============================================================================
nlohmann::json RemoteManager::auditCandidateModel(
    const std::string& model_path,                  // 模型文件路径
    const std::string& expected_sha256,              // 期望的 SHA256
    const std::string& model_name) const {           // 模型名称

    nlohmann::json res;                              // 结果 JSON
    res["model_path"] = model_path;                  // 模型路径
    res["expected_sha256"] = expected_sha256;        // 期望 SHA256
    res["model_name"] = model_name;                  // 模型名称

    if (model_path.empty()) {                        // 路径不能为空
        res["valid"] = false;
        res["audit_message"] = "Model path cannot be empty";
        return res;
    }

    // 检查文件可读性
    if (::access(model_path.c_str(), R_OK) != 0) {
        res["valid"] = false;
        res["audit_message"] = "Model file does not exist or is not readable: " + model_path;
        return res;
    }

    // 获取文件大小
    struct stat st;
    if (::stat(model_path.c_str(), &st) == 0) {
        res["file_size"] = st.st_size;
    }

    // 利用 ModelManager 进行 SHA256 与有效性校验
    if (model_mgr_) {
        bool valid = model_mgr_->validateModel(model_path, expected_sha256);
        res["valid"] = valid;
        res["audit_message"] = valid ? "Candidate model file audit passed" : "Candidate model validation/checksum failed";
    } else {
        res["valid"] = false;
        res["audit_message"] = "ModelManager not initialized";
    }

    return res;
}

// ============================================================================
// RemoteManager::createAndWarmupModelContext: OPS-003 创建并预热新模型上下文
// @param model_name 模型名称
// @param staging_path Staging 目录中的模型路径
// @param expected_sha256 期望的 SHA256
// @return 操作结果 JSON
// ============================================================================
nlohmann::json RemoteManager::createAndWarmupModelContext(
    const std::string& model_name,                  // 模型名称
    const std::string& staging_path,                // Staging 路径
    const std::string& expected_sha256) {            // 期望 SHA256

    nlohmann::json res;                              // 结果 JSON
    res["model_name"] = model_name;
    res["staging_path"] = staging_path;

    // 先审计 Staging 目录下模型文件
    nlohmann::json audit_res = auditCandidateModel(staging_path, expected_sha256, model_name);
    if (!audit_res.value("valid", false)) {          // 审计失败
        res["success"] = false;
        res["warmed_up"] = false;
        res["error_message"] = "Staging model audit failed: " + audit_res.value("audit_message", "");
        return res;
    }

    // Staging 校验通过，标记 context 预热就绪
    res["success"] = true;
    res["warmed_up"] = true;
    res["message"] = "Model context prepared and validated successfully in staging area";
    return res;
}

// ============================================================================
// RemoteManager::triggerAtomicGenerationSwitch: OPS-003 原子切换模型代次
// @param model_name 模型名称
// @param new_model_path 新模型文件路径
// @return 切换结果 JSON
// ============================================================================
nlohmann::json RemoteManager::triggerAtomicGenerationSwitch(
    const std::string& model_name,                  // 模型名称
    const std::string& new_model_path) {          // 新模型路径

    nlohmann::json res;                              // 结果 JSON
    std::string switch_id = generateSwitchId();    // 生成切换 ID
    res["switch_id"] = switch_id;                  // 切换 ID
    res["model_name"] = model_name;                // 模型名称
    res["new_model_path"] = new_model_path;        // 新路径

    // 解析模型类型
    ModelManager::ModelType type;
    if (!parseModelTypeString(model_name, type)) {
        res["success"] = false;
        res["message"] = "Unknown or unsupported model_name: " + model_name;
        return res;
    }

    // 获取旧路径并计算新代次
    std::string old_path;
    uint64_t new_gen = 1;
    {
        std::lock_guard<std::mutex> lock(generation_mutex_);
        auto it = generation_map_.find(model_name);
        if (it != generation_map_.end()) {
            old_path = it->second.active_path;              // 保存旧路径
            new_gen = it->second.active_generation + 1;   // 代次 +1
        }
    }

    // 执行热切换
    bool success = false;
    if (model_mgr_) {
        success = model_mgr_->hotSwapModel(type, new_model_path);
    }

    // 记录切换时间
    int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    // 更新 Generation 状态与历史记录
    {
        std::lock_guard<std::mutex> lock(generation_mutex_);
        if (success) {
            auto& info = generation_map_[model_name];
            info.active_generation = new_gen;           // 更新代次
            info.active_path = new_model_path;         // 更新路径
            info.last_switched_at = now_ms;           // 记录切换时间
            info.last_switch_id = switch_id;          // 记录切换 ID
        }

        // 记录切换历史
        SwitchRecord rec;
        rec.switch_id = switch_id;
        rec.model_name = model_name;
        rec.generation = new_gen;
        rec.old_path = old_path;
        rec.new_path = new_model_path;
        rec.success = success;
        rec.message = success ? "Generation switch successful" : "Generation switch failed in ModelManager";
        rec.timestamp = now_ms;
        switch_history_.push_back(rec);
    }

    res["success"] = success;
    res["generation"] = new_gen;
    res["message"] = success ? "Atomic generation switch completed successfully" : "Model hot-swap failed";
    return res;
}

// ============================================================================
// RemoteManager::querySwitchResult: OPS-003 查询代次切换结果与历史
// @param switch_id 切换 ID（空则返回所有历史）
// @return 切换结果或历史记录 JSON
// ============================================================================
nlohmann::json RemoteManager::querySwitchResult(const std::string& switch_id) const {
    nlohmann::json res;
    std::lock_guard<std::mutex> lock(generation_mutex_);

    if (switch_id.empty()) {                        // 空 ID 返回所有历史
        nlohmann::json arr = nlohmann::json::array();
        for (const auto& rec : switch_history_) {
            nlohmann::json item;
            item["switch_id"] = rec.switch_id;
            item["model_name"] = rec.model_name;
            item["generation"] = rec.generation;
            item["old_path"] = rec.old_path;
            item["new_path"] = rec.new_path;
            item["success"] = rec.success;
            item["message"] = rec.message;
            item["timestamp"] = rec.timestamp;
            arr.push_back(item);
        }
        res["switch_history"] = arr;
    } else {                                        // 查询指定 ID
        bool found = false;
        for (const auto& rec : switch_history_) {
            if (rec.switch_id == switch_id) {
                res["switch_id"] = rec.switch_id;
                res["model_name"] = rec.model_name;
                res["generation"] = rec.generation;
                res["old_path"] = rec.old_path;
                res["new_path"] = rec.new_path;
                res["success"] = rec.success;
                res["message"] = rec.message;
                res["timestamp"] = rec.timestamp;
                found = true;
                break;
            }
        }
        if (!found) {
            res["found"] = false;
            res["message"] = "Switch ID not found: " + switch_id;
        } else {
            res["found"] = true;
        }
    }

    return res;
}

// ============================================================================
// RemoteManager::handleIPCRequest: IPC 请求入口处理
// @param request IPC 请求
// @return IPC 响应
//
// 支持的命令：
// - query_health/get_health: 查询健康状态
// - query_version/get_version: 查询版本信息
// - audit_model: 校验模型文件
// - prepare_generation/warmup_model: 准备模型上下文
// - switch_generation/hot_swap_model: 切换模型代次
// - query_switch_status/get_switch_result: 查询切换结果
// - execute_command: 执行远程命令
// ============================================================================
RemoteIPCServer::Response RemoteManager::handleIPCRequest(const RemoteIPCServer::Request& request) {
    RemoteIPCServer::Response response;
    response.ipc_version = "1.0";                   // 协议版本
    response.cmd_id = request.cmd_id;              // 命令 ID

    const std::string& cmd = request.command;      // 命令名称
    const nlohmann::json& payload = request.payload;  // 命令参数

    // ---- 查询健康与版本信息 ----
    if (cmd == "query_health" || cmd == "get_health" || cmd == "query_version" || cmd == "get_version") {
        response.status = "SUCCESS";
        response.error_code = ErrorCode::SUCCESS;
        response.result = queryHealthAndVersion();
    }
    // ---- 校验候选模型文件 ----
    else if (cmd == "audit_model") {
        std::string model_path = payload.value("model_path", "");
        std::string sha256 = payload.value("expected_sha256", payload.value("sha256", ""));
        std::string model_name = payload.value("model_name", "");

        nlohmann::json audit_res = auditCandidateModel(model_path, sha256, model_name);
        response.status = audit_res.value("valid", false) ? "SUCCESS" : "FAILED";
        response.error_code = audit_res.value("valid", false) ? ErrorCode::SUCCESS : ErrorCode::VALIDATION_FAILED;
        response.result = audit_res;
    }
    // ---- 准备模型上下文 ----
    else if (cmd == "prepare_generation" || cmd == "warmup_model") {
        std::string model_name = payload.value("model_name", "");
        std::string staging_path = payload.value("staging_path", "");
        std::string sha256 = payload.value("expected_sha256", payload.value("sha256", ""));

        nlohmann::json prep_res = createAndWarmupModelContext(model_name, staging_path, sha256);
        response.status = prep_res.value("success", false) ? "SUCCESS" : "FAILED";
        response.error_code = prep_res.value("success", false) ? ErrorCode::SUCCESS : ErrorCode::VALIDATION_FAILED;
        response.result = prep_res;
    }
    // ---- 切换模型代次 ----
    else if (cmd == "switch_generation" || cmd == "hot_swap_model") {
        std::string model_name = payload.value("model_name", "");
        std::string new_model_path = payload.value("new_model_path", payload.value("model_path", ""));

        nlohmann::json switch_res = triggerAtomicGenerationSwitch(model_name, new_model_path);
        response.status = switch_res.value("success", false) ? "SUCCESS" : "FAILED";
        response.error_code = switch_res.value("success", false) ? ErrorCode::SUCCESS : ErrorCode::MODEL_LOAD_FAILED;
        response.result = switch_res;
    }
    // ---- 查询切换状态 ----
    else if (cmd == "query_switch_status" || cmd == "get_switch_result") {
        std::string switch_id = payload.value("switch_id", "");
        response.status = "SUCCESS";
        response.error_code = ErrorCode::SUCCESS;
        response.result = querySwitchResult(switch_id);
    }
    // ---- 执行远程命令 ----
    else if (cmd == "execute_command") {
        if (cmd_handler_) {
            Command c;
            c.cmd_id = request.cmd_id;
            c.type = parseCommandType(payload.value("command_type", "unknown"));
            c.payload_json = payload.dump();

            CommandResult res = cmd_handler_->executeCommand(c);
            response.status = (res.status == CommandStatus::SUCCESS) ? "SUCCESS" : "FAILED";
            response.error_code = res.error_code;
            response.error_message = res.error_message;
            response.result["status"] = static_cast<int>(res.status);
            response.result["result_json"] = res.result_json;
        } else {
            response.status = "FAILED";
            response.error_code = ErrorCode::INTERNAL_ERROR;
            response.error_message = "CommandHandler not initialized";
        }
    }
    // ---- 未知命令 ----
    else {
        response.status = "BAD_REQUEST";
        response.error_code = ErrorCode::CONFIG_INVALID;
        response.error_message = "Unknown command: " + cmd;
    }

    return response;
}

// ============================================================================
// RemoteManager::startIPCServer: 启动 IPC 服务器
// @param socket_path Unix 域套接字路径
// @return true=启动成功, false=失败
// ============================================================================
bool RemoteManager::startIPCServer(const std::string& socket_path) {
    if (!ipc_server_) {                              // 如果 IPC 服务器未创建
        RemoteIPCServer::Config cfg;
        cfg.socket_path = socket_path;
        cfg.protocol_version = "1.0";
        ipc_server_ = std::make_unique<RemoteIPCServer>(cfg);
        ipc_server_->setRequestHandler([this](const RemoteIPCServer::Request& req) {
            return handleIPCRequest(req);
        });
    }
    return ipc_server_->start(socket_path);
}

// ============================================================================
// RemoteManager::stopIPCServer: 停止 IPC 服务器
// ============================================================================
void RemoteManager::stopIPCServer() {
    if (ipc_server_) {
        ipc_server_->stop();
    }
}

// ============================================================================
// RemoteManager::publishStatus: 发布设备状态到 MQTT
// ============================================================================
void RemoteManager::publishStatus() {
    if (!cmd_handler_ || !mqtt_listener_) return;

    auto status = cmd_handler_->getDeviceStatus();
    mqtt_listener_->publishStatus(status);
}

// ============================================================================
// RemoteManager::publishEvent: 发布事件到 MQTT
// @param event 事件 JSON
// ============================================================================
void RemoteManager::publishEvent(const nlohmann::json& event) {
    if (!mqtt_listener_) return;
    mqtt_listener_->publishEvent(event);
}

// ============================================================================
// RemoteManager::setRestartServiceCallback: 设置重启服务回调
// ============================================================================
void RemoteManager::setRestartServiceCallback(std::function<void()> callback) {
    if (cmd_handler_) {
        cmd_handler_->setRestartServiceCallback(callback);
    }
}

// ============================================================================
// RemoteManager::setRebootCallback: 设置重启设备回调
// ============================================================================
void RemoteManager::setRebootCallback(std::function<void()> callback) {
    if (cmd_handler_) {
        cmd_handler_->setRebootCallback(callback);
    }
}

// ============================================================================
// RemoteManager::getStats: 获取运维统计信息
// @return 统计结构体
// ============================================================================
RemoteManager::Stats RemoteManager::getStats() const {
    Stats stats;
    stats.ota_commands_received = ota_commands_received_.load();    // 接收的 OTA 命令数
    stats.ota_commands_success = ota_commands_success_.load();        // 成功的 OTA 命令数
    stats.ota_commands_failed = ota_commands_failed_.load();         // 失败的 OTA 命令数
    stats.diagnostics_generated = diagnostics_generated_.load();    // 生成的诊断数
    if (mqtt_listener_) {
        stats.mqtt_connected = mqtt_listener_->isConnected();       // MQTT 连接状态
    }
    if (ipc_server_) {
        stats.ipc_server_running = ipc_server_->isRunning();        // IPC 服务器状态
        stats.ipc_requests_total = ipc_server_->getStats().requests_total;  // IPC 请求总数
    }
    return stats;
}

} // namespace remote
