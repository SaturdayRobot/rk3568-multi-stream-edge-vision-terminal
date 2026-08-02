#include "remote/command/command_handler.h"
#include "remote/paths.h"
#include "remote/diagnostics/diagnostics_collector.h"

#include <fstream>
#include <sstream>
#include <iostream>
#include <chrono>
#include <random>
#include <iomanip>
#include <utility>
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
    : config_mgr_(config_mgr)  // 配置管理器指针，用于配置更新/回滚
    , model_mgr_(model_mgr)  // 模型管理器指针，用于模型更新/回滚
    , label_mgr_(label_mgr)  // 标签管理器指针，用于标签更新
    , running_(true) {  // 标记处理器运行状态
}

// ============================================================================
// 析构函数
// ============================================================================
CommandHandler::~CommandHandler() {
    running_ = false;  // 标记停止运行，让后台线程退出
}

// ============================================================================
// 设置回调函数
// ============================================================================
void CommandHandler::setMqttPublishCallback(MqttPublishCallback callback) {
    mqtt_publish_ = callback;  // 设置MQTT发布回调，用于发送进度/结果消息
}

void CommandHandler::setRestartServiceCallback(RestartServiceCallback callback) {
    restart_service_ = callback;  // 设置服务重启回调，用于执行服务重启
}

void CommandHandler::setRebootCallback(RebootCallback callback) {
    reboot_device_ = callback;  // 设置设备重启回调，用于执行设备重启
}

void CommandHandler::setCommandVerifier(std::unique_ptr<CommandVerifier> verifier) {
    command_verifier_ = std::move(verifier);  // 设置命令验证器，启用命令签名验证
}

// ============================================================================
// 设置设备信息
// ============================================================================
void CommandHandler::setDeviceInfo(const std::string& device_id, const std::string& app_version, const std::string& fw_version) {
    device_id_ = device_id;  // 设备唯一标识，用于MQTT Topic路由
    app_version_ = app_version;  // 应用版本号
    fw_version_ = fw_version;  // 固件版本号
}

// ============================================================================
// 处理命令 (JSON字符串)
// ============================================================================
void CommandHandler::handleCommand(const std::string& command_json, ResponseCallback on_response) {
    Command cmd;  // 内部命令结构
    json raw_command;
    try {
        raw_command = json::parse(command_json);  // 解析JSON命令字符串
    } catch (const std::exception& e) {
        json resp;
        resp["success"] = false;
        resp["error_code"] = static_cast<int>(ErrorCode::CONFIG_INVALID);  // JSON解析失败
        resp["error"] = std::string("Invalid command JSON: ") + e.what();
        if (on_response) on_response(resp);  // 返回解析错误响应
        return;
    }

    if (command_verifier_) {  // 如果配置了命令验证器
        auto verification = command_verifier_->verifyAndRecord(raw_command);  // 验证命令签名和重放
        if (!verification.accepted) {  // 验证未通过
            json resp;
            resp["cmd_id"] = verification.cmd_id;  // 回传命令ID便于追踪
            resp["success"] = false;
            resp["error_code"] = static_cast<int>(
                verification.duplicate ? ErrorCode::CONFIG_INVALID : ErrorCode::AUTH_FAILED);  // 重复命令 vs 认证失败
            resp["error"] = verification.message;
            resp["verification_error"] = verification.error_code;  // 详细错误码
            resp["duplicate"] = verification.duplicate;  // 是否为重复命令
            resp["timestamp"] = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();  // 响应时间戳
            if (on_response) on_response(resp);
            return;
        }
    }

    if (!parseCommand(raw_command, cmd)) {  // 解析命令类型和参数
        json resp;
        resp["success"] = false;
        resp["error_code"] = static_cast<int>(ErrorCode::CONFIG_INVALID);  // 命令格式错误
        resp["error"] = "Invalid command format";
        if (on_response) on_response(resp);
        return;
    }
    handleCommand(cmd, on_response);  // 分发到具体处理函数
}

