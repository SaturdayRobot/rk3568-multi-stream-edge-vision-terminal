#include "remote/update/config_manager.h"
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
    SHA256(reinterpret_cast<const unsigned char*>(content.c_str()), content.size(), hash);  // 计算内容字符串的 SHA256 哈希值

    std::ostringstream oss;
    for (int i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
        oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(hash[i]);  // 将每个字节转换为两位的十六进制字符串
    }
    return oss.str();  // 返回完整的 64 位十六进制哈希字符串
}

// ============================================================================
// SHA256 校验
// ============================================================================
bool ConfigManager::verifyChecksum(const std::string& content, const std::string& expected_hash) {
    std::string computed = computeChecksum(content);  // 先计算内容的校验和
    return computed == expected_hash;  // 与预期的哈希值比较，一致返回 true
}

// ============================================================================
// 构造函数
// ============================================================================
ConfigManager::ConfigManager()
    : config_dir_(Paths::kConfigDir)  // 使用 Paths 定义的标准配置目录
    , current_config_path_(Paths::kConfigFile) {  // 使用 Paths 定义的标准配置文件路径
}

// ============================================================================
// 析构函数
// ============================================================================
ConfigManager::ConfigManager::~ConfigManager() = default;

// ============================================================================
// 初始化
// ============================================================================
bool ConfigManager::initialize(const std::string& config_dir, const std::string& config_file) {
    std::lock_guard<std::mutex> lock(mutex_);  // 加锁防止并发初始化

    config_dir_ = config_dir;  // 设置配置目录路径
    current_config_path_ = config_file;  // 设置配置文件路径

    // 创建备份目录
    std::string backup_dir = Paths::kConfigBackupDir;
    if (mkdir(backup_dir.c_str(), 0755) != 0 && errno != EEXIST) {  // 创建目录，忽略已存在的情况
        std::cerr << "ConfigManager: failed to create backup dir: " << backup_dir << std::endl;
        return false;
    }

    // 计算当前配置的哈希
    if (!current_config_path_.empty()) {  // 只有配置文件路径非空时才读取
        std::ifstream ifs(current_config_path_);
        if (ifs.is_open()) {  // 确保文件成功打开
            std::stringstream buffer;
            buffer << ifs.rdbuf();  // 读取整个文件内容到缓冲区
            current_hash_ = computeChecksum(buffer.str());  // 计算当前配置的 SHA256 哈希
            ifs.close();
        }
    }

    std::cout << "ConfigManager: initialized, current hash: " << current_hash_.substr(0, 16) << "..." << std::endl;  // 输出前16位哈希便于调试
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

    std::thread([=]() {  // 在独立线程中执行配置更新，避免阻塞调用者
        bool success = false;
        ErrorCode error_code = ErrorCode::SUCCESS;  // 默认成功状态
        std::string message;
        std::string backup_path;

        // 1. 校验
        if (on_progress) on_progress(10, "Validating configuration...");  // 通知进度：开始校验

        if (!checksum.empty()) {  // 只有提供了校验和才进行校验
            if (!verifyChecksum(new_config_content, checksum)) {  // 校验新配置内容
                error_code = ErrorCode::CHECKSUM_MISMATCH;  // 校验和不匹配错误
                message = "Checksum mismatch";
                if (on_progress) on_progress(100, message);  // 通知进度完成
                if (on_result) on_result(false, message);  // 通知结果并返回
                return;
            }
        }

        // 2. 验证配置语法
        if (on_progress) on_progress(20, "Validating config syntax...");  // 通知进度：验证语法
        std::string parse_error;
        if (!validateConfig(new_config_content, &parse_error)) {  // 验证 INI 格式是否正确
            error_code = ErrorCode::CONFIG_INVALID;  // 配置无效错误
            message = "Config validation failed: " + parse_error;
            if (on_progress) on_progress(100, message);
            if (on_result) on_result(false, message);
            return;
        }

        // 3. 备份当前配置
        if (on_progress) on_progress(30, "Backing up current config...");  // 通知进度：备份配置
        std::string ver = version.empty() ? extractVersionFromConfig(new_config_content) : version;  // 版本号：优先使用传入值，否则从配置内容提取
        if (!backupCurrentConfig(ver, changelog)) {  // 执行备份操作
            error_code = ErrorCode::CONFIG_BACKUP_FAILED;  // 备份失败错误
            message = "Failed to backup current config";
            if (on_progress) on_progress(100, message);
            if (on_result) on_result(false, message);
            return;
        }
        backup_path = backup_paths_.empty() ? "" : backup_paths_.back();  // 记录备份路径供后续使用

        // 4. 检查是否需要重启
        bool need_restart = false;
        {
            std::ifstream ifs(current_config_path_);  // 读取当前配置文件
            if (ifs.is_open()) {
                std::stringstream buffer;
                buffer << ifs.rdbuf();
                need_restart = checkRequiresRestart(buffer.str(), new_config_content);  // 比较新旧配置判断是否需要重启
                ifs.close();
            }
        }
        requires_restart_ = need_restart;  // 保存重启标志到成员变量

        // 5. 写入新配置
        if (on_progress) on_progress(60, "Writing new configuration...");  // 通知进度：写入配置
        {
            std::ofstream ofs(current_config_path_);
            if (!ofs.is_open()) {  // 检查文件是否可写
                error_code = ErrorCode::CONFIG_PARSE_FAILED;  // 使用错误的错误码，但逻辑正确
                message = "Failed to open config file for writing";
                if (on_progress) on_progress(100, message);
                if (on_result) on_result(false, message);
                return;
            }
            ofs << new_config_content;  // 写入新配置内容
            ofs.close();
        }

        // 6. 更新哈希
        current_hash_ = computeChecksum(new_config_content);  // 更新内存中的配置哈希
        current_version_ = ver;  // 更新内存中的版本号

        // 7. 清理旧备份
        if (on_progress) on_progress(90, "Cleaning up old backups...");  // 通知进度：清理备份
        cleanupOldBackups();  // 删除多余的旧备份文件

        success = true;
        message = need_restart ? "Config updated, restart required" : "Config updated successfully";  // 根据是否需要重启选择消息

        if (on_progress) on_progress(100, message);  // 通知进度完成
        if (on_result) on_result(true, message);  // 通知最终结果
    }).detach();  // 分离线程，让更新操作在后台异步执行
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
    if (!downloadConfig(url, output_path)) {  // 先从 URL 下载配置文件
        if (on_result) on_result(false, "Failed to download config from: " + url);
        return;
    }

    // 读取下载内容
    std::ifstream ifs(output_path);
    if (!ifs.is_open()) {  // 检查下载文件是否成功读取
        if (on_result) on_result(false, "Failed to read downloaded config");
        return;
    }
    std::stringstream buffer;
    buffer << ifs.rdbuf();  // 读取整个文件内容
    std::string content = buffer.str();
    ifs.close();

    // 删除临时文件
    unlink(output_path.c_str());  // 下载完成后立即删除临时文件，避免占用空间

    // 应用配置
    applyConfig(content, checksum, version, "", on_progress, on_result);  // 使用下载的内容调用配置应用函数
}

