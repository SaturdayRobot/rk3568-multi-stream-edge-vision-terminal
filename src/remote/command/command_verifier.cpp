#include "remote/command/command_verifier.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <sys/stat.h>

#include <openssl/hmac.h>
#include <openssl/sha.h>

namespace remote {
namespace {

std::string hexEncode(const unsigned char* data, size_t len) {
    std::ostringstream oss;
    oss << std::hex << std::setfill('0');  // 设置十六进制输出，填充0使每个字节占2位
    for (size_t i = 0; i < len; ++i) {
        oss << std::setw(2) << static_cast<int>(data[i]);  // 将每个字节转为2位十六进制字符串
    }
    return oss.str();  // 返回完整的十六进制编码字符串
}

std::string trimCopy(const std::string& value) {
    size_t first = 0;
    while (first < value.size() && std::isspace(static_cast<unsigned char>(value[first]))) {
        ++first;  // 跳过前导空白字符
    }
    size_t last = value.size();
    while (last > first && std::isspace(static_cast<unsigned char>(value[last - 1]))) {
        --last;  // 跳过尾随空白字符
    }
    return value.substr(first, last - first);  // 返回去除空白后的子字符串
}

void ensureParentDirectory(const std::string& path) {
    const auto pos = path.find_last_of('/');  // 查找路径中最后一个斜杠的位置
    if (pos == std::string::npos || pos == 0) {
        return;  // 没有斜杠或只有一个斜杠（根目录），不需要创建父目录
    }
    const std::string parent = path.substr(0, pos);  // 提取父目录路径
    ::mkdir(parent.c_str(), 0700);  // 创建父目录，权限700（仅所有者可读写执行）
}

} // namespace

CommandVerifier::CommandVerifier(const Config& config) {
    std::string error;
    initialize(config, error);
}

bool CommandVerifier::initialize(const Config& config, std::string& error_msg) {
    config_ = config;  // 保存配置副本供后续使用
    if (!config_.enable) {
        return true;  // 未启用验证器时直接返回成功，无需验证
    }
    if (config_.device_id.empty()) {
        error_msg = "command verifier device_id is empty";  // device_id 不能为空
        return false;
    }
    if (!isSafeId(config_.device_id)) {
        error_msg = "command verifier device_id contains invalid characters";  // device_id 包含非法字符
        return false;
    }
    if (!loadSigningKey(error_msg)) {
        return false;  // 加载签名密钥失败
    }
    if (config_.signing_key.size() < 32) {
        error_msg = "command signing key must be at least 32 bytes";  // 签名密钥长度不足
        return false;
    }
    if (config_.allowed_clock_skew_ms < 0) {
        error_msg = "allowed_clock_skew_ms must be non-negative";  // 允许时钟偏差不能为负
        return false;
    }
    if (config_.default_command_ttl_ms <= 0) {
        error_msg = "default_command_ttl_ms must be positive";  // 命令默认TTL必须为正数
        return false;
    }
    if (config_.max_records == 0) {
        error_msg = "max_records must be positive";  // 最大记录数必须为正数
        return false;
    }
    return loadReplayState(error_msg);  // 加载重放攻击防护状态
}

CommandVerifier::Result CommandVerifier::verifyAndRecord(const nlohmann::json& command) {
    Result result;  // 创建验证结果对象
    if (!config_.enable) {
        result.accepted = true;  // 未启用验证时，直接接受所有命令
        result.cmd_id = command.value("cmd_id", "");  // 记录命令ID用于日志追踪
        return result;
    }

    std::string cmd_id;  // 命令唯一标识
    std::string device_id;  // 目标设备ID
    std::string nonce;  // 随机数，防止重放攻击
    std::string signature;  // 命令签名
    if (!getStringField(command, "cmd_id", cmd_id) || !isSafeId(cmd_id)) {
        result.error_code = "INVALID_CMD_ID";  // 命令ID缺失或包含非法字符
        result.message = "missing or invalid cmd_id";
        return result;
    }
    result.cmd_id = cmd_id;  // 保存命令ID用于响应
    if (!getStringField(command, "device_id", device_id) || device_id != config_.device_id) {
        result.error_code = "WRONG_DEVICE";  // 设备ID不匹配
        result.message = "command device_id does not match this board";
        return result;
    }
    if (!getStringField(command, "nonce", nonce) || nonce.size() < 16 || nonce.size() > 128) {
        result.error_code = "INVALID_NONCE";  // Nonce长度不符合要求（16-128字节）
        result.message = "missing or invalid nonce";
        return result;
    }
    if (!getStringField(command, "signature", signature) || !isHexSha256(signature)) {
        result.error_code = "SIGNATURE_MISSING";  // 签名缺失或格式错误
        result.message = "missing or invalid command signature";
        return result;
    }

    int64_t issued_at = 0;  // 命令发布时间戳
    int64_t expires_at = 0;  // 命令过期时间戳
    if (!getInt64Field(command, "issued_at", issued_at)) {
        result.error_code = "INVALID_ISSUED_AT";  // 发布时间缺失或无效
        result.message = "missing or invalid issued_at";
        return result;
    }
    if (!getInt64Field(command, "expires_at", expires_at)) {
        expires_at = issued_at + config_.default_command_ttl_ms;  // 未指定过期时间时使用默认值
    }
    if (expires_at <= issued_at) {
        result.error_code = "INVALID_EXPIRY";  // 过期时间必须晚于发布时间
        result.message = "expires_at must be greater than issued_at";
        return result;
    }

    const int64_t now = nowMs();  // 获取当前时间戳
    if (issued_at > now + config_.allowed_clock_skew_ms) {
        result.error_code = "COMMAND_FROM_FUTURE";  // 命令发布时间在未来（时钟偏差过大）
        result.message = "issued_at is outside allowed clock skew";
        return result;
    }
    if (expires_at < now - config_.allowed_clock_skew_ms) {
        result.error_code = "COMMAND_EXPIRED";  // 命令已过期
        result.message = "command expired";
        return result;
    }

    const std::string canonical = canonicalJsonWithoutSignature(command);  // 构造规范化JSON（不含签名）
    const std::string expected = hmacSha256Hex(config_.signing_key, canonical);  // 使用HMAC计算期望签名
    if (!constantTimeEqual(signature, expected)) {
        result.error_code = "SIGNATURE_INVALID";  // 签名验证失败
        result.message = "command signature verification failed";
        return result;
    }

    const std::string cmd_hash = sha256Hex(cmd_id);  // 对命令ID做哈希，用于去重记录
    const std::string nonce_hash = sha256Hex(nonce);  // 对随机数做哈希，用于去重记录
    {
        std::lock_guard<std::mutex> lock(mutex_);  // 加锁保护重放记录表
        pruneExpiredLocked(now);  // 清理已过期的重放记录
        if (hasReplayLocked(cmd_hash, nonce_hash)) {
            result.duplicate = true;  // 标记为重复命令
            result.error_code = "DUPLICATE_COMMAND";  // 命令ID或Nonce已被使用
            result.message = "duplicate cmd_id or nonce";
            return result;
        }
        rememberLocked(cmd_hash, nonce_hash, expires_at);  // 记录新命令用于重放检测
        std::string persist_error;
        if (!persistReplayState(persist_error)) {
            replay_records_.pop_back();  // 持久化失败时回滚记录
            result.error_code = "REPLAY_STATE_WRITE_FAILED";  // 重放状态写入失败
            result.message = persist_error;
            return result;
        }
    }

    result.accepted = true;  // 所有验证通过
    return result;
}

std::string CommandVerifier::canonicalJsonWithoutSignature(nlohmann::json command) {
    command.erase("signature");  // 移除signature字段，构造用于验签的规范化JSON
    return command.dump(-1, ' ', false, nlohmann::json::error_handler_t::strict);  // 无缩进、空格分隔、严格错误处理
}

std::string CommandVerifier::hmacSha256Hex(const std::string& key, const std::string& message) {
    unsigned int len = SHA256_DIGEST_LENGTH;  // SHA256输出长度为32字节
    unsigned char digest[SHA256_DIGEST_LENGTH] = {0};  // 存储摘要结果
    HMAC(EVP_sha256(),  // 使用SHA256哈希算法
         key.data(),  // 签名密钥
         static_cast<int>(key.size()),  // 密钥长度
         reinterpret_cast<const unsigned char*>(message.data()),  // 待签名消息
         message.size(),  // 消息长度
         digest,  // 输出摘要
         &len);  // 输出摘要长度
    return hexEncode(digest, len);  // 将二进制摘要转换为十六进制字符串
}

bool CommandVerifier::constantTimeEqual(const std::string& lhs, const std::string& rhs) {
    if (lhs.size() != rhs.size()) {
        return false;  // 长度不同时提前返回，避免时序攻击
    }
    unsigned char diff = 0;  // 使用异或运算检测字节差异
    for (size_t i = 0; i < lhs.size(); ++i) {
        diff |= static_cast<unsigned char>(lhs[i] ^ rhs[i]);  // 累计所有字节差异
    }
    return diff == 0;  // 差异为0表示相等
}

int64_t CommandVerifier::nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();  // 返回自Epoch以来的毫秒数
}