// ============================================================================
// 处理命令
// ============================================================================
void CommandHandler::handleCommand(const Command& command, ResponseCallback on_response) {
    std::cout << "CommandHandler: received command " << commandTypeToString(command.type)
              << " (id=" << command.cmd_id << ")" << std::endl;  // 打印命令日志

    json payload;
    if (!command.payload_json.empty()) {  // 如果有payload内容
        try {
            payload = json::parse(command.payload_json);  // 解析payload为JSON对象
        } catch (const std::exception& e) {
            json resp;
            resp["cmd_id"] = command.cmd_id;
            resp["success"] = false;
            resp["error"] = std::string("Invalid payload JSON: ") + e.what();  // Payload解析失败
            if (on_response) on_response(resp);
            return;
        }
    }

    switch (command.type) {  // 根据命令类型分发到不同处理函数
        case CommandType::CONFIG_UPDATE:
            handleConfigUpdate(payload, command, on_response);  // 配置更新
            break;
        case CommandType::CONFIG_GET:
            handleConfigGet(payload, command, on_response);  // 配置查询
            break;
        case CommandType::CONFIG_ROLLBACK:
            handleConfigRollback(payload, command, on_response);  // 配置回滚
            break;
        case CommandType::MODEL_UPDATE:
            handleModelUpdate(payload, command, on_response);  // 模型更新
            break;
        case CommandType::MODEL_ROLLBACK:
            handleModelRollback(payload, command, on_response);  // 模型回滚
            break;
        case CommandType::MODEL_GET_INFO:
            handleModelGetInfo(payload, command, on_response);  // 模型信息查询
            break;
        case CommandType::LABEL_UPDATE:
            handleLabelUpdate(payload, command, on_response);  // 标签更新
            break;
        case CommandType::RESTART_SERVICE:
            handleRestartService(payload, command, on_response);  // 服务重启
            break;
        case CommandType::REBOOT_DEVICE:
            handleRebootDevice(payload, command, on_response);  // 设备重启
            break;
        case CommandType::COLLECT_DIAGNOSTICS:
            handleCollectDiagnostics(payload, command, on_response);  // 诊断收集
            break;
        case CommandType::GET_STATUS:
            handleGetStatus(payload, command, on_response);  // 状态查询
            break;
        case CommandType::GET_DEVICE_INFO:
            handleGetDeviceInfo(payload, command, on_response);  // 设备信息查询
            break;
        default:
            json resp;
            resp["cmd_id"] = command.cmd_id;
            resp["success"] = false;
            resp["error"] = "Unknown command type";  // 未知命令类型
            if (on_response) on_response(resp);
            break;
    }
}

// ============================================================================
// 发送进度
// ============================================================================
void CommandHandler::sendProgress(const std::string& cmd_id, int percent, const std::string& status) {
    std::string topic = makeTopicPath("ota/progress/" + cmd_id);  // 构造进度主题路径
    sendProgressToTopic(cmd_id, topic, percent, status);
}

void CommandHandler::sendProgressToTopic(const std::string& cmd_id, const std::string& topic, int percent, const std::string& status) {
    if (!mqtt_publish_) return;  // 没有配置MQTT发布回调时直接返回

    json msg;  // 构造进度消息
    msg["cmd_id"] = cmd_id;  // 命令ID
    msg["type"] = "progress";  // 消息类型标记
    msg["percent"] = percent;  // 完成百分比
    msg["status"] = status;  // 状态描述
    msg["timestamp"] = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();  // 发送时间戳

    mqtt_publish_(topic, msg.dump(), 1, false);  // 发布MQTT消息（QoS=1, retain=false）
}

// ============================================================================
// 发送结果
// ============================================================================
void CommandHandler::sendResult(const std::string& cmd_id, bool success, ErrorCode code, const std::string& message) {
    std::string topic = makeTopicPath("ota/result/" + cmd_id);  // 构造结果主题路径
    sendResultToTopic(cmd_id, topic, success, code, message);
}