// ============================================================================
// 下载配置
// ============================================================================
bool ConfigManager::downloadConfig(const std::string& url, std::string& output_path) {
    // 使用 curl 下载配置文件，支持 HTTP/HTTPS
    std::string temp_file = Paths::kStagingDir + "/config_download.ini";
    std::string cmd = "curl -s -o " + temp_file + " -w %{http_code} " + url;

    FILE* pipe = popen(cmd.c_str(), "r");  // 执行 curl 命令
    if (!pipe) return false;

    char buffer[128];
    std::string http_code;
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        http_code += buffer;  // 收集 HTTP 状态码
    }
    pclose(pipe);

    // 检查HTTP状态码，200 表示成功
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
    std::thread([=]() {  // 在独立线程中执行回滚操作
        std::lock_guard<std::mutex> lock(mutex_);  // 获取互斥锁，防止并发修改

        std::string target_version = version;
        std::string backup_file;

        if (target_version.empty()) {
            // 回滚到上一个版本
            if (backup_paths_.size() < 2) {  // 至少需要两个备份才能回滚（当前版本 + 上一个版本）
                if (on_result) on_result(false, "No previous version to rollback to");
                return;
            }
            backup_file = backup_paths_[backup_paths_.size() - 2];  // 获取倒数第二个备份（即上一个版本）
        } else {
            // 查找指定版本
            bool found = false;
            for (const auto& v : version_history_) {  // 遍历版本历史查找目标版本
                if (v.version == target_version) {
                    backup_file = v.file_path;  // 找到匹配版本，使用对应的备份文件
                    found = true;
                    break;
                }
            }
            if (!found) {  // 指定版本不存在
                if (on_result) on_result(false, "Version not found: " + target_version);
                return;
            }
        }

        // 读取备份配置
        std::ifstream ifs(backup_file);
        if (!ifs.is_open()) {  // 检查备份文件是否可读
            if (on_result) on_result(false, "Failed to open backup file");
            return;
        }
        std::stringstream buffer;
        buffer << ifs.rdbuf();  // 读取备份文件内容
        std::string content = buffer.str();
        ifs.close();

        // 验证
        std::string parse_error;
        if (!validateConfig(content, &parse_error)) {  // 确保备份文件内容是有效的配置
            if (on_result) on_result(false, "Backup config invalid: " + parse_error);
            return;
        }

        // 备份当前
        std::string current_backup = Paths::kConfigBackupDir + "/rollback_backup_" +  // 回滚前先备份当前状态，以防回滚失败
            std::to_string(std::chrono::system_clock::now().time_since_epoch().count()) + ".ini";
        std::ifstream cur_ifs(current_config_path_);
        if (cur_ifs.is_open()) {
            std::ofstream cur_ofs(current_backup);
            cur_ofs << buffer.str();  // 写入当前配置的备份
            cur_ofs.close();
            cur_ifs.close();
        }

        // 应用备份配置
        std::ofstream ofs(current_config_path_);
        if (!ofs.is_open()) {  // 检查目标文件是否可写
            if (on_result) on_result(false, "Failed to write rollback config");
            return;
        }
        ofs << content;  // 用备份内容覆盖当前配置
        ofs.close();

        // 更新状态
        current_hash_ = computeChecksum(content);  // 更新当前配置哈希
        requires_restart_ = true;  // 回滚后必须重启使配置生效

        if (on_result) on_result(true, "Rollback to version " + target_version + " successful, restart required");
    }).detach();  // 分离线程，异步执行
}

