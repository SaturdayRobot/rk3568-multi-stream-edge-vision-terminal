#include "remote/command_handler.h"
#include "remote/paths.h"
#include "remote/diagnostics_collector.h"

#include <fstream>
#include <sstream>
#include <iostream>
#include <chrono>
#include <random>
#include <iomanip>
#include <sys/stat.h>

#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace remote {

// ============================================================================
// 构造函数
// ============================================================================
CommandHandler::CommandHandler(
    ConfigManager* config_mgr,
    ModelManager* model_mgr,
    LabelManager* label_mgr)
    : config_mgr_(config_mgr)
    , model_mgr_(model_mgr)
    , label_mgr_(label_mgr)
    , running_(true) {
}

// ============================================================================
// 析构函数
// ============================================================================
CommandHandler::~CommandHandler() {
    running_ = false;
}

// ============================================================================
// 设置回调函数
// ============================================================================
void CommandHandler::setMqttPublishCallback(MqttPublishCallback callback) {
    mqtt_publish_ = callback;
}

void CommandHandler::setRestartServiceCallback(RestartServiceCallback callback) {
    restart_service_ = callback;
}

void CommandHandler::setRebootCallback(RebootCallback callback) {
    reboot_device_ = callback;
}

// ============================================================================
// 设置设备信息
// ============================================================================
void CommandHandler::setDeviceInfo(const std::string& device_id, const std::string& app_version, const std::string& fw_version) {
    device_id_ = device_id;
    app_version_ = app_version;
    fw_version_ = fw_version;
}

// ============================================================================
// 处理命令 (JSON字符串)
// ============================================================================
void CommandHandler::handleCommand(const std::string& command_json, ResponseCallback on_response) {
    Command cmd;
    if (!parseCommand(json::parse(command_json), cmd)) {
        json resp;
        resp["success"] = false;
        resp["error"] = "Invalid command format";
        if (on_response) on_response(resp);
        return;
    }
    handleCommand(cmd, on_response);
}

// ============================================================================
// 处理命令
// ============================================================================
void CommandHandler::handleCommand(const Command& command, ResponseCallback on_response) {
    std::cout << "CommandHandler: received command " << commandTypeToString(command.type)
              << " (id=" << command.cmd_id << ")" << std::endl;

    json payload;
    if (!command.payload_json.empty()) {
        try {
            payload = json::parse(command.payload_json);
        } catch (const std::exception& e) {
            json resp;
            resp["cmd_id"] = command.cmd_id;
            resp["success"] = false;
            resp["error"] = std::string("Invalid payload JSON: ") + e.what();
            if (on_response) on_response(resp);
            return;
        }
    }

    switch (command.type) {
        case CommandType::CONFIG_UPDATE:
            handleConfigUpdate(payload, command, on_response);
            break;
        case CommandType::CONFIG_GET:
            handleConfigGet(payload, command, on_response);
            break;
        case CommandType::CONFIG_ROLLBACK:
            handleConfigRollback(payload, command, on_response);
            break;
        case CommandType::MODEL_UPDATE:
            handleModelUpdate(payload, command, on_response);
            break;
        case CommandType::MODEL_ROLLBACK:
            handleModelRollback(payload, command, on_response);
            break;
        case CommandType::MODEL_GET_INFO:
            handleModelGetInfo(payload, command, on_response);
            break;
        case CommandType::LABEL_UPDATE:
            handleLabelUpdate(payload, command, on_response);
            break;
        case CommandType::RESTART_SERVICE:
            handleRestartService(payload, command, on_response);
            break;
        case CommandType::REBOOT_DEVICE:
            handleRebootDevice(payload, command, on_response);
            break;
        case CommandType::COLLECT_DIAGNOSTICS:
            handleCollectDiagnostics(payload, command, on_response);
            break;
        case CommandType::GET_STATUS:
            handleGetStatus(payload, command, on_response);
            break;
        case CommandType::GET_DEVICE_INFO:
            handleGetDeviceInfo(payload, command, on_response);
            break;
        default:
            json resp;
            resp["cmd_id"] = command.cmd_id;
            resp["success"] = false;
            resp["error"] = "Unknown command type";
            if (on_response) on_response(resp);
            break;
    }
}