void CommandHandler::sendResultToTopic(const std::string& cmd_id, const std::string& topic, bool success, ErrorCode code, const std::string& message) {
    if (!mqtt_publish_) return;  // 没有配置MQTT发布回调时直接返回

    json msg;  // 构造结果消息
    msg["cmd_id"] = cmd_id;  // 命令ID
    msg["type"] = "result";  // 消息类型标记
    msg["success"] = success;  // 是否成功
    msg["error_code"] = static_cast<int>(code);  // 错误码
    msg["error_message"] = message;  // 错误消息
    msg["timestamp"] = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();  // 发送时间戳

    mqtt_publish_(topic, msg.dump(), 1, false);  // 发布MQTT消息（QoS=1, retain=false）

    // 记录结果
    CommandResult result;  // 创建命令结果记录
    result.cmd_id = cmd_id;  // 命令ID
    result.status = success ? CommandStatus::SUCCESS : CommandStatus::FAILED;  // 命令状态
    result.error_code = code;  // 错误码
    result.error_message = message;  // 错误消息
    result.completed_at = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();  // 完成时间
    recordCommandResult(result);  // 记录到命令历史
}

// ============================================================================
// 获取待处理命令数量
// ============================================================================
size_t CommandHandler::pendingCommandCount() const {
    std::lock_guard<std::mutex> lock(history_mutex_);  // 加锁保护命令历史
    size_t pending = 0;
    for (const auto& r : command_history_) {  // 遍历历史记录
        if (r.status == CommandStatus::IN_PROGRESS || r.status == CommandStatus::PENDING) {
            pending++;  // 统计待处理和进行中的命令
        }
    }
    return pending;
}

// ============================================================================
// 获取命令历史
// ============================================================================
std::vector<CommandResult> CommandHandler::getCommandHistory(size_t max_count) const {
    std::lock_guard<std::mutex> lock(history_mutex_);  // 加锁保护命令历史
    if (command_history_.size() <= max_count) {
        return command_history_;  // 历史记录少于限制时直接返回全部
    }
    return std::vector<CommandResult>(
        command_history_.end() - max_count,  // 从末尾向前取max_count条
        command_history_.end()
    );
}

// ============================================================================
// 取消命令
// ============================================================================
bool CommandHandler::cancelCommand(const std::string& cmd_id) {
    std::lock_guard<std::mutex> lock(history_mutex_);  // 加锁保护命令历史
    for (auto& result : command_history_) {  // 遍历查找目标命令
        if (result.cmd_id == cmd_id) {
            if (result.status == CommandStatus::PENDING || result.status == CommandStatus::IN_PROGRESS) {
                result.status = CommandStatus::CANCELLED;  // 只能取消待处理或进行中的命令
                return true;
            }
            return false;  // 已完成或已取消的命令无法再次取消
        }
    }
    return false;  // 命令不存在
}

// ============================================================================
// 获取设备状态
// ============================================================================
json CommandHandler::getDeviceStatus() const {
    json status;
    status["device_id"] = device_id_;  // 设备ID
    status["timestamp"] = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();  // 状态查询时间戳

    // 版本信息
    status["version"]["app"] = app_version_;  // 应用版本
    status["version"]["fw"] = fw_version_;  // 固件版本

    // 配置哈希
    if (config_mgr_) {
        status["config_hash"] = config_mgr_->getCurrentConfigHash();  // 当前配置哈希值
        status["config_requires_restart"] = config_mgr_->requiresRestart();  // 配置是否需要重启生效
    }

    // 模型信息
    if (model_mgr_) {
        json models = json::array();  // 模型列表数组
        for (const auto& info : model_mgr_->getAllModels()) {  // 遍历所有模型
            json m;
            m["name"] = info.name;  // 模型名称
            m["version"] = info.version;  // 模型版本
            m["loaded"] = info.is_loaded;  // 是否已加载
            models.push_back(m);
        }
        status["models"] = models;
    }

    // 系统状态
    status["uptime_sec"] = getUptimeSeconds();  // 系统运行时间（秒）

    return status;
}

