#include "remote/config_manager.h"
#include "remote/paths.h"

#include <fstream>
#include <sstream>
#include <iostream>
#include <iomanip>
#include <chrono>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <dirent.h>
#include <cstring>

// 简单SHA256实现
#include <openssl/sha.h>

namespace remote {

// ============================================================================
// SHA256 计算
// ============================================================================
std::string ConfigManager::computeChecksum(const std::string& content) {
    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(content.c_str()), content.size(), hash);

    std::ostringstream oss;
    for (int i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
        oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(hash[i]);
    }
    return oss.str();
}

// ============================================================================
// SHA256 校验
// ============================================================================
bool ConfigManager::verifyChecksum(const std::string& content, const std::string& expected_hash) {
    std::string computed = computeChecksum(content);
    return computed == expected_hash;
}

// ============================================================================
// 构造函数
// ============================================================================
ConfigManager::ConfigManager()
    : config_dir_(Paths::kConfigDir)
    , current_config_path_(Paths::kConfigFile) {
}

// ============================================================================
// 析构函数
// ============================================================================
ConfigManager::ConfigManager::~ConfigManager() = default;

// ============================================================================
// 初始化
// ============================================================================
bool ConfigManager::initialize(const std::string& config_dir, const std::string& config_file) {
    std::lock_guard<std::mutex> lock(mutex_);

    config_dir_ = config_dir;
    current_config_path_ = config_file;

    // 创建备份目录
    std::string backup_dir = Paths::kConfigBackupDir;
    if (mkdir(backup_dir.c_str(), 0755) != 0 && errno != EEXIST) {
        std::cerr << "ConfigManager: failed to create backup dir: " << backup_dir << std::endl;
        return false;
    }

    // 计算当前配置的哈希
    if (!current_config_path_.empty()) {
        std::ifstream ifs(current_config_path_);
        if (ifs.is_open()) {
            std::stringstream buffer;
            buffer << ifs.rdbuf();
            current_hash_ = computeChecksum(buffer.str());
            ifs.close();
        }
    }

    std::cout << "ConfigManager: initialized, current hash: " << current_hash_.substr(0, 16) << "..." << std::endl;
    return true;
}

// ============================================================================
// 应用配置
// ============================================================================
void ConfigManager::applyConfig(
    const std::string& new_config_content,
    const std::string& checksum,
    const std::string& version,
    const std::string& changelog,
    ProgressCallback on_progress,
    ResultCallback on_result) {

    std::thread([=]() {
        bool success = false;
        ErrorCode error_code = ErrorCode::SUCCESS;
        std::string message;
        std::string backup_path;

        // 1. 校验
        if (on_progress) on_progress(10, "Validating configuration...");

        if (!checksum.empty()) {
            if (!verifyChecksum(new_config_content, checksum)) {
                error_code = ErrorCode::CHECKSUM_MISMATCH;
                message = "Checksum mismatch";
                if (on_progress) on_progress(100, message);
                if (on_result) on_result(false, message);
                return;
            }
        }

        // 2. 验证配置语法
        if (on_progress) on_progress(20, "Validating config syntax...");
        std::string parse_error;
        if (!validateConfig(new_config_content, &parse_error)) {
            error_code = ErrorCode::CONFIG_INVALID;
            message = "Config validation failed: " + parse_error;
            if (on_progress) on_progress(100, message);
            if (on_result) on_result(false, message);
            return;
        }

        // 3. 备份当前配置
        if (on_progress) on_progress(30, "Backing up current config...");
        std::string ver = version.empty() ? extractVersionFromConfig(new_config_content) : version;
        if (!backupCurrentConfig(ver, changelog)) {
            error_code = ErrorCode::CONFIG_BACKUP_FAILED;
            message = "Failed to backup current config";
            if (on_progress) on_progress(100, message);
            if (on_result) on_result(false, message);
            return;
        }
        backup_path = backup_paths_.empty() ? "" : backup_paths_.back();

        // 4. 检查是否需要重启
        bool need_restart = false;
        {
            std::ifstream ifs(current_config_path_);
            if (ifs.is_open()) {
                std::stringstream buffer;
                buffer << ifs.rdbuf();
                need_restart = checkRequiresRestart(buffer.str(), new_config_content);
                ifs.close();
            }
        }
        requires_restart_ = need_restart;

        // 5. 写入新配置
        if (on_progress) on_progress(60, "Writing new configuration...");
        {
            std::ofstream ofs(current_config_path_);
            if (!ofs.is_open()) {
                error_code = ErrorCode::CONFIG_PARSE_FAILED;
                message = "Failed to open config file for writing";
                if (on_progress) on_progress(100, message);
                if (on_result) on_result(false, message);
                return;
            }
            ofs << new_config_content;
            ofs.close();
        }

        // 6. 更新哈希
        current_hash_ = computeChecksum(new_config_content);
        current_version_ = ver;

        // 7. 清理旧备份
        if (on_progress) on_progress(90, "Cleaning up old backups...");
        cleanupOldBackups();

        success = true;
        message = need_restart ? "Config updated, restart required" : "Config updated successfully";

        if (on_progress) on_progress(100, message);
        if (on_result) on_result(true, message);
    }).detach();
}

