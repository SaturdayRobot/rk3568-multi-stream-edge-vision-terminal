#include "remote/update/label_manager.h"
#include "remote/paths.h"

#include <fstream>
#include <sstream>
#include <iostream>
#include <chrono>
#include <sys/stat.h>
#include <algorithm>

namespace remote {

// ============================================================================
// 构造函数
// ============================================================================
LabelManager::LabelManager(const std::string& model_dir)
    : model_dir_(model_dir) {
}

// ============================================================================
// 析构函数
// ============================================================================
LabelManager::~LabelManager() = default;

// ============================================================================
// 初始化
// ============================================================================
bool LabelManager::initialize() {
    std::lock_guard<std::mutex> lock(mutex_);

    // 确保目录存在
    if (mkdir(model_dir_.c_str(), 0755) != 0 && errno != EEXIST) {
        std::cerr << "LabelManager: failed to create model dir: " << model_dir_ << std::endl;
        return false;
    }

    // 初始化各模型的标签信息
    std::vector<std::string> model_types = {"coco", "fire", "ppe"};
    for (const auto& type : model_types) {
        LabelInfo info;
        info.model_type = type;
        info.file_path = model_dir_ + "/" + type + "_labels.txt";
        info.content = readLabelFile(type);
        info.label_count = parseLabelText(info.content).size();
        labels_[type] = info;
    }

    std::cout << "LabelManager: initialized" << std::endl;
    return true;
}

// ============================================================================
// 更新标签
// ============================================================================
void LabelManager::updateLabels(
    const std::string& model_type,
    const std::vector<LabelItem>& label_items,
    ResultCallback on_result) {

    std::thread([=]() {
        std::lock_guard<std::mutex> lock(mutex_);

        bool success = false;
        std::string message;

        // 验证标签
        if (!validateLabels(label_items)) {
            message = "Invalid labels: empty or duplicate IDs";
            if (on_result) on_result(false, message);
            return;
        }

        // 生成文本
        std::string text = generateLabelText(label_items);

        // 备份
        if (!backupLabelFile(model_type)) {
            message = "Failed to backup existing labels";
            if (on_result) on_result(false, message);
            return;
        }

        // 写入
        if (!writeLabelFile(model_type, text)) {
            message = "Failed to write label file";
            if (on_result) on_result(false, message);
            return;
        }

        // 更新内存状态
        LabelInfo info;
        info.model_type = model_type;
        info.file_path = model_dir_ + "/" + model_type + "_labels.txt";
        info.content = text;
        info.label_count = static_cast<int>(label_items.size());
        info.updated_at = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        labels_[model_type] = info;

        // 通知推理服务重载
        if (reload_callback_) {
            reload_callback_(model_type);
        }

        success = true;
        message = "Labels updated successfully: " + model_type + " (" + std::to_string(label_items.size()) + " labels)";

        std::cout << "LabelManager: " << message << std::endl;
        if (on_result) on_result(true, message);
    }).detach();
}

// ============================================================================
// 从文本更新标签
// ============================================================================
void LabelManager::updateLabelsFromText(
    const std::string& model_type,
    const std::string& labels_text,
    ResultCallback on_result) {

    std::thread([=]() {
        std::lock_guard<std::mutex> lock(mutex_);

        // 解析验证
        auto items = parseLabelText(labels_text);
        if (items.empty()) {
            if (on_result) on_result(false, "Empty labels text");
            return;
        }

        // 备份
        if (!backupLabelFile(model_type)) {
            if (on_result) on_result(false, "Failed to backup existing labels");
            return;
        }

        // 写入
        if (!writeLabelFile(model_type, labels_text)) {
            if (on_result) on_result(false, "Failed to write label file");
            return;
        }

        // 更新内存状态
        LabelInfo info;
        info.model_type = model_type;
        info.file_path = model_dir_ + "/" + model_type + "_labels.txt";
        info.content = labels_text;
        info.label_count = static_cast<int>(items.size());
        info.updated_at = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        labels_[model_type] = info;

        // 通知推理服务重载
        if (reload_callback_) {
            reload_callback_(model_type);
        }

        std::string message = "Labels updated: " + model_type + " (" + std::to_string(items.size()) + " labels)";
        std::cout << "LabelManager: " << message << std::endl;
        if (on_result) on_result(true, message);
    }).detach();
}

// ============================================================================
// 获取标签信息
// ============================================================================
LabelManager::LabelInfo LabelManager::getLabelInfo(const std::string& model_type) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = labels_.find(model_type);
    if (it != labels_.end()) {
        return it->second;
    }
    return LabelInfo();
}

// ============================================================================
// 获取所有标签
// ============================================================================
std::map<std::string, LabelManager::LabelInfo> LabelManager::getAllLabels() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return labels_;
}

// ============================================================================
// 回滚标签
// ============================================================================
void LabelManager::rollbackLabels(const std::string& model_type, ResultCallback on_result) {
    std::thread([=]() {
        std::lock_guard<std::mutex> lock(mutex_);

        auto it = backup_paths_.find(model_type);
        if (it == backup_paths_.end() || it->second.empty()) {
            if (on_result) on_result(false, "No backup found for: " + model_type);
            return;
        }

        // 读取备份
        std::ifstream ifs(it->second);
        if (!ifs.is_open()) {
            if (on_result) on_result(false, "Failed to open backup file");
            return;
        }
        std::stringstream buffer;
        buffer << ifs.rdbuf();
        std::string content = buffer.str();
        ifs.close();

        // 写入当前
        if (!writeLabelFile(model_type, content)) {
            if (on_result) on_result(false, "Failed to restore labels");
            return;
        }

        // 更新状态
        auto items = parseLabelText(content);
        LabelInfo info;
        info.model_type = model_type;
        info.file_path = model_dir_ + "/" + model_type + "_labels.txt";
        info.content = content;
        info.label_count = static_cast<int>(items.size());
        info.updated_at = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        labels_[model_type] = info;

        // 通知重载
        if (reload_callback_) {
            reload_callback_(model_type);
        }

        std::cout << "LabelManager: rolled back labels for " << model_type << std::endl;
        if (on_result) on_result(true, "Labels rolled back successfully");
    }).detach();
}