// ============================================================================
// 获取设备信息
// ============================================================================
json CommandHandler::getDeviceInfo() const {
    json info;
    info["device_id"] = device_id_;  // 设备ID
    info["app_version"] = app_version_;  // 应用版本
    info["fw_version"] = fw_version_;  // 固件版本
    info["platform"] = "rk3568";  // 硬件平台
    info["timestamp"] = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();  // 查询时间戳

    // 系统信息
    std::ifstream cpuinfo("/proc/cpuinfo");  // 读取CPU信息
    if (cpuinfo.is_open()) {
        std::stringstream buffer;
        buffer << cpuinfo.rdbuf();  // 读取文件全部内容
        std::string content = buffer.str();
        if (content.find("rk3568") != std::string::npos) {  // 检测是否为RK3568芯片
            info["hardware"] = "Rockchip RK3568";
        }
        cpuinfo.close();
    }

    // 内存信息
    std::ifstream meminfo("/proc/meminfo");  // 读取内存信息
    if (meminfo.is_open()) {
        std::string line;
        long total = 0, available = 0;  // total: 总内存, available: 可用内存
        while (std::getline(meminfo, line)) {
            if (line.compare(0, 9, "MemTotal:") == 0) {  // 匹配MemTotal行
                sscanf(line.c_str(), "MemTotal: %ld kB", &total);  // 解析总内存
            } else if (line.compare(0, 13, "MemAvailable:") == 0) {  // 匹配MemAvailable行
                sscanf(line.c_str(), "MemAvailable: %ld kB", &available);  // 解析可用内存
            }
        }
        info["memory"]["total_mb"] = total / 1024;  // 转换为MB
        info["memory"]["available_mb"] = available / 1024;
        meminfo.close();
    }

    // 磁盘信息
    struct statfs fs;
    if (statfs("/userdata", &fs) == 0) {  // 获取/userdata分区磁盘信息
        info["disk"]["total_mb"] = (fs.f_blocks * fs.f_frsize) / (1024 * 1024);  // 总磁盘空间
        info["disk"]["available_mb"] = (fs.f_bavail * fs.f_frsize) / (1024 * 1024);  // 可用磁盘空间
    }

    return info;
}

// ============================================================================
// 处理配置更新
// ============================================================================
void CommandHandler::handleConfigUpdate(const json& payload, const Command& cmd, ResponseCallback on_response) {
    auto on_result = [this, cmd, on_response](bool success, const std::string& message) {  // 回调lambda：处理配置更新结果
        json resp = createResponse(cmd, CommandStatus::SUCCESS, success, message);
        if (on_response) on_response(resp);  // 发送同步响应
        sendResult(cmd.cmd_id, success, success ? ErrorCode::SUCCESS : ErrorCode::CONFIG_INVALID, message);  // 发送异步结果
    };

    if (payload.contains("url")) {  // 支持URL方式更新配置
        config_mgr_->applyConfigFromUrl(
            payload["url"],  // 配置文件URL
            payload.value("sha256", ""),  // SHA256校验值（可选）
            payload.value("version", ""),  // 配置版本号（可选）
            [this, cmd](int p, const std::string& s) { sendProgress(cmd.cmd_id, p, s); },  // 进度回调
            on_result  // 完成回调
        );
    } else if (payload.contains("content")) {  // 支持直接内容方式更新配置
        config_mgr_->applyConfig(
            payload["content"],  // 配置文件内容
            payload.value("sha256", ""),  // SHA256校验值（可选）
            payload.value("version", ""),  // 配置版本号（可选）
            payload.value("changelog", ""),  // 变更日志（可选）
            [this, cmd](int p, const std::string& s) { sendProgress(cmd.cmd_id, p, s); },  // 进度回调
            on_result  // 完成回调
        );
    } else {
        json resp;
        resp["cmd_id"] = cmd.cmd_id;
        resp["success"] = false;
        resp["error"] = "Missing url or content in payload";  // 缺少必要参数
        if (on_response) on_response(resp);
    }
}