// ============================================================================
// 发送进度
// ============================================================================
void CommandHandler::sendProgress(const std::string& cmd_id, int percent, const std::string& status) {
    std::string topic = makeTopicPath("ota/progress/" + cmd_id);
    sendProgressToTopic(cmd_id, topic, percent, status);
}

void CommandHandler::sendProgressToTopic(const std::string& cmd_id, const std::string& topic, int percent, const std::string& status) {
    if (!mqtt_publish_) return;

    json msg;
    msg["cmd_id"] = cmd_id;
    msg["type"] = "progress";
    msg["percent"] = percent;
    msg["status"] = status;
    msg["timestamp"] = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    mqtt_publish_(topic, msg.dump(), 1, false);
}

// ============================================================================
// 发送结果
// ============================================================================
void CommandHandler::sendResult(const std::string& cmd_id, bool success, ErrorCode code, const std::string& message) {
    std::string topic = makeTopicPath("ota/result/" + cmd_id);
    sendResultToTopic(cmd_id, topic, success, code, message);
}

void CommandHandler::sendResultToTopic(const std::string& cmd_id, const std::string& topic, bool success, ErrorCode code, const std::string& message) {
    if (!mqtt_publish_) return;

    json msg;
    msg["cmd_id"] = cmd_id;
    msg["type"] = "result";
    msg["success"] = success;
    msg["error_code"] = static_cast<int>(code);
    msg["error_message"] = message;
    msg["timestamp"] = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    mqtt_publish_(topic, msg.dump(), 1, false);

    // 记录结果
    CommandResult result;
    result.cmd_id = cmd_id;
    result.status = success ? CommandStatus::SUCCESS : CommandStatus::FAILED;
    result.error_code = code;
    result.error_message = message;
    result.completed_at = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    recordCommandResult(result);
}

// ============================================================================
// 获取待处理命令数量
// ============================================================================
size_t CommandHandler::pendingCommandCount() const {
    std::lock_guard<std::mutex> lock(history_mutex_);
    size_t pending = 0;
    for (const auto& r : command_history_) {
        if (r.status == CommandStatus::IN_PROGRESS || r.status == CommandStatus::PENDING) {
            pending++;
        }
    }
    return pending;
}

// ============================================================================
// 获取命令历史
// ============================================================================
std::vector<CommandResult> CommandHandler::getCommandHistory(size_t max_count) const {
    std::lock_guard<std::mutex> lock(history_mutex_);
    if (command_history_.size() <= max_count) {
        return command_history_;
    }
    return std::vector<CommandResult>(
        command_history_.end() - max_count,
        command_history_.end()
    );
}

// ============================================================================
// 取消命令
// ============================================================================
bool CommandHandler::cancelCommand(const std::string& cmd_id) {
    std::lock_guard<std::mutex> lock(history_mutex_);
    for (auto& result : command_history_) {
        if (result.cmd_id == cmd_id) {
            if (result.status == CommandStatus::PENDING || result.status == CommandStatus::IN_PROGRESS) {
                result.status = CommandStatus::CANCELLED;
                return true;
            }
            return false;
        }
    }
    return false;
}

// ============================================================================
// 获取设备状态
// ============================================================================
json CommandHandler::getDeviceStatus() const {
    json status;
    status["device_id"] = device_id_;
    status["timestamp"] = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    // 版本信息
    status["version"]["app"] = app_version_;
    status["version"]["fw"] = fw_version_;

    // 配置哈希
    if (config_mgr_) {
        status["config_hash"] = config_mgr_->getCurrentConfigHash();
        status["config_requires_restart"] = config_mgr_->requiresRestart();
    }

    // 模型信息
    if (model_mgr_) {
        json models = json::array();
        for (const auto& info : model_mgr_->getAllModels()) {
            json m;
            m["name"] = info.name;
            m["version"] = info.version;
            m["loaded"] = info.is_loaded;
            models.push_back(m);
        }
        status["models"] = models;
    }

    // 系统状态
    status["uptime_sec"] = getUptimeSeconds();

    return status;
}