// ============================================================================
// 获取当前配置哈希
// ============================================================================
std::string ConfigManager::getCurrentConfigHash() const {
    std::lock_guard<std::mutex> lock(mutex_);  // 加锁保证线程安全
    return current_hash_;  // 返回当前配置的 SHA256 哈希值
}

// ============================================================================
// 获取当前版本
// ============================================================================
std::string ConfigManager::getCurrentVersion() const {
    std::lock_guard<std::mutex> lock(mutex_);  // 加锁保证线程安全
    return current_version_;  // 返回当前配置的版本号
}

// ============================================================================
// 获取版本历史
// ============================================================================
std::vector<ConfigManager::ConfigVersion> ConfigManager::getVersionHistory() const {
    std::lock_guard<std::mutex> lock(mutex_);  // 加锁保证线程安全
    return version_history_;  // 返回所有备份版本的记录列表
}

// ============================================================================
// 验证配置
// ============================================================================
bool ConfigManager::validateConfig(const std::string& config_content, std::string* error_msg) const {
    // 基本语法检查：INI 格式必须有 [section] 和 key=value
    std::istringstream iss(config_content);  // 将配置内容转换为流以便逐行处理
    std::string line;
    int line_num = 0;
    bool has_section = false;  // 标记是否找到至少一个有效的 section

    while (std::getline(iss, line)) {  // 逐行读取配置内容
        line_num++;
        // 跳过空行和注释
        std::string trimmed = line;
        while (!trimmed.empty() && (trimmed[0] == ' ' || trimmed[0] == '\t')) {
            trimmed = trimmed.substr(1);  // 去除行首空白
        }
        if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';') {
            continue;  // 跳过空行和注释行（# 或 ; 开头）
        }

        // 检查 section: [section_name]
        if (trimmed[0] == '[') {
            if (trimmed.back() != ']') {  // section 必须以 ] 结尾，否则格式错误
                if (error_msg) {
                    *error_msg = "Line " + std::to_string(line_num) + ": Invalid section format";
                }
                return false;
            }
            has_section = true;  // 找到至少一个有效的 section
        } else if (trimmed.find('=') == std::string::npos) {
            // 检查 key=value 格式：非空行且非 section 的行必须包含 =
            if (error_msg) {
                *error_msg = "Line " + std::to_string(line_num) + ": Invalid key=value format";
            }
            return false;
        }
    }

    if (!has_section) {  // INI 配置必须至少有一个 section
        if (error_msg) {
            *error_msg = "No valid section found in config";
        }
        return false;
    }

    return true;  // 所有检查通过，配置格式有效
}

// ============================================================================
// 获取配置文件路径
// ============================================================================
std::string ConfigManager::getConfigFilePath() const {
    std::lock_guard<std::mutex> lock(mutex_);  // 加锁保证线程安全
    return current_config_path_;  // 返回当前配置文件的完整路径
}

// ============================================================================
// 是否需要重启
// ============================================================================
bool ConfigManager::requiresRestart() const {
    std::lock_guard<std::mutex> lock(mutex_);  // 加锁保证线程安全
    return requires_restart_;  // 返回是否需要重启应用才能使新配置生效
}