bool CommandVerifier::loadSigningKey(std::string& error_msg) {
    if (!config_.signing_key_file.empty()) {
        std::ifstream f(config_.signing_key_file);  // 打开密钥文件
        if (!f.is_open()) {
            error_msg = "failed to open command signing key file";  // 文件打开失败
            return false;
        }
        std::stringstream buffer;
        buffer << f.rdbuf();  // 读取文件全部内容
        config_.signing_key = trimCopy(buffer.str());  // 去除空白后保存密钥
    }
    if (config_.signing_key.empty()) {
        error_msg = "command signing key is not configured";  // 密钥未配置
        return false;
    }
    return true;
}

bool CommandVerifier::loadReplayState(std::string& error_msg) {
    std::lock_guard<std::mutex> lock(mutex_);  // 加锁保护重放记录
    replay_records_.clear();  // 清空现有记录，重新加载
    if (config_.replay_state_file.empty()) {
        return true;  // 未配置持久化文件时直接返回
    }

    std::ifstream f(config_.replay_state_file);  // 打开重放状态文件
    if (!f.is_open()) {
        return true;  // 文件不存在时直接返回（正常情况）
    }

    try {
        nlohmann::json state = nlohmann::json::parse(f);  // 解析JSON状态文件
        if (!state.is_array()) {
            error_msg = "replay state must be a JSON array";  // 状态文件必须是数组格式
            return false;
        }
        const int64_t now = nowMs();  // 获取当前时间用于过滤过期记录
        for (const auto& item : state) {
            ReplayRecord record;  // 构建重放记录
            record.cmd_id_hash = item.value("cmd_id_hash", "");  // 命令ID哈希
            record.nonce_hash = item.value("nonce_hash", "");  // Nonce哈希
            record.expires_at = item.value("expires_at", 0LL);  // 过期时间
            if (isHexSha256(record.cmd_id_hash) &&  // 验证哈希格式正确
                    isHexSha256(record.nonce_hash) &&
                    record.expires_at >= now - config_.allowed_clock_skew_ms) {  // 过滤已过期记录
                replay_records_.push_back(record);  // 添加有效记录
            }
        }
        if (replay_records_.size() > config_.max_records) {
            const auto keep = static_cast<std::vector<ReplayRecord>::difference_type>(
                config_.max_records);  // 计算需保留的记录数
            replay_records_.erase(
                replay_records_.begin(),
                replay_records_.end() - keep);  // 删除超出的旧记录
        }
    } catch (const std::exception& e) {
        error_msg = std::string("failed to parse replay state: ") + e.what();  // JSON解析失败
        return false;
    }
    return true;
}