// ============================================================================
// 处理配置获取
// ============================================================================
void CommandHandler::handleConfigGet(const json& payload, const Command& cmd, ResponseCallback on_response) {
    json resp = createResponse(cmd, CommandStatus::SUCCESS, true, "");
    resp["config_hash"] = config_mgr_->getCurrentConfigHash();  // 当前配置哈希
    resp["config_version"] = config_mgr_->getCurrentVersion();  // 当前配置版本
    resp["config_path"] = config_mgr_->getConfigFilePath();  // 配置文件路径
    resp["requires_restart"] = config_mgr_->requiresRestart();  // 是否需要重启生效

    if (payload.value("include_content", false)) {  // 如果请求包含配置文件内容
        std::ifstream ifs(config_mgr_->getConfigFilePath());  // 打开配置文件
        if (ifs.is_open()) {
            std::stringstream buffer;
            buffer << ifs.rdbuf();  // 读取文件内容
            resp["config_content"] = buffer.str();  // 添加到响应
            ifs.close();
        }
    }

    if (on_response) on_response(resp);
}

// ============================================================================
// 处理配置回滚
// ============================================================================
void CommandHandler::handleConfigRollback(const json& payload, const Command& cmd, ResponseCallback on_response) {
    auto on_result = [this, cmd, on_response](bool success, const std::string& message) {  // 回调lambda
        json resp = createResponse(cmd, CommandStatus::SUCCESS, success, message);
        if (on_response) on_response(resp);
        sendResult(cmd.cmd_id, success, success ? ErrorCode::SUCCESS : ErrorCode::CONFIG_RESTORE_FAILED, message);
    };

    config_mgr_->rollback(payload.value("version", ""), on_result);  // 回滚到指定版本（空字符串使用默认值）
}

// ============================================================================
// 处理模型更新
// ============================================================================
void CommandHandler::handleModelUpdate(const json& payload, const Command& cmd, ResponseCallback on_response) {
    std::string model_name = payload.value("model_type", "");  // 从payload获取模型类型名称
    ModelManager::ModelType model_type;

    if (model_name == "coco") model_type = ModelManager::ModelType::COCO;  // COCO目标检测模型
    else if (model_name == "fire") model_type = ModelManager::ModelType::FIRE;  // 火焰检测模型
    else if (model_name == "ppe") model_type = ModelManager::ModelType::PPE;  // 安全帽/防护服检测模型
    else {
        json resp;
        resp["cmd_id"] = cmd.cmd_id;
        resp["success"] = false;
        resp["error"] = "Invalid model_type: " + model_name;  // 无效的模型类型
        if (on_response) on_response(resp);
        return;
    }

    auto on_result = [this, cmd, on_response](bool success, const std::string& message) {  // 结果回调lambda
        json resp = createResponse(cmd, CommandStatus::SUCCESS, success, message);
        if (on_response) on_response(resp);
        sendResult(cmd.cmd_id, success, success ? ErrorCode::SUCCESS : ErrorCode::MODEL_LOAD_FAILED, message);
    };

    ModelManager::Manifest manifest;  // 模型清单（包含元数据）
    if (payload.contains("manifest")) {
        // 解析 manifest
        try {
            json m = payload["manifest"];  // 获取manifest对象
            manifest.name = m.value("name", "");  // 模型名称
            manifest.version = m.value("version", "");  // 模型版本
            manifest.sha256 = m.value("sha256", "");  // 文件校验值
            manifest.target_platform = m.value("target_platform", "");  // 目标平台
        } catch (...) {}  // 忽略解析错误，使用默认值
    }

    model_mgr_->updateModel(
        model_type,  // 模型类型
        payload.value("url", ""),  // 模型文件URL
        payload.value("sha256", ""),  // 文件校验值
        &manifest,  // 模型清单（可为nullptr）
        payload.value("apply_mode", "hot_swap"),  // 应用模式（默认热更新）
        [this, cmd](int p, const std::string& s) { sendProgress(cmd.cmd_id, p, s); },  // 进度回调
        on_result  // 完成回调
    );
}