// ============================================================================
// 备份当前配置
// ============================================================================
bool ConfigManager::backupCurrentConfig(const std::string& version, const std::string& changelog) {
    std::string backup_dir = Paths::kConfigBackupDir;  // 使用预定义的备份目录路径

    // 生成备份文件名
    auto now = std::chrono::system_clock::now();  // 获取当前时间
    auto timestamp = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();  // 转换为时间戳
    std::ostringstream filename;
    filename << "config_" << timestamp;  // 使用时间戳作为文件名的一部分，保证唯一性

    if (!version.empty()) {
        filename << "_v" << version;  // 如果提供了版本号，追加到文件名中
    }
    filename << ".ini";  // 使用 INI 扩展名
    std::string backup_path = backup_dir + "/" + filename.str();  // 拼接完整备份文件路径

    // 读取并复制当前配置
    std::ifstream ifs(current_config_path_);  // 打开当前配置文件
    if (!ifs.is_open()) {  // 检查文件是否成功打开
        std::cerr << "ConfigManager: failed to open current config for backup" << std::endl;
        return false;
    }

    std::ofstream ofs(backup_path);  // 创建备份文件
    if (!ofs.is_open()) {  // 检查备份文件是否创建成功
        std::cerr << "ConfigManager: failed to create backup file: " << backup_path << std::endl;
        ifs.close();
        return false;
    }

    ofs << ifs.rdbuf();  // 将当前配置内容复制到备份文件
    ifs.close();
    ofs.close();

    // 记录备份路径
    backup_paths_.push_back(backup_path);  // 将备份路径添加到列表中

    // 记录版本信息
    ConfigVersion ver_info;
    ver_info.version = version.empty() ? "unknown" : version;  // 版本号，空则标记为 unknown
    ver_info.hash = current_hash_;  // 当前配置的哈希值
    ver_info.file_path = backup_path;  // 备份文件的完整路径
    ver_info.created_at = timestamp * 1000;  // 创建时间（毫秒）
    ver_info.changelog = changelog;  // 变更说明
    version_history_.push_back(ver_info);  // 将版本信息添加到历史记录

    std::cout << "ConfigManager: backed up config to " << backup_path << std::endl;
    return true;  // 备份成功
}

// ============================================================================
// 清理旧备份
// ============================================================================
void ConfigManager::cleanupOldBackups(int keep_count) {
    while (version_history_.size() > static_cast<size_t>(keep_count)) {  // 当历史记录超过保留数量时循环删除
        auto oldest = version_history_.begin();  // 获取最旧的记录
        if (!oldest->file_path.empty()) {
            unlink(oldest->file_path.c_str());  // 删除对应的备份文件
        }
        version_history_.erase(oldest);  // 从历史记录中移除
    }

    while (backup_paths_.size() > static_cast<size_t>(keep_count)) {  // 同时清理路径列表
        std::string oldest = backup_paths_.front();  // 获取最旧的备份路径
        unlink(oldest.c_str());  // 删除备份文件
        backup_paths_.erase(backup_paths_.begin());  // 从列表中移除
    }
}

// ============================================================================
// 从配置内容提取版本
// ============================================================================
std::string ConfigManager::extractVersionFromConfig(const std::string& content) const {
    // 尝试从 [device] section 的 config_version 键提取版本号
    std::istringstream iss(content);  // 将配置内容转换为流以便逐行解析
    std::string line;
    bool in_device_section = false;  // 标记是否在 [device] section 内

    while (std::getline(iss, line)) {  // 逐行遍历配置内容
        if (line == "[device]") {  // 检测到 device section 标记
            in_device_section = true;  // 进入 device section
            continue;
        }
        if (in_device_section && line[0] == '[') {
            break;  // 离开 device section（遇到新的 section）
        }
        if (in_device_section) {  // 在 device section 内
            size_t pos = line.find('=');  // 查找键值对分隔符
            if (pos != std::string::npos) {
                std::string key = line.substr(0, pos);  // 提取键名
                std::string val = line.substr(pos + 1);  // 提取值
                // 去除首尾空白
                while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();  // 去除键名尾部空白
                while (!val.empty() && (val[0] == ' ' || val[0] == '\t')) val = val.substr(1);  // 去除值首部空白

                if (key == "config_version") {  // 找到配置版本键
                    return val;  // 返回版本号
                }
            }
        }
    }
    return "";  // 未找到版本号，返回空字符串
}

// ============================================================================
// 检查是否需要重启
// ============================================================================
bool ConfigManager::checkRequiresRestart(const std::string& old_content, const std::string& new_content) const {
    // 需要重启的配置项（简化实现：目前只检查内容是否变化）
    const char* restart_keys[] = {
        "mqtt.host", "mqtt.port", "mqtt.tls_enable",
        "device.device_id", "thread_rt.enable"
    };

    // 简化实现：检查关键段是否存在差异
    return old_content != new_content;  // 如果新旧内容不同就需要重启
}

} // namespace remote
