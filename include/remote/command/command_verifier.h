/**
 * @file command_verifier.h
 * @brief Board-side verification for remote command envelopes.
 *
 * 远程命令验签与防重放攻击模块。
 * 功能：
 *   - HMAC-SHA256命令签名验证
 *   - 防重放攻击（nonce + cmd_id组合去重）
 *   - 时间戳校验与时钟偏移容忍
 *   - 常数时间比较防止时序攻击
 */

#pragma once

#include <cstdint>  // int64_t等整数类型
#include <mutex>  // std::mutex互斥锁
#include <string>  // std::string字符串
#include <vector>  // std::vector容器

#include <nlohmann/json.hpp>  // JSON处理库

namespace remote {  // 远程管理模块命名空间

// ============================================================================
// CommandVerifier: 远程命令验签与防重放攻击器
// ============================================================================
class CommandVerifier {
public:
    // 配置结构
    struct Config {  // 验签器配置参数
        bool enable = true;  // 是否启用验签功能，为false时跳过所有验签流程
        std::string device_id;  // 设备ID，用于验证命令目标设备是否匹配
        std::string signing_key;  // 签名密钥（内存中），优先级高于文件加载
        std::string signing_key_file;  // 签名密钥文件路径，从文件加载到内存
        std::string replay_state_file =  // 重放状态文件路径，用于持久化防重放记录，重启后保留
            "/userdata/rk3568_inspection_terminal/credentials/command_replay_state.json";
        int64_t allowed_clock_skew_ms = 300000;  // 允许的时钟偏移（毫秒），5分钟容忍度，容忍板端与服务器时间差
        int64_t default_command_ttl_ms = 300000;  // 默认命令有效期（毫秒），超过此时间命令判定过期失效
        size_t max_records = 4096;  // 最大重放记录条数，控制内存使用上限，超出后自动清理旧记录
    };

    // 验签结果
    struct Result {  // 命令验签结果，包含验签是否通过及详细信息
        bool accepted = false;  // 是否通过验签，为true时命令可执行
        bool duplicate = false;  // 是否为重复命令（已处理过的命令）
        std::string cmd_id;  // 命令ID，用于日志追踪和问题排查
        std::string error_code;  // 错误码，如HMAC_INVALID、TIMESTAMP_EXPIRED、DEVICE_MISMATCH等
        std::string message;  // 错误消息，描述验签失败的具体原因
    };

    CommandVerifier() = default;  // 默认构造函数，创建未初始化的验签器实例
    explicit CommandVerifier(const Config& config);  // 带配置的构造函数，创建并初始化验签器

    // 初始化验签器
    bool initialize(const Config& config, std::string& error_msg);  // 加载密钥文件和重放状态文件

    // 验证并记录命令（防重放）
    Result verifyAndRecord(const nlohmann::json& command);  // 执行完整验签流程：验签+防重放+时间戳检查

    // 获取配置
    const Config& config() const { return config_; }  // 返回当前验签器配置（只读）

    // 静态工具函数
    static std::string canonicalJsonWithoutSignature(nlohmann::json command);  // 移除signature字段后序列化为规范JSON，用于验签计算
    static std::string hmacSha256Hex(const std::string& key, const std::string& message);  // 计算HMAC-SHA256，返回64字符十六进制字符串
    static bool constantTimeEqual(const std::string& lhs, const std::string& rhs);  // 常数时间字符串比较，防止时序攻击泄露密钥信息
    static int64_t nowMs();  // 获取当前系统时间戳（毫秒），用于时间戳校验

private:
    // 重放记录结构
    struct ReplayRecord {  // 已处理命令记录，用于防重放检测
        std::string cmd_id_hash;  // 命令ID的SHA256哈希（64字符），存储哈希而非原始ID以保护隐私
        std::string nonce_hash;  // Nonce的SHA256哈希，防止攻击者预测nonce值
        int64_t expires_at = 0;  // 过期时间戳（毫秒），过期后自动清理释放内存
    };

    // 加载签名密钥
    bool loadSigningKey(std::string& error_msg);  // 从config_.signing_key_file文件读取密钥到内存

    // 加载重放状态
    bool loadReplayState(std::string& error_msg);  // 从config_.replay_state_file恢复防重放记录列表

    // 持久化重放状态
    bool persistReplayState(std::string& error_msg) const;  // 将当前重放记录写入文件，重启后可恢复

    // 清理过期记录（加锁版本）
    void pruneExpiredLocked(int64_t now_ms);  // 删除已过期记录和超出max_records限制的旧记录

    // 检查是否重放（加锁版本）
    bool hasReplayLocked(const std::string& cmd_hash, const std::string& nonce_hash) const;  // 检查命令ID+nonce组合是否已处理过

    // 记录已处理命令（加锁版本）
    void rememberLocked(const std::string& cmd_hash, const std::string& nonce_hash, int64_t expires_at);  // 添加新的重放记录到内存和文件

    // 计算字符串SHA256十六进制
    static std::string sha256Hex(const std::string& value);  // 返回64字符十六进制字符串，用于哈希计算

    // 验证是否为合法SHA256十六进制
    static bool isHexSha256(const std::string& value);  // 必须是64字符十六进制字符串，否则拒绝

    // 验证是否为安全的ID格式
    static bool isSafeId(const std::string& value);  // 只允许字母数字和特定符号，长度限制64字符，防止注入攻击

    // 从JSON获取字符串字段
    static bool getStringField(const nlohmann::json& command, const char* key, std::string& value);  // 安全获取字符串字段，不存在时返回false

    // 从JSON获取int64字段
    static bool getInt64Field(const nlohmann::json& command, const char* key, int64_t& value);  // 安全获取整数字段，不存在时返回false

private:
    Config config_;  // 验签器配置，包含密钥路径、重放状态文件、时钟偏移容忍度等参数
    std::vector<ReplayRecord> replay_records_;  // 重放记录列表（内存缓存），持久化到文件用于跨进程恢复
    mutable std::mutex mutex_;  // 保护重放记录的互斥锁，确保多线程安全访问
};

} // namespace remote  // 结束远程管理命名空间