// ============================================================================
// 处理模型回滚
// ============================================================================
void CommandHandler::handleModelRollback(const json& payload, const Command& cmd, ResponseCallback on_response) {
    std::string model_name = payload.value("model_type", "");  // 从payload获取模型类型名称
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

    model_mgr_->rollbackModel(model_type, on_result);  // 回滚到上一个有效版本
}

// ============================================================================
// 处理模型信息查询
// ============================================================================
void CommandHandler::handleModelGetInfo(const json& payload, const Command& cmd, ResponseCallback on_response) {
    json resp = createResponse(cmd, CommandStatus::SUCCESS, true, "");
    json models = json::array();  // 模型列表数组

    for (const auto& info : model_mgr_->getAllModels()) {  // 遍历所有模型信息
        json m;
        m["name"] = info.name;  // 模型名称
        m["display_name"] = info.display_name;  // 显示名称
        m["version"] = info.version;  // 版本号
        m["file_path"] = info.file_path;  // 文件路径
        m["sha256"] = info.sha256;  // 校验值
        m["is_loaded"] = info.is_loaded;  // 是否已加载到NPU
        m["file_size"] = info.file_size;  // 文件大小
        models.push_back(m);
    }

    resp["models"] = models;
    if (on_response) on_response(resp);
}

// ============================================================================
// 处理标签更新
// ============================================================================
void CommandHandler::handleLabelUpdate(const json& payload, const Command& cmd, ResponseCallback on_response) {
    std::string model_type = payload.value("model_type", "");  // 目标模型类型

    auto on_result = [this, cmd, on_response](bool success, const std::string& message) {  // 结果回调lambda
        json resp = createResponse(cmd, CommandStatus::SUCCESS, success, message);
        if (on_response) on_response(resp);
        sendResult(cmd.cmd_id, success, success ? ErrorCode::SUCCESS : ErrorCode::CONFIG_INVALID, message);
    };

    if (payload.contains("labels")) {  // JSON数组格式的标签
        std::vector<LabelManager::LabelItem> items;  // 标签项列表
        try {
            json labels = payload["labels"];  // 获取标签数组
            for (const auto& item : labels) {  // 遍历每个标签项
                LabelManager::LabelItem li;
                li.id = item.value("id", 0);  // 标签ID
                li.name = item.value("name", "");  // 标签名称（英文）
                li.chinese = item.value("chinese", "");  // 标签中文名
                items.push_back(li);
            }
        } catch (...) {
            json resp;
            resp["cmd_id"] = cmd.cmd_id;
            resp["success"] = false;
            resp["error"] = "Invalid labels format";  // 标签格式解析失败
            if (on_response) on_response(resp);
            return;
        }
        label_mgr_->updateLabels(model_type, items, on_result);  // 更新标签
    } else if (payload.contains("labels_text")) {  // 纯文本格式的标签（每行一个）
        label_mgr_->updateLabelsFromText(model_type, payload["labels_text"], on_result);  // 从文本更新标签
    } else {
        json resp;
        resp["cmd_id"] = cmd.cmd_id;
        resp["success"] = false;
        resp["error"] = "Missing labels or labels_text in payload";  // 缺少必要参数
        if (on_response) on_response(resp);
    }
}

// ============================================================================
// 处理服务重启
// ============================================================================
void CommandHandler::handleRestartService(const json& payload, const Command& cmd, ResponseCallback on_response) {
    json resp = createResponse(cmd, CommandStatus::SUCCESS, true, "Service restart scheduled");  // 创建成功响应

    if (on_response) on_response(resp);  // 发送同步响应
    sendResult(cmd.cmd_id, true, ErrorCode::SUCCESS, "Service restart scheduled");  // 发送异步结果

    // 延迟执行重启
    std::thread([this]() {  // 在后台线程中执行，避免阻塞
        std::this_thread::sleep_for(std::chrono::seconds(2));  // 等待2秒让响应发送完成
        if (restart_service_) {
            restart_service_();  // 调用服务重启回调
        }
    }).detach();  // 分离线程，独立运行
}

