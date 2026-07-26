/**
 * @file sensor_config.cpp
 * @brief 传感器与特定任务配置解析与校验类实现 (SPC-001 / SPC-002 / SPC-005)
 */

#include "config/sensor_config.h"
#include <algorithm>

namespace {
    static std::string trimString(const std::string& str) {
        auto start = str.find_first_not_of(" \t\n\r");
        if (start == std::string::npos) return "";
        auto end = str.find_last_not_of(" \t\n\r");
        return str.substr(start, end - start + 1);
    }
}

bool SpecificTaskConfig::validate(std::string& err_msg) const {
    err_msg.clear();
    if (!enable) {
        return true;
    }

    if (trimString(task_id).empty()) {
        err_msg = "[" + section_name + "] task_id is required when enable=true";
        return false;
    }

    if (trimString(model_path).empty()) {
        err_msg = "[" + section_name + "] model_path is required when enable=true";
        return false;
    }

    if (trimString(label_path).empty()) {
        err_msg = "[" + section_name + "] label_path is required when enable=true";
        return false;
    }

    if (trimString(model_version).empty()) {
        err_msg = "[" + section_name + "] model_version is required when enable=true";
        return false;
    }

    if (class_count <= 0) {
        err_msg = "[" + section_name + "] class_count must be > 0 when enable=true";
        return false;
    }

    if (target_fps <= 0) {
        err_msg = "[" + section_name + "] target_fps must be > 0 when enable=true";
        return false;
    }

    if (deadline_ms <= 0) {
        err_msg = "[" + section_name + "] deadline_ms must be > 0 when enable=true";
        return false;
    }

    if (result_ttl_ms < deadline_ms) {
        err_msg = "[" + section_name + "] result_ttl_ms must be >= deadline_ms (" 
                + std::to_string(result_ttl_ms) + " < " + std::to_string(deadline_ms) + ")";
        return false;
    }

    if (trimString(failure_policy).empty()) {
        err_msg = "[" + section_name + "] failure_policy is required when enable=true";
        return false;
    }

    return true;
}

bool SpecificTaskConfig::shouldKeepPersonPpeOnFailure() const {
    std::string policy = trimString(failure_policy);
    return policy.empty() || policy == "keep_person_ppe" || policy == "default";
}

const std::vector<std::pair<std::string, std::string>>& SensorConfig::getSupportedTaskDefinitions() {
    static const std::vector<std::pair<std::string, std::string>> sections = {
        {"specific_task_camera1", "camera1"},
        {"specific_task_camera2", "camera2"},
        {"specific_task_camera3", "camera3"},
        {"specific_task_camera4", "camera4"},
        {"specific_task_camera5", "camera5"},
        {"specific_task_imx415", "imx415"}
    };
    return sections;
}

bool SensorConfig::load(const std::string& ini_path) {
    IniConfig ini;
    if (!ini.load(ini_path)) {
        return false;
    }
    return loadFromIni(ini);
}

bool SensorConfig::loadFromIni(const IniConfig& ini) {
    specific_tasks_.clear();
    name_to_index_.clear();

    const auto& sections = getSupportedTaskDefinitions();
    for (const auto& [section, stream] : sections) {
        parseSpecificTask(ini, section, stream);
    }

    return true;
}

void SensorConfig::parseSpecificTask(const IniConfig& ini, const std::string& section, const std::string& stream) {
    SpecificTaskConfig cfg;
    cfg.section_name = section;
    cfg.stream_name = stream;
    cfg.enable = ini.getBool(section, "enable", false);
    cfg.task_id = ini.getString(section, "task_id", stream + "_specific");
    cfg.task_type = ini.getString(section, "task_type", "detection");
    cfg.model_path = ini.getString(section, "model_path", "");
    cfg.label_path = ini.getString(section, "label_path", "");
    cfg.model_version = ini.getString(section, "model_version", "");
    cfg.class_count = ini.getInt(section, "class_count", 0);
    cfg.target_fps = ini.getInt(section, "target_fps", 1);
    cfg.confidence = ini.getDouble(section, "confidence", 0.50);
    cfg.nms_iou = ini.getDouble(section, "nms_iou", 0.45);
    cfg.deadline_ms = ini.getInt(section, "deadline_ms", 500);
    cfg.result_ttl_ms = ini.getInt(section, "result_ttl_ms", 1000);
    cfg.priority = ini.getString(section, "priority", "normal");
    
    std::string policy = ini.getString(section, "failure_policy", "keep_person_ppe");
    if (trimString(policy).empty()) {
        policy = "keep_person_ppe";
    }
    cfg.failure_policy = policy;

    size_t idx = specific_tasks_.size();
    specific_tasks_.push_back(cfg);
    name_to_index_[section] = idx;
    name_to_index_[stream] = idx;
}

bool SensorConfig::getSpecificTaskConfig(const std::string& stream_or_section, SpecificTaskConfig& out_config) const {
    auto it = name_to_index_.find(stream_or_section);
    if (it != name_to_index_.end()) {
        out_config = specific_tasks_[it->second];
        return true;
    }
    return false;
}

bool SensorConfig::validateAll(std::string& err_msg) const {
    err_msg.clear();
    bool all_valid = true;
    for (const auto& cfg : specific_tasks_) {
        std::string task_err;
        if (!cfg.validate(task_err)) {
            if (!err_msg.empty()) {
                err_msg += "; ";
            }
            err_msg += task_err;
            all_valid = false;
        }
    }
    return all_valid;
}

bool SensorConfig::isPersonPpeProtectedOnFailure(const std::string& stream_or_section) const {
    SpecificTaskConfig cfg;
    if (getSpecificTaskConfig(stream_or_section, cfg)) {
        return cfg.shouldKeepPersonPpeOnFailure();
    }
    return true; // Default fallback protection for isolated execution
}
