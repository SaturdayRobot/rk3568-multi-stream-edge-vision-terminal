/**
 * @file sensor_config.cpp
 * @brief 传感器与特定任务配置解析与校验类实现 (SPC-001 / SPC-002 / SPC-005)
 *
 * 负责管理六路视频流的特定任务配置，包括：
 * - 从 INI 配置文件加载各摄像头的特定检测任务配置
 * - 配置验证（确保必填字段存在、值在合法范围内）
 * - 故障策略管理（任务失败时是否保留 Person/PPE 检测）
 */

#include "config/sensor_config.h"
#include <algorithm>  // std::max, std::clamp

namespace {

// ============================================================================
// trimString: 去除字符串首尾空白字符
// @param str 待处理的原始字符串
// @return 去除首尾空白后的字符串
//
// 实现：双指针法，从两端向中间收缩
// ============================================================================
static std::string trimString(const std::string& str) {
    auto start = str.find_first_not_of(" \t\n\r");  // 找到第一个非空白字符位置
    if (start == std::string::npos) return "";     // 全是空白，返回空字符串
    auto end = str.find_last_not_of(" \t\n\r");     // 找到最后一个非空白字符位置
    return str.substr(start, end - start + 1);      // 截取首尾之间的子串
}

}  // namespace

// ============================================================================
// SpecificTaskConfig::validate: 验证特定任务配置的合法性
// @param err_msg 错误消息输出参数，验证失败时填充具体错误信息
// @return true=配置合法, false=配置无效
//
// 验证规则：
// - enable=false 时无需验证（可省略其他字段）
// - enable=true 时必填字段：task_id, model_path, label_path, model_version
// - class_count, target_fps, deadline_ms 必须为正数
// - result_ttl_ms >= deadline_ms（结果有效期不能小于截止时间）
// - failure_policy 非空
// ============================================================================
bool SpecificTaskConfig::validate(std::string& err_msg) const {
    err_msg.clear();                            // 清空错误消息
    if (!enable) {                              // 如果未启用，无需验证
        return true;
    }

    // ---- 验证 task_id（任务唯一标识） ----
    if (trimString(task_id).empty()) {
        err_msg = "[" + section_name + "] task_id is required when enable=true";
        return false;
    }

    // ---- 验证 model_path（模型文件路径） ----
    if (trimString(model_path).empty()) {
        err_msg = "[" + section_name + "] model_path is required when enable=true";
        return false;
    }

    // ---- 验证 label_path（标签文件路径） ----
    if (trimString(label_path).empty()) {
        err_msg = "[" + section_name + "] label_path is required when enable=true";
        return false;
    }

    // ---- 验证 model_version（模型版本） ----
    if (trimString(model_version).empty()) {
        err_msg = "[" + section_name + "] model_version is required when enable=true";
        return false;
    }

    // ---- 验证 class_count（类别数量必须为正数） ----
    if (class_count <= 0) {
        err_msg = "[" + section_name + "] class_count must be > 0 when enable=true";
        return false;
    }

    // ---- 验证 target_fps（目标帧率必须为正数） ----
    if (target_fps <= 0) {
        err_msg = "[" + section_name + "] target_fps must be > 0 when enable=true";
        return false;
    }

    // ---- 验证 deadline_ms（推理截止时间必须为正数） ----
    if (deadline_ms <= 0) {
        err_msg = "[" + section_name + "] deadline_ms must be > 0 when enable=true";
        return false;
    }

    // ---- 验证 result_ttl_ms（结果有效期必须 >= 截止时间） ----
    // 确保结果在截止时间之后仍然有效，避免过期结果被丢弃
    if (result_ttl_ms < deadline_ms) {
        err_msg = "[" + section_name + "] result_ttl_ms must be >= deadline_ms ("
                + std::to_string(result_ttl_ms) + " < " + std::to_string(deadline_ms) + ")";
        return false;
    }

    // ---- 验证 failure_policy（故障处理策略必须非空） ----
    if (trimString(failure_policy).empty()) {
        err_msg = "[" + section_name + "] failure_policy is required when enable=true";
        return false;
    }

    return true;  // 所有验证通过
}

// ============================================================================
// SpecificTaskConfig::shouldKeepPersonPpeOnFailure: 判断故障时是否保留 Person/PPE 检测
// @return true=保留 Person/PPE, false=不保留
//
// 故障策略说明：
// - "keep_person_ppe" 或 "default": 保留 Person/PPE 检测（默认行为）
// - "drop_all": 丢弃所有检测结果
// - "": 空策略视为保留 Person/PPE（向后兼容）
// ============================================================================
bool SpecificTaskConfig::shouldKeepPersonPpeOnFailure() const {
    std::string policy = trimString(failure_policy);  // 去除首尾空白
    return policy.empty() || policy == "keep_person_ppe" || policy == "default";
}