// ============================================================================
// 处理设备重启
// ============================================================================
void CommandHandler::handleRebootDevice(const json& payload, const Command& cmd, ResponseCallback on_response) {
    json resp = createResponse(cmd, CommandStatus::SUCCESS, true, "Device reboot scheduled");  // 创建成功响应

    if (on_response) on_response(resp);  // 发送同步响应
    sendResult(cmd.cmd_id, true, ErrorCode::SUCCESS, "Device reboot scheduled");  // 发送异步结果

    // 延迟执行重启
    std::thread([this]() {  // 在后台线程中执行
        std::this_thread::sleep_for(std::chrono::seconds(3));  // 等待3秒让响应发送完成（设备重启需要更长时间）
        if (reboot_device_) {
            reboot_device_();  // 调用设备重启回调
        }
    }).detach();  // 分离线程，独立运行
}

// ============================================================================
// 处理诊断收集
// ============================================================================
void CommandHandler::handleCollectDiagnostics(const json& payload, const Command& cmd, ResponseCallback on_response) {
    DiagnosticsCollector collector;  // 创建诊断收集器实例
    collector.initialize(Paths::kDiagnosticsDir, device_id_);  // 初始化收集器，指定输出目录和设备ID

    auto on_result = [this, cmd, on_response](bool success, const std::string& output_path, const std::string& message) {  // 结果回调
        json resp = createResponse(cmd, CommandStatus::SUCCESS, success, message);
        if (success) {
            resp["diagnostics_path"] = output_path;  // 成功后包含诊断文件路径
        }
        if (on_response) on_response(resp);
        sendResult(cmd.cmd_id, success, success ? ErrorCode::SUCCESS : ErrorCode::INTERNAL_ERROR, message);
    };

    collector.collect(
        payload.value("include_logs", true),  // 是否包含日志文件
        payload.value("include_config", true),  // 是否包含配置文件
        payload.value("include_metrics", true),  // 是否包含性能指标
        [this, cmd](int p, const std::string& s) { sendProgress(cmd.cmd_id, p, s); },  // 进度回调
        on_result  // 完成回调
    );
}

// ============================================================================
// 处理状态查询
// ============================================================================
void CommandHandler::handleGetStatus(const json& payload, const Command& cmd, ResponseCallback on_response) {
    json resp = createResponse(cmd, CommandStatus::SUCCESS, true, "");
    resp["status"] = getDeviceStatus();  // 获取完整设备状态
    if (on_response) on_response(resp);
}

// ============================================================================
// 处理设备信息查询
// ============================================================================
void CommandHandler::handleGetDeviceInfo(const json& payload, const Command& cmd, ResponseCallback on_response) {
    json resp = createResponse(cmd, CommandStatus::SUCCESS, true, "");
    resp["info"] = getDeviceInfo();  // 获取详细设备信息
    if (on_response) on_response(resp);
}