bool CommandVerifier::persistReplayState(std::string& error_msg) const {
    if (config_.replay_state_file.empty()) {
        return true;  // 未配置持久化文件时直接返回
    }
    ensureParentDirectory(config_.replay_state_file);  // 确保父目录存在
    const std::string tmp = config_.replay_state_file + ".tmp";  // 临时文件名（原子写入）
    nlohmann::json state = nlohmann::json::array();  // 创建JSON数组
    for (const auto& record : replay_records_) {
        state.push_back({  // 添加每条重放记录
            {"cmd_id_hash", record.cmd_id_hash},  // 命令ID哈希
            {"nonce_hash", record.nonce_hash},  // Nonce哈希
            {"expires_at", record.expires_at},  // 过期时间
        });
    }

    {
        std::ofstream f(tmp, std::ios::trunc);  // 打开临时文件（截断模式）
        if (!f.is_open()) {
            error_msg = "failed to open replay state temp file";  // 文件打开失败
            return false;
        }
        f << state.dump(2) << '\n';  // 写入格式化的JSON（2空格缩进）
        if (!f.good()) {
            error_msg = "failed to write replay state";  // 写入失败
            return false;
        }
    }
    ::chmod(tmp.c_str(), 0600);  // 设置临时文件权限（仅所有者可读写）
    if (std::rename(tmp.c_str(), config_.replay_state_file.c_str()) != 0) {  // 原子替换旧文件
        error_msg = "failed to replace replay state file";  // 重命名失败
        std::remove(tmp.c_str());  // 清理临时文件
        return false;
    }
    return true;
}