// ============================================================================
// SensorConfig::getSupportedTaskDefinitions: 获取支持的特定任务定义列表
// @return section 名称到 stream 名称的映射数组
//
// 支持的摄像头配置节：
// - specific_task_camera1 -> camera1
// - specific_task_camera2 -> camera2
// - specific_task_camera3 -> camera3
// - specific_task_camera4 -> camera4
// - specific_task_camera5 -> camera5
// - specific_task_imx415 -> imx415
// ============================================================================
const std::vector<std::pair<std::string, std::string>>& SensorConfig::getSupportedTaskDefinitions() {
    static const std::vector<std::pair<std::string, std::string>> sections = {
        {"specific_task_camera1", "camera1"},  // 摄像头1的特定任务配置
        {"specific_task_camera2", "camera2"},  // 摄像头2的特定任务配置
        {"specific_task_camera3", "camera3"},  // 摄像头3的特定任务配置
        {"specific_task_camera4", "camera4"},  // 摄像头4的特定任务配置
        {"specific_task_camera5", "camera5"},  // 摄像头5的特定任务配置
        {"specific_task_imx415", "imx415"}    // IMX415摄像头的特定任务配置
    };
    return sections;
}

// ============================================================================
// SensorConfig::load: 从文件加载传感器配置
// @param ini_path INI 配置文件路径
// @return true=加载成功, false=加载失败（文件不存在或格式错误）
// ============================================================================
bool SensorConfig::load(const std::string& ini_path) {
    IniConfig ini;                               // 创建 INI 配置解析器
    if (!ini.load(ini_path)) {                   // 尝试加载配置文件
        return false;                            // 加载失败返回 false
    }
    return loadFromIni(ini);                    // 委托给 INI 对象版本处理
}

// ============================================================================
// SensorConfig::loadFromIni: 从已解析的 INI 对象加载配置
// @param ini 已解析的 INI 配置对象
// @return true=加载成功（始终返回 true，除非 INI 解析失败）
//
// 加载流程：
// 1. 清空现有配置和索引映射
// 2. 遍历所有支持的摄像头配置节
// 3. 调用 parseSpecificTask 解析每个节
// ============================================================================
bool SensorConfig::loadFromIni(const IniConfig& ini) {
    specific_tasks_.clear();                     // 清空特定任务列表
    name_to_index_.clear();                      // 清空名称到索引的映射

    const auto& sections = getSupportedTaskDefinitions();  // 获取支持的配置节列表
    for (const auto& [section, stream] : sections) {       // 遍历每个配置节
        parseSpecificTask(ini, section, stream);             // 解析该节的配置
    }

    return true;                                 // 加载成功
}