// ============================================================================
// 解析命令
// ============================================================================
bool CommandHandler::parseCommand(const json& json_cmd, Command& out_cmd) {
    try {
        out_cmd.cmd_id = json_cmd.value("cmd_id", generateCommandId());  // 命令ID，默认为自动生成
        out_cmd.type = parseCommandType(json_cmd.value("cmd_type", ""));  // 解析命令类型
        out_cmd.timestamp = json_cmd.value("timestamp", 0);  // 命令时间戳
        out_cmd.timeout_ms = json_cmd.value("timeout_ms", 300000);  // 超时时间（默认5分钟）
        out_cmd.checksum = json_cmd.value("checksum", "");  // 命令校验和
        out_cmd.signature = json_cmd.value("signature", "");  // 命令签名

        if (json_cmd.contains("payload")) {  // 如果有payload字段
            if (json_cmd["payload"].is_object()) {
                out_cmd.payload_json = json_cmd["payload"].dump();  // JSON对象转为字符串存储
            } else {
                out_cmd.payload_json = json_cmd["payload"].get<std::string>();  // 直接获取字符串
            }
        }

        std::string priority_str = json_cmd.value("priority", "normal");  // 优先级，默认为normal
        if (priority_str == "low") out_cmd.priority = CommandPriority::LOW;  // 低优先级
        else if (priority_str == "high") out_cmd.priority = CommandPriority::HIGH;  // 高优先级
        else if (priority_str == "critical") out_cmd.priority = CommandPriority::CRITICAL;  // 紧急优先级
        else out_cmd.priority = CommandPriority::NORMAL;  // 普通优先级

        return out_cmd.type != CommandType::UNKNOWN;  // 命令类型有效则返回成功
    } catch (const std::exception& e) {
        std::cerr << "CommandHandler: parse error: " << e.what() << std::endl;  // 解析异常日志
        return false;
    }
}

// ============================================================================
// 创建响应
// ============================================================================
json CommandHandler::createResponse(const Command& cmd, CommandStatus status, bool success, const std::string& message) {
    json resp;
    resp["cmd_id"] = cmd.cmd_id;  // 命令ID
    resp["cmd_type"] = commandTypeToString(cmd.type);  // 命令类型字符串
    resp["status"] = status == CommandStatus::SUCCESS ? "success" :  // 状态字符串
                     status == CommandStatus::FAILED ? "failed" : "in_progress";
    resp["success"] = success;  // 是否成功
    resp["message"] = message;  // 消息内容
    resp["timestamp"] = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();  // 响应时间戳
    return resp;
}

// ============================================================================
// 记录命令结果
// ============================================================================
void CommandHandler::recordCommandResult(const CommandResult& result) {
    std::lock_guard<std::mutex> lock(history_mutex_);  // 加锁保护命令历史
    command_history_.push_back(result);  // 添加新结果到历史

    // 限制历史大小
    while (command_history_.size() > max_history_size_) {  // 超过最大历史记录数
        command_history_.erase(command_history_.begin());  // 删除最早的记录
    }
}

// ============================================================================
// 生成命令ID
// ============================================================================
std::string CommandHandler::generateCommandId() const {
    static thread_local std::random_device rd;  // 随机设备（线程本地，避免竞争）
    static thread_local std::mt19937 gen(rd());  // Mersenne Twister伪随机数生成器
    static thread_local std::uniform_int_distribution<> dis(0, 15);  // 均匀分布[0,15]

    std::ostringstream oss;
    auto now = std::chrono::system_clock::now();  // 获取当前时间点
    auto timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();  // 毫秒时间戳
    oss << std::hex << timestamp;  // 时间戳转为十六进制

    for (int i = 0; i < 8; ++i) {  // 添加8个随机十六进制字符
        oss << std::hex << dis(gen);
    }
    return oss.str();  // 返回格式：时间戳+随机字符
}

// ============================================================================
// 获取运行时间
// ============================================================================
int64_t CommandHandler::getUptimeSeconds() const {
    std::ifstream uptime_file("/proc/uptime");  // 打开系统运行时间文件
    if (uptime_file.is_open()) {
        double uptime;
        if (uptime_file >> uptime) {  // 读取运行时间（秒，包含小数）
            uptime_file.close();
            return static_cast<int64_t>(uptime);  // 转为整数秒返回
        }
        uptime_file.close();
    }
    return 0;  // 读取失败返回0
}

// ============================================================================
// 生成Topic路径
// ============================================================================
std::string CommandHandler::makeTopicPath(const std::string& suffix) const {
    if (device_id_.empty()) {
        return "devices/unknown/" + suffix;  // 设备ID未知时使用unknown
    }
    return "devices/" + device_id_ + "/" + suffix;  // 格式：devices/{device_id}/{suffix}
}

} // namespace remote