// ============================================================================
// 解析标签文本
// ============================================================================
std::vector<LabelManager::LabelItem> LabelManager::parseLabelText(const std::string& text) {
    std::vector<LabelItem> items;
    std::istringstream iss(text);
    std::string line;
    int line_num = 0;

    while (std::getline(iss, line)) {
        line_num++;
        // 跳过空行和注释
        std::string trimmed = line;
        // 去除空白
        while (!trimmed.empty() && (trimmed[0] == ' ' || trimmed[0] == '\t')) {
            trimmed = trimmed.substr(1);
        }
        while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) {
            trimmed.pop_back();
        }
        if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';') {
            continue;
        }

        LabelItem item;
        item.id = line_num - 1;  // 从0开始
        item.name = trimmed;

        // 解析 JSON 格式: {"id":0,"name":"fire","chinese":"火焰"}
        if (trimmed.front() == '{' && trimmed.back() == '}') {
            size_t id_pos = trimmed.find("\"id\"");
            size_t name_pos = trimmed.find("\"name\"");
            size_t chinese_pos = trimmed.find("\"chinese\"");

            if (id_pos != std::string::npos) {
                size_t colon = trimmed.find(':', id_pos);
                if (colon != std::string::npos) {
                    std::string id_str = trimmed.substr(colon + 1);
                    id_str = id_str.substr(0, id_str.find(','));
                    id_str.erase(remove_if(id_str.begin(), id_str.end(), [](char c) {
                        return !isdigit(c) && c != '-' && c != ' ';
                    }), id_str.end());
                    if (!id_str.empty()) {
                        item.id = std::stoi(id_str);
                    }
                }
            }
            if (name_pos != std::string::npos) {
                size_t colon = trimmed.find(':', name_pos);
                size_t quote1 = trimmed.find('"', colon);
                size_t quote2 = trimmed.find('"', quote1 + 1);
                if (colon != std::string::npos && quote1 != std::string::npos && quote2 != std::string::npos) {
                    item.name = trimmed.substr(quote1 + 1, quote2 - quote1 - 1);
                }
            }
            if (chinese_pos != std::string::npos) {
                size_t colon = trimmed.find(':', chinese_pos);
                size_t quote1 = trimmed.find('"', colon);
                size_t quote2 = trimmed.find('"', quote1 + 1);
                if (colon != std::string::npos && quote1 != std::string::npos && quote2 != std::string::npos) {
                    item.chinese = trimmed.substr(quote1 + 1, quote2 - quote1 - 1);
                }
            }
        }

        items.push_back(item);
    }

    return items;
}

// ============================================================================
// 生成标签文本
// ============================================================================
std::string LabelManager::generateLabelText(const std::vector<LabelItem>& labels) {
    std::ostringstream oss;
    for (size_t i = 0; i < labels.size(); ++i) {
        if (i > 0) oss << "\n";
        if (labels[i].chinese.empty()) {
            oss << labels[i].name;
        } else {
            oss << "{\"id\":" << labels[i].id
                << ",\"name\":\"" << labels[i].name << "\""
                << ",\"chinese\":\"" << labels[i].chinese << "\"}";
        }
    }
    return oss.str();
}

// ============================================================================
// 写入标签文件
// ============================================================================
bool LabelManager::writeLabelFile(const std::string& model_type, const std::string& content) {
    std::string path = model_dir_ + "/" + model_type + "_labels.txt";
    std::ofstream ofs(path);
    if (!ofs.is_open()) {
        std::cerr << "LabelManager: failed to write: " << path << std::endl;
        return false;
    }
    ofs << content;
    ofs.close();
    return true;
}

// ============================================================================
// 读取标签文件
// ============================================================================
std::string LabelManager::readLabelFile(const std::string& model_type) const {
    std::string path = model_dir_ + "/" + model_type + "_labels.txt";
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        return "";
    }
    std::stringstream buffer;
    buffer << ifs.rdbuf();
    return buffer.str();
}

// ============================================================================
// 备份标签文件
// ============================================================================
bool LabelManager::backupLabelFile(const std::string& model_type) {
    std::string src_path = model_dir_ + "/" + model_type + "_labels.txt";
    std::string dst_path = model_dir_ + "/backup_" + model_type + "_labels.txt";

    std::ifstream src(src_path, std::ios::binary);
    if (!src.is_open()) {
        return false;  // 没有现有文件，不需要备份
    }

    std::ofstream dst(dst_path, std::ios::binary);
    if (!dst.is_open()) {
        return false;
    }

    dst << src.rdbuf();
    src.close();
    dst.close();

    backup_paths_[model_type] = dst_path;
    return true;
}

// ============================================================================
// 验证标签
// ============================================================================
bool LabelManager::validateLabels(const std::vector<LabelItem>& labels) const {
    if (labels.empty()) {
        return false;
    }

    std::set<int> ids;
    for (const auto& item : labels) {
        if (item.name.empty()) {
            return false;
        }
        if (ids.count(item.id) > 0) {
            return false;  // 重复ID
        }
        ids.insert(item.id);
    }
    return true;
}

} // namespace remote