// ============================================================================
// SensorConfig::parseSpecificTask: 解析单个摄像头的特定任务配置
// @param ini INI 配置解析器
// @param section 配置节名称（如 "specific_task_camera1"）
// @param stream 流名称（如 "camera1"）
//
// 解析的配置项：
// - enable: 是否启用该特定任务
// - task_id: 任务唯一标识（默认 = stream + "_specific"）
// - task_type: 任务类型（如 "detection"，默认）
// - model_path: RKNN 模型文件路径
// - label_path: 标签文件路径
// - model_version: 模型版本字符串
// - class_count: 检测类别数量
// - target_fps: 目标推理帧率
// - confidence: 置信度阈值（默认 0.50）
// - nms_iou: NMS IoU 阈值（默认 0.45）
// - deadline_ms: 推理截止时间（毫秒）
// - result_ttl_ms: 结果有效期（毫秒）
// - priority: 任务优先级
// - failure_policy: 故障处理策略（默认 "keep_person_ppe"）
// ============================================================================
void SensorConfig::parseSpecificTask(const IniConfig& ini, const std::string& section, const std::string& stream) {
    SpecificTaskConfig cfg;                      // 创建配置对象
    cfg.section_name = section;                   // 保存配置节名称
    cfg.stream_name = stream;                    // 保存流名称

    // ---- 基本开关与标识 ----
    cfg.enable = ini.getBool(section, "enable", false);         // 是否启用该任务
    cfg.task_id = ini.getString(section, "task_id", stream + "_specific");  // 任务ID
    cfg.task_type = ini.getString(section, "task_type", "detection");         // 任务类型

    // ---- 模型与标签文件路径 ----
    cfg.model_path = ini.getString(section, "model_path", "");    // RKNN 模型文件路径
    cfg.label_path = ini.getString(section, "label_path", "");    // 标签文件路径
    cfg.model_version = ini.getString(section, "model_version", "");  // 模型版本

    // ---- 检测参数 ----
    cfg.class_count = ini.getInt(section, "class_count", 0);      // 检测类别数量
    cfg.target_fps = ini.getInt(section, "target_fps", 1);       // 目标帧率
    cfg.confidence = ini.getDouble(section, "confidence", 0.50);  // 置信度阈值
    cfg.nms_iou = ini.getDouble(section, "nms_iou", 0.45);       // NMS IoU 阈值

    // ---- 时序参数 ----
    cfg.deadline_ms = ini.getInt(section, "deadline_ms", 500);   // 推理截止时间（毫秒）
    cfg.result_ttl_ms = ini.getInt(section, "result_ttl_ms", 1000);  // 结果有效期（毫秒）

    // ---- 优先级与故障策略 ----
    cfg.priority = ini.getString(section, "priority", "normal");  // 任务优先级

    // 故障策略：读取配置值，空则使用默认值 "keep_person_ppe"
    std::string policy = ini.getString(section, "failure_policy", "keep_person_ppe");
    if (trimString(policy).empty()) {                 // 如果配置值为空
        policy = "keep_person_ppe";                    // 使用默认值
    }
    cfg.failure_policy = policy;                       // 保存故障策略

    // ---- 保存到列表和索引映射 ----
    size_t idx = specific_tasks_.size();               // 当前索引 = 列表当前大小
    specific_tasks_.push_back(cfg);                    // 添加到任务列表
    name_to_index_[section] = idx;                    // 节名 -> 索引映射
    name_to_index_[stream] = idx;                     // 流名 -> 索引映射
}

// ============================================================================
// SensorConfig::getSpecificTaskConfig: 获取指定摄像头的特定任务配置
// @param stream_or_section 流名称或配置节名称
// @param out_config 输出参数，填充找到的配置
// @return true=找到配置, false=未找到
//
// 支持通过以下方式查询：
// - 配置节名称：如 "specific_task_camera1"
// - 流名称：如 "camera1", "imx415"
// ============================================================================
bool SensorConfig::getSpecificTaskConfig(const std::string& stream_or_section, SpecificTaskConfig& out_config) const {
    auto it = name_to_index_.find(stream_or_section);  // 查找名称到索引的映射
    if (it != name_to_index_.end()) {                  // 找到映射
        out_config = specific_tasks_[it->second];       // 获取对应配置
        return true;                                    // 返回成功
    }
    return false;                                      // 未找到配置
}

// ============================================================================
// SensorConfig::validateAll: 验证所有已加载的特定任务配置
// @param err_msg 错误消息输出参数
// @return true=全部合法, false=至少一个配置无效
//
// 遍历所有已加载的配置，逐个调用 validate() 验证
// 错误消息格式：多个错误用 "; " 分隔
// ============================================================================
bool SensorConfig::validateAll(std::string& err_msg) const {
    err_msg.clear();                            // 清空错误消息
    bool all_valid = true;                      // 假设全部有效
    for (const auto& cfg : specific_tasks_) {    // 遍历所有任务配置
        std::string task_err;                   // 单个任务的错误消息
        if (!cfg.validate(task_err)) {           // 验证该配置
            if (!err_msg.empty()) {              // 如果已有错误消息
                err_msg += "; ";                // 添加分隔符
            }
            err_msg += task_err;                // 追加错误消息
            all_valid = false;                  // 标记有配置无效
        }
    }
    return all_valid;                           // 返回验证结果
}

// ============================================================================
// SensorConfig::isPersonPpeProtectedOnFailure: 判断指定摄像头故障时是否保护 Person/PPE
// @param stream_or_section 流名称或配置节名称
// @return true=保护 Person/PPE（默认行为）, false=不保护
//
// 用于特定任务失败时决定是否保留核心的 Person/PPE 检测结果
// ============================================================================
bool SensorConfig::isPersonPpeProtectedOnFailure(const std::string& stream_or_section) const {
    SpecificTaskConfig cfg;                      // 创建临时配置对象
    if (getSpecificTaskConfig(stream_or_section, cfg)) {  // 尝试获取配置
        return cfg.shouldKeepPersonPpeOnFailure();        // 查询故障策略
    }
    return true;  // 默认返回 true：隔离执行时默认保护 Person/PPE
}