// ============================================================================
// 获取设备信息
// ============================================================================
json CommandHandler::getDeviceInfo() const {
    json info;
    info["device_id"] = device_id_;
    info["app_version"] = app_version_;
    info["fw_version"] = fw_version_;
    info["platform"] = "rk3568";
    info["timestamp"] = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    // 系统信息
    std::ifstream cpuinfo("/proc/cpuinfo");
    if (cpuinfo.is_open()) {
        std::stringstream buffer;
        buffer << cpuinfo.rdbuf();
        std::string content = buffer.str();
        if (content.find("rk3568") != std::string::npos) {
            info["hardware"] = "Rockchip RK3568";
        }
        cpuinfo.close();
    }

    // 内存信息
    std::ifstream meminfo("/proc/meminfo");
    if (meminfo.is_open()) {
        std::string line;
        long total = 0, available = 0;
        while (std::getline(meminfo, line)) {
            if (line.compare(0, 9, "MemTotal:") == 0) {
                sscanf(line.c_str(), "MemTotal: %ld kB", &total);
            } else if (line.compare(0, 13, "MemAvailable:") == 0) {
                sscanf(line.c_str(), "MemAvailable: %ld kB", &available);
            }
        }
        info["memory"]["total_mb"] = total / 1024;
        info["memory"]["available_mb"] = available / 1024;
        meminfo.close();
    }

    // 磁盘信息
    struct statfs fs;
    if (statfs("/userdata", &fs) == 0) {
        info["disk"]["total_mb"] = (fs.f_blocks * fs.f_frsize) / (1024 * 1024);
        info["disk"]["available_mb"] = (fs.f_bavail * fs.f_frsize) / (1024 * 1024);
    }

    return info;
}

// ============================================================================
// 处理配置更新
// ============================================================================
void CommandHandler::handleConfigUpdate(const json& payload, const Command& cmd, ResponseCallback on_response) {
    auto on_result = [this, cmd, on_response](bool success, const std::string& message) {
        json resp = createResponse(cmd, CommandStatus::SUCCESS, success, message);
        if (on_response) on_response(resp);
        sendResult(cmd.cmd_id, success, success ? ErrorCode::SUCCESS : ErrorCode::CONFIG_INVALID, message);
    };

    if (payload.contains("url")) {
        config_mgr_->applyConfigFromUrl(
            payload["url"],
            payload.value("sha256", ""),
            payload.value("version", ""),
            [this, cmd](int p, const std::string& s) { sendProgress(cmd.cmd_id, p, s); },
            on_result
        );
    } else if (payload.contains("content")) {
        config_mgr_->applyConfig(
            payload["content"],
            payload.value("sha256", ""),
            payload.value("version", ""),
            payload.value("changelog", ""),
            [this, cmd](int p, const std::string& s) { sendProgress(cmd.cmd_id, p, s); },
            on_result
        );
    } else {
        json resp;
        resp["cmd_id"] = cmd.cmd_id;
        resp["success"] = false;
        resp["error"] = "Missing url or content in payload";
        if (on_response) on_response(resp);
    }
}

// ============================================================================
// 处理配置获取
// ============================================================================
void CommandHandler::handleConfigGet(const json& payload, const Command& cmd, ResponseCallback on_response) {
    json resp = createResponse(cmd, CommandStatus::SUCCESS, true, "");
    resp["config_hash"] = config_mgr_->getCurrentConfigHash();
    resp["config_version"] = config_mgr_->getCurrentVersion();
    resp["config_path"] = config_mgr_->getConfigFilePath();
    resp["requires_restart"] = config_mgr_->requiresRestart();

    if (payload.value("include_content", false)) {
        std::ifstream ifs(config_mgr_->getConfigFilePath());
        if (ifs.is_open()) {
            std::stringstream buffer;
            buffer << ifs.rdbuf();
            resp["config_content"] = buffer.str();
            ifs.close();
        }
    }

    if (on_response) on_response(resp);
}