// ============================================================================
// 从URL应用配置
// ============================================================================
void ConfigManager::applyConfigFromUrl(
    const std::string& url,
    const std::string& checksum,
    const std::string& version,
    ProgressCallback on_progress,
    ResultCallback on_result) {

    std::string output_path;
    if (!downloadConfig(url, output_path)) {
        if (on_result) on_result(false, "Failed to download config from: " + url);
        return;
    }

    // 读取下载内容
    std::ifstream ifs(output_path);
    if (!ifs.is_open()) {
        if (on_result) on_result(false, "Failed to read downloaded config");
        return;
    }
    std::stringstream buffer;
    buffer << ifs.rdbuf();
    std::string content = buffer.str();
    ifs.close();

    // 删除临时文件
    unlink(output_path.c_str());

    // 应用配置
    applyConfig(content, checksum, version, "", on_progress, on_result);
}

// ============================================================================
// 下载配置
// ============================================================================
bool ConfigManager::downloadConfig(const std::string& url, std::string& output_path) {
    // 使用 curl 下载
    std::string temp_file = Paths::kStagingDir + "/config_download.ini";
    std::string cmd = "curl -s -o " + temp_file + " -w %{http_code} " + url;

    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) return false;

    char buffer[128];
    std::string http_code;
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        http_code += buffer;
    }
    pclose(pipe);

    // 检查HTTP状态码
    if (http_code.find("200") == std::string::npos) {
        std::cerr << "ConfigManager: download failed, HTTP code: " << http_code << std::endl;
        return false;
    }

    output_path = temp_file;
    return true;
}

// ============================================================================
// 回滚
// ============================================================================
void ConfigManager::rollback(const std::string& version, ResultCallback on_result) {
    std::thread([=]() {
        std::lock_guard<std::mutex> lock(mutex_);

        std::string target_version = version;
        std::string backup_file;

        if (target_version.empty()) {
            // 回滚到上一个版本
            if (backup_paths_.size() < 2) {
                if (on_result) on_result(false, "No previous version to rollback to");
                return;
            }
            backup_file = backup_paths_[backup_paths_.size() - 2];
        } else {
            // 查找指定版本
            bool found = false;
            for (const auto& v : version_history_) {
                if (v.version == target_version) {
                    backup_file = v.file_path;
                    found = true;
                    break;
                }
            }
            if (!found) {
                if (on_result) on_result(false, "Version not found: " + target_version);
                return;
            }
        }

        // 读取备份配置
        std::ifstream ifs(backup_file);
        if (!ifs.is_open()) {
            if (on_result) on_result(false, "Failed to open backup file");
            return;
        }
        std::stringstream buffer;
        buffer << ifs.rdbuf();
        std::string content = buffer.str();
        ifs.close();

        // 验证
        std::string parse_error;
        if (!validateConfig(content, &parse_error)) {
            if (on_result) on_result(false, "Backup config invalid: " + parse_error);
            return;
        }

        // 备份当前
        std::string current_backup = Paths::kConfigBackupDir + "/rollback_backup_" +
            std::to_string(std::chrono::system_clock::now().time_since_epoch().count()) + ".ini";
        std::ifstream cur_ifs(current_config_path_);
        if (cur_ifs.is_open()) {
            std::ofstream cur_ofs(current_backup);
            cur_ofs << buffer.str();
            cur_ofs.close();
            cur_ifs.close();
        }

        // 应用备份配置
        std::ofstream ofs(current_config_path_);
        if (!ofs.is_open()) {
            if (on_result) on_result(false, "Failed to write rollback config");
            return;
        }
        ofs << content;
        ofs.close();

        // 更新状态
        current_hash_ = computeChecksum(content);
        requires_restart_ = true;

        if (on_result) on_result(true, "Rollback to version " + target_version + " successful, restart required");
    }).detach();
}

// ============================================================================
// 获取当前配置哈希
// ============================================================================
std::string ConfigManager::getCurrentConfigHash() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_hash_;
}

// ============================================================================
// 获取当前版本
// ============================================================================
std::string ConfigManager::getCurrentVersion() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_version_;
}

// ============================================================================
// 获取版本历史
// ============================================================================
std::vector<ConfigManager::ConfigVersion> ConfigManager::getVersionHistory() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return version_history_;
}