void CommandVerifier::pruneExpiredLocked(int64_t now_ms) {
    replay_records_.erase(  // 删除满足条件的元素
        std::remove_if(replay_records_.begin(), replay_records_.end(),  // 使用remove_if算法
            [this, now_ms](const ReplayRecord& record) {
                return record.expires_at < now_ms - config_.allowed_clock_skew_ms;  // 删除已过期记录
            }),
        replay_records_.end());
    if (replay_records_.size() > config_.max_records) {  // 如果记录数超过上限
        const auto keep = static_cast<std::vector<ReplayRecord>::difference_type>(
            config_.max_records);  // 计算需保留数量
        replay_records_.erase(
            replay_records_.begin(),
            replay_records_.end() - keep);  // 删除最旧的记录
    }
}

bool CommandVerifier::hasReplayLocked(const std::string& cmd_hash, const std::string& nonce_hash) const {
    for (const auto& record : replay_records_) {  // 遍历所有重放记录
        if (constantTimeEqual(record.cmd_id_hash, cmd_hash) ||  // 比较命令ID哈希
                constantTimeEqual(record.nonce_hash, nonce_hash)) {  // 或比较Nonce哈希
            return true;  // 找到重复记录
        }
    }
    return false;  // 未找到重复记录
}

void CommandVerifier::rememberLocked(
        const std::string& cmd_hash,
        const std::string& nonce_hash,
        int64_t expires_at) {
    replay_records_.push_back({cmd_hash, nonce_hash, expires_at});  // 添加新记录
    if (replay_records_.size() > config_.max_records) {  // 超过最大记录数
        replay_records_.erase(replay_records_.begin());  // 删除最早的记录（FIFO）
    }
}

std::string CommandVerifier::sha256Hex(const std::string& value) {
    unsigned char digest[SHA256_DIGEST_LENGTH] = {0};  // 存储SHA256摘要
    SHA256(reinterpret_cast<const unsigned char*>(value.data()), value.size(), digest);  // 计算SHA256哈希
    return hexEncode(digest, SHA256_DIGEST_LENGTH);  // 转换为十六进制字符串
}

bool CommandVerifier::isHexSha256(const std::string& value) {
    if (value.size() != 64) {
        return false;  // SHA256十六进制字符串长度必须为64
    }
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return std::isxdigit(ch) != 0;  // 所有字符必须是十六进制数字
    });
}

bool CommandVerifier::isSafeId(const std::string& value) {
    if (value.empty() || value.size() > 128 || value.find("..") != std::string::npos) {  // 检查长度和路径遍历
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return std::isalnum(ch) || ch == '_' || ch == '-' || ch == '.' || ch == ':';  // 仅允许字母数字和特定符号
    });
}

bool CommandVerifier::getStringField(const nlohmann::json& command, const char* key, std::string& value) {
    auto it = command.find(key);  // 查找指定键
    if (it == command.end() || !it->is_string()) {  // 键不存在或不是字符串类型
        return false;
    }
    value = it->get<std::string>();  // 提取字符串值
    return true;
}

bool CommandVerifier::getInt64Field(const nlohmann::json& command, const char* key, int64_t& value) {
    auto it = command.find(key);  // 查找指定键
    if (it == command.end() || !it->is_number_integer()) {  // 键不存在或不是整数类型
        return false;
    }
    value = it->get<int64_t>();  // 提取64位整数值
    return true;
}

} // namespace remote