// ============================================================================
// 处理配置回滚
// ============================================================================
void CommandHandler::handleConfigRollback(const json& payload, const Command& cmd, ResponseCallback on_response) {
    auto on_result = [this, cmd, on_response](bool success, const std::string& message) {
        json resp = createResponse(cmd, CommandStatus::SUCCESS, success, message);
        if (on_response) on_response(resp);
        sendResult(cmd.cmd_id, success, success ? ErrorCode::SUCCESS : ErrorCode::CONFIG_RESTORE_FAILED, message);
    };

    config_mgr_->rollback(payload.value("version", ""), on_result);
}

// ============================================================================
// 处理模型更新
// ============================================================================
void CommandHandler::handleModelUpdate(const json& payload, const Command& cmd, ResponseCallback on_response) {
    std::string model_name = payload.value("model_type", "");
    ModelManager::ModelType model_type;

    if (model_name == "coco") model_type = ModelManager::ModelType::COCO;
    else if (model_name == "fire") model_type = ModelManager::ModelType::FIRE;
    else if (model_name == "ppe") model_type = ModelManager::ModelType::PPE;
    else {
        json resp;
        resp["cmd_id"] = cmd.cmd_id;
        resp["success"] = false;
        resp["error"] = "Invalid model_type: " + model_name;
        if (on_response) on_response(resp);
        return;
    }

    auto on_result = [this, cmd, on_response](bool success, const std::string& message) {
        json resp = createResponse(cmd, CommandStatus::SUCCESS, success, message);
        if (on_response) on_response(resp);
        sendResult(cmd.cmd_id, success, success ? ErrorCode::SUCCESS : ErrorCode::MODEL_LOAD_FAILED, message);
    };

    ModelManager::Manifest manifest;
    if (payload.contains("manifest")) {
        // 解析 manifest
        try {
            json m = payload["manifest"];
            manifest.name = m.value("name", "");
            manifest.version = m.value("version", "");
            manifest.sha256 = m.value("sha256", "");
            manifest.target_platform = m.value("target_platform", "");
        } catch (...) {}
    }

    model_mgr_->updateModel(
        model_type,
        payload.value("url", ""),
        payload.value("sha256", ""),
        &manifest,
        payload.value("apply_mode", "hot_swap"),
        [this, cmd](int p, const std::string& s) { sendProgress(cmd.cmd_id, p, s); },
        on_result
    );
}

// ============================================================================
// 处理模型回滚
// ============================================================================
void CommandHandler::handleModelRollback(const json& payload, const Command& cmd, ResponseCallback on_response) {
    std::string model_name = payload.value("model_type", "");
    ModelManager::ModelType model_type;

    if (model_name == "coco") model_type = ModelManager::ModelType::COCO;
    else if (model_name == "fire") model_type = ModelManager::ModelType::FIRE;
    else if (model_name == "ppe") model_type = ModelManager::ModelType::PPE;
    else {
        json resp;
        resp["cmd_id"] = cmd.cmd_id;
        resp["success"] = false;
        resp["error"] = "Invalid model_type: " + model_name;
        if (on_response) on_response(resp);
        return;
    }

    auto on_result = [this, cmd, on_response](bool success, const std::string& message) {
        json resp = createResponse(cmd, CommandStatus::SUCCESS, success, message);
        if (on_response) on_response(resp);
        sendResult(cmd.cmd_id, success, success ? ErrorCode::SUCCESS : ErrorCode::MODEL_LOAD_FAILED, message);
    };

    model_mgr_->rollbackModel(model_type, on_result);
}

// ============================================================================
// 处理模型信息查询
// ============================================================================
void CommandHandler::handleModelGetInfo(const json& payload, const Command& cmd, ResponseCallback on_response) {
    json resp = createResponse(cmd, CommandStatus::SUCCESS, true, "");
    json models = json::array();

    for (const auto& info : model_mgr_->getAllModels()) {
        json m;
        m["name"] = info.name;
        m["display_name"] = info.display_name;
        m["version"] = info.version;
        m["file_path"] = info.file_path;
        m["sha256"] = info.sha256;
        m["is_loaded"] = info.is_loaded;
        m["file_size"] = info.file_size;
        models.push_back(m);
    }

    resp["models"] = models;
    if (on_response) on_response(resp);
}