// ============================================================================
// 验证配置
// ============================================================================
bool ConfigManager::validateConfig(const std::string& config_content, std::string* error_msg) const {
    // 基本语法检查：必须有 [section] 格式
    std::istringstream iss(config_content);
    std::string line;
    int line_num = 0;
    bool has_section = false;

    while (std::getline(iss, line)) {
        line_num++;
        // 跳过空行和注释
        std::string trimmed = line;
        while (!trimmed.empty() && (trimmed[0] == ' ' || trimmed[0] == '\t')) {
            trimmed = trimmed.substr(1);
        }
        if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';') {
            continue;
        }

        // 检查 section
        if (trimmed[0] == '[') {
            if (trimmed.back() != ']') {
                if (error_msg) {
                    *error_msg = "Line " + std::to_string(line_num) + ": Invalid section format";
                }
                return false;
            }
            has_section = true;
        } else if (trimmed.find('=') == std::string::npos) {
            // 检查 key=value 格式
            if (error_msg) {
                *error_msg = "Line " + std::to_string(line_num) + ": Invalid key=value format";
            }
            return false;
        }
    }

    if (!has_section) {
        if (error_msg) {
            *error_msg = "No valid section found in config";
        }
        return false;
    }

    return true;
}

// ============================================================================
// 获取配置文件路径
// ============================================================================
std::string ConfigManager::getConfigFilePath() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_config_path_;
}

// ============================================================================
// 是否需要重启
// ============================================================================
bool ConfigManager::requiresRestart() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return requires_restart_;
}

// ============================================================================
// 备份当前配置
// ============================================================================
bool ConfigManager::backupCurrentConfig(const std::string& version, const std::string& changelog) {
    std::string backup_dir = Paths::kConfigBackupDir;

    // 生成备份文件名
    auto now = std::chrono::system_clock::now();
    auto timestamp = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    std::ostringstream filename;
    filename << "config_" << timestamp;

    if (!version.empty()) {
        filename << "_v" << version;
    }
    filename << ".ini";
    std::string backup_path = backup_dir + "/" + filename.str();

    // 读取并复制当前配置
    std::ifstream ifs(current_config_path_);
    if (!ifs.is_open()) {
        std::cerr << "ConfigManager: failed to open current config for backup" << std::endl;
        return false;
    }

    std::ofstream ofs(backup_path);
    if (!ofs.is_open()) {
        std::cerr << "ConfigManager: failed to create backup file: " << backup_path << std::endl;
        ifs.close();
        return false;
    }

    ofs << ifs.rdbuf();
    ifs.close();
    ofs.close();

    // 记录备份路径
    backup_paths_.push_back(backup_path);

    // 记录版本信息
    ConfigVersion ver_info;
    ver_info.version = version.empty() ? "unknown" : version;
    ver_info.hash = current_hash_;
    ver_info.file_path = backup_path;
    ver_info.created_at = timestamp * 1000;
    ver_info.changelog = changelog;
    version_history_.push_back(ver_info);

    std::cout << "ConfigManager: backed up config to " << backup_path << std::endl;
    return true;
}

// ============================================================================
// 清理旧备份
// ============================================================================
void ConfigManager::cleanupOldBackups(int keep_count) {
    while (version_history_.size() > static_cast<size_t>(keep_count)) {
        auto oldest = version_history_.begin();
        if (!oldest->file_path.empty()) {
            unlink(oldest->file_path.c_str());
        }
        version_history_.erase(oldest);
    }

    while (backup_paths_.size() > static_cast<size_t>(keep_count)) {
        std::string oldest = backup_paths_.front();
        unlink(oldest.c_str());
        backup_paths_.erase(backup_paths_.begin());
    }
}

// ============================================================================
// 从配置内容提取版本
// ============================================================================
std::string ConfigManager::extractVersionFromConfig(const std::string& content) const {
    // 尝试从 [device] section 的 config_version 提取
    std::istringstream iss(content);
    std::string line;
    bool in_device_section = false;

    while (std::getline(iss, line)) {
        if (line == "[device]") {
            in_device_section = true;
            continue;
        }
        if (in_device_section && line[0] == '[') {
            break;
        }
        if (in_device_section) {
            size_t pos = line.find('=');
            if (pos != std::string::npos) {
                std::string key = line.substr(0, pos);
                std::string val = line.substr(pos + 1);
                // 去除空白
                while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
                while (!val.empty() && (val[0] == ' ' || val[0] == '\t')) val = val.substr(1);

                if (key == "config_version" || key == "config_version") {
                    return val;
                }
            }
        }
    }
    return "";
}

// ============================================================================
// 检查是否需要重启
// ============================================================================
bool ConfigManager::checkRequiresRestart(const std::string& old_content, const std::string& new_content) const {
    // 需要重启的配置项
    const char* restart_keys[] = {
        "mqtt.host", "mqtt.port", "mqtt.tls_enable",
        "device.device_id", "thread_rt.enable"
    };

    // 简化实现：检查关键段是否存在差异
    return old_content != new_content;
}

} // namespace remote