// ============================================================================
// 处理标签更新
// ============================================================================
void CommandHandler::handleLabelUpdate(const json& payload, const Command& cmd, ResponseCallback on_response) {
    std::string model_type = payload.value("model_type", "");

    auto on_result = [this, cmd, on_response](bool success, const std::string& message) {
        json resp = createResponse(cmd, CommandStatus::SUCCESS, success, message);
        if (on_response) on_response(resp);
        sendResult(cmd.cmd_id, success, success ? ErrorCode::SUCCESS : ErrorCode::CONFIG_INVALID, message);
    };

    if (payload.contains("labels")) {
        std::vector<LabelManager::LabelItem> items;
        try {
            json labels = payload["labels"];
            for (const auto& item : labels) {
                LabelManager::LabelItem li;
                li.id = item.value("id", 0);
                li.name = item.value("name", "");
                li.chinese = item.value("chinese", "");
                items.push_back(li);
            }
        } catch (...) {
            json resp;
            resp["cmd_id"] = cmd.cmd_id;
            resp["success"] = false;
            resp["error"] = "Invalid labels format";
            if (on_response) on_response(resp);
            return;
        }
        label_mgr_->updateLabels(model_type, items, on_result);
    } else if (payload.contains("labels_text")) {
        label_mgr_->updateLabelsFromText(model_type, payload["labels_text"], on_result);
    } else {
        json resp;
        resp["cmd_id"] = cmd.cmd_id;
        resp["success"] = false;
        resp["error"] = "Missing labels or labels_text in payload";
        if (on_response) on_response(resp);
    }
}

// ============================================================================
// 处理服务重启
// ============================================================================
void CommandHandler::handleRestartService(const json& payload, const Command& cmd, ResponseCallback on_response) {
    json resp = createResponse(cmd, CommandStatus::SUCCESS, true, "Service restart scheduled");

    if (on_response) on_response(resp);
    sendResult(cmd.cmd_id, true, ErrorCode::SUCCESS, "Service restart scheduled");

    // 延迟执行重启
    std::thread([this]() {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        if (restart_service_) {
            restart_service_();
        }
    }).detach();
}

// ============================================================================
// 处理设备重启
// ============================================================================
void CommandHandler::handleRebootDevice(const json& payload, const Command& cmd, ResponseCallback on_response) {
    json resp = createResponse(cmd, CommandStatus::SUCCESS, true, "Device reboot scheduled");

    if (on_response) on_response(resp);
    sendResult(cmd.cmd_id, true, ErrorCode::SUCCESS, "Device reboot scheduled");

    // 延迟执行重启
    std::thread([this]() {
        std::this_thread::sleep_for(std::chrono::seconds(3));
        if (reboot_device_) {
            reboot_device_();
        }
    }).detach();
}

// ============================================================================
// 处理诊断收集
// ============================================================================
void CommandHandler::handleCollectDiagnostics(const json& payload, const Command& cmd, ResponseCallback on_response) {
    DiagnosticsCollector collector;
    collector.initialize(Paths::kDiagnosticsDir, device_id_);

    auto on_result = [this, cmd, on_response](bool success, const std::string& output_path, const std::string& message) {
        json resp = createResponse(cmd, CommandStatus::SUCCESS, success, message);
        if (success) {
            resp["diagnostics_path"] = output_path;
        }
        if (on_response) on_response(resp);
        sendResult(cmd.cmd_id, success, success ? ErrorCode::SUCCESS : ErrorCode::INTERNAL_ERROR, message);
    };

    collector.collect(
        payload.value("include_logs", true),
        payload.value("include_config", true),
        payload.value("include_metrics", true),
        [this, cmd](int p, const std::string& s) { sendProgress(cmd.cmd_id, p, s); },
        on_result
    );
}

// ============================================================================
// 处理状态查询
// ============================================================================
void CommandHandler::handleGetStatus(const json& payload, const Command& cmd, ResponseCallback on_response) {
    json resp = createResponse(cmd, CommandStatus::SUCCESS, true, "");
    resp["status"] = getDeviceStatus();
    if (on_response) on_response(resp);
}

// ============================================================================
// 处理设备信息查询
// ============================================================================
void CommandHandler::handleGetDeviceInfo(const json& payload, const Command& cmd, ResponseCallback on_response) {
    json resp = createResponse(cmd, CommandStatus::SUCCESS, true, "");
    resp["info"] = getDeviceInfo();
    if (on_response) on_response(resp);
}

// ============================================================================
// 解析命令
// ============================================================================
bool CommandHandler::parseCommand(const json& json_cmd, Command& out_cmd) {
    try {
        out_cmd.cmd_id = json_cmd.value("cmd_id", generateCommandId());
        out_cmd.type = parseCommandType(json_cmd.value("cmd_type", ""));
        out_cmd.timestamp = json_cmd.value("timestamp", 0);
        out_cmd.timeout_ms = json_cmd.value("timeout_ms", 300000);
        out_cmd.checksum = json_cmd.value("checksum", "");
        out_cmd.signature = json_cmd.value("signature", "");

        if (json_cmd.contains("payload")) {
            if (json_cmd["payload"].is_object()) {
                out_cmd.payload_json = json_cmd["payload"].dump();
            } else {
                out_cmd.payload_json = json_cmd["payload"].get<std::string>();
            }
        }

        std::string priority_str = json_cmd.value("priority", "normal");
        if (priority_str == "low") out_cmd.priority = CommandPriority::LOW;
        else if (priority_str == "high") out_cmd.priority = CommandPriority::HIGH;
        else if (priority_str == "critical") out_cmd.priority = CommandPriority::CRITICAL;
        else out_cmd.priority = CommandPriority::NORMAL;

        return out_cmd.type != CommandType::UNKNOWN;
    } catch (const std::exception& e) {
        std::cerr << "CommandHandler: parse error: " << e.what() << std::endl;
        return false;
    }
}

// ============================================================================
// 创建响应
// ============================================================================
json CommandHandler::createResponse(const Command& cmd, CommandStatus status, bool success, const std::string& message) {
    json resp;
    resp["cmd_id"] = cmd.cmd_id;
    resp["cmd_type"] = commandTypeToString(cmd.type);
    resp["status"] = status == CommandStatus::SUCCESS ? "success" :
                     status == CommandStatus::FAILED ? "failed" : "in_progress";
    resp["success"] = success;
    resp["message"] = message;
    resp["timestamp"] = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    return resp;
}

// ============================================================================
// 记录命令结果
// ============================================================================
void CommandHandler::recordCommandResult(const CommandResult& result) {
    std::lock_guard<std::mutex> lock(history_mutex_);
    command_history_.push_back(result);

    // 限制历史大小
    while (command_history_.size() > max_history_size_) {
        command_history_.erase(command_history_.begin());
    }
}

// ============================================================================
// 生成命令ID
// ============================================================================
std::string CommandHandler::generateCommandId() const {
    static thread_local std::random_device rd;
    static thread_local std::mt19937 gen(rd());
    static thread_local std::uniform_int_distribution<> dis(0, 15);

    std::ostringstream oss;
    auto now = std::chrono::system_clock::now();
    auto timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    oss << std::hex << timestamp;

    for (int i = 0; i < 8; ++i) {
        oss << std::hex << dis(gen);
    }
    return oss.str();
}

// ============================================================================
// 获取运行时间
// ============================================================================
int64_t CommandHandler::getUptimeSeconds() const {
    std::ifstream uptime_file("/proc/uptime");
    if (uptime_file.is_open()) {
        double uptime;
        if (uptime_file >> uptime) {
            uptime_file.close();
            return static_cast<int64_t>(uptime);
        }
        uptime_file.close();
    }
    return 0;
}

// ============================================================================
// 生成Topic路径
// ============================================================================
std::string CommandHandler::makeTopicPath(const std::string& suffix) const {
    if (device_id_.empty()) {
        return "devices/unknown/" + suffix;
    }
    return "devices/" + device_id_ + "/" + suffix;
}

} // namespace remote
