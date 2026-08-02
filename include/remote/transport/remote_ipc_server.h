/**
 * @file remote_ipc_server.h
 * @brief edge-agent 与 video-ai 的版本化 Unix Domain Socket IPC 服务端
 *
 * 功能 (OPS-002)：
 *   - 基于 Unix Domain Socket (UDS) 提供高性能本地进程间通信
 *   - 请求 Schema / 协议版本校验 (ipc_version)
 *   - cmd_id 去重与超时丢弃 (cmd_id timeout)
 *   - 消息最大字节数限制 (max_message_size 保护)
 *   - UDS 文件权限控制与 SO_PEERCRED 对端凭据校验
 *   - 独立后台线程与有界队列，确保零阻塞视频实时路径
 */

#pragma once

#include "remote/command/error_codes.h"  // 错误码定义
#include <nlohmann/json.hpp>  // JSON处理库

#include <string>  // 标准字符串
#include <vector>  // 动态数组
#include <memory>  // 智能指针
#include <atomic>  // 原子变量
#include <thread>  // 线程
#include <mutex>  // 互斥锁
#include <functional>  // 函数对象
#include <chrono>  // 时间库
#include <sys/types.h>  // POSIX类型定义
#include <sys/stat.h>  // 文件状态

namespace remote {  // 远程管理模块命名空间

// ============================================================================
// RemoteIPCServer: edge-agent 与 video-ai 的版本化 Unix Domain Socket IPC 服务端
//
// 功能 (OPS-002)：
//   - 基于 Unix Domain Socket (UDS) 提供高性能本地进程间通信
//   - 请求 Schema / 协议版本校验 (ipc_version)
//   - cmd_id 去重与超时丢弃 (cmd_id timeout)
//   - 消息最大字节数限制 (max_message_size 保护)
//   - UDS 文件权限控制与 SO_PEERCRED 对端凭据校验
//   - 独立后台线程与有界队列，确保零阻塞视频实时路径
// ============================================================================
class RemoteIPCServer {
public:
    // IPC 服务配置
    struct Config {
        std::string socket_path = "/tmp/video_ai_ipc.sock";  // Unix Domain Socket 文件路径，edge-agent 和 video-ai 通过此 socket 通信
        std::string protocol_version = "1.0";  // 协议版本号，客户端与服务端版本必须匹配
        size_t max_message_size = 1024 * 1024; // 1MB，最大消息大小限制，防止内存耗尽攻击
        int max_pending_requests = 64;  // 待处理请求队列最大长度，超出后拒绝新请求
        int default_timeout_ms = 5000;  // 默认请求超时时间（毫秒），超时后返回 TIMEOUT 状态
        mode_t socket_permissions = 0660;  // Socket 文件权限（所有者和组可读写），控制哪些进程可连接
        bool check_peer_credentials = true;  // 是否验证对端进程凭据（PID/UID/GID），防止伪装攻击
    };

    // IPC 请求包
    struct Request {
        std::string ipc_version;  // 协议版本号，必须与服务端版本匹配，否则返回 INVALID_VERSION
        std::string cmd_id;  // 命令唯一标识符，用于去重和追踪，超时后从缓存中移除
        std::string command;  // 命令类型名称，如 "UPDATE_MODEL"、"SET_CONFIG" 等
        int64_t timestamp_ms = 0;  // 客户端发送时间戳（毫秒），用于超时检测
        int64_t timeout_ms = 5000;  // 命令期望的超时时间（毫秒），超过后客户端可重试
        nlohmann::json payload;  // 命令参数字段，JSON 格式，包含具体操作参数
    };

    // IPC 响应包
    struct Response {
        std::string ipc_version = "1.0";  // 协议版本号，客户端用于验证响应格式兼容性
        std::string cmd_id;  // 关联的请求命令ID，客户端用于匹配响应与请求
        std::string status = "SUCCESS"; // SUCCESS, FAILED, TIMEOUT, INVALID_VERSION, OVERSIZED, EXPIRED, BAD_REQUEST, DUPLICATE
        ErrorCode error_code = ErrorCode::SUCCESS;  // 结构化错误码，用于程序化错误处理
        std::string error_message;  // 错误描述信息，用于日志记录和调试
        nlohmann::json result;  // 命令执行结果数据，JSON 格式，成功时包含返回数据

        nlohmann::json toJson() const {  // 序列化为 JSON 格式，用于网络传输或日志输出
            nlohmann::json j;
            j["ipc_version"] = ipc_version;
            j["cmd_id"] = cmd_id;
            j["status"] = status;
            j["error_code"] = static_cast<int>(error_code);
            j["error_message"] = error_message;
            j["result"] = result;
            return j;
        }

        static Response makeError(  // 工厂方法，快速创建错误响应
            const std::string& cmd_id,
            const std::string& status,
            ErrorCode err_code,
            const std::string& err_msg,
            const std::string& ipc_ver = "1.0"
        ) {
            Response resp;
            resp.ipc_version = ipc_ver;
            resp.cmd_id = cmd_id;
            resp.status = status;
            resp.error_code = err_code;
            resp.error_message = err_msg;
            return resp;
        }
    };

    // 业务请求回调处理器签名
    using RequestHandler = std::function<Response(const Request& request)>;

    // 构造/析构
    RemoteIPCServer();  // 默认构造函数，使用默认配置创建 IPC 服务端
    explicit RemoteIPCServer(const Config& config);  // 带配置构造函数，直接使用指定配置初始化
    ~RemoteIPCServer();  // 析构函数，自动停止服务并清理资源

    // 启动服务 (监听 Unix Socket)
    bool start(const std::string& socket_path = "");  // 创建 socket、绑定地址、启动后台监听线程

    // 停止服务并清理套接字文件
    void stop();  // 停止监听线程，关闭 socket，删除 socket 文件

    // 检查服务是否运行中
    bool isRunning() const { return running_.load(); }  // 返回服务运行状态，true 表示正在监听

    // 设置请求处理器
    void setRequestHandler(RequestHandler handler) { request_handler_ = std::move(handler); }  // 注册业务回调，处理收到的请求

    // 获取配置
    const Config& getConfig() const { return config_; }  // 返回当前服务配置（只读）

    // 运行时统计信息
    struct Stats {
        uint64_t requests_total = 0;  // 收到的请求总数（成功+失败）
        uint64_t requests_success = 0;  // 成功处理的请求数
        uint64_t requests_failed = 0;  // 处理失败的请求数（业务逻辑错误）
        uint64_t requests_invalid_version = 0;  // 协议版本不匹配的请求数
        uint64_t requests_expired = 0;  // 超时过期的请求数
        uint64_t requests_oversized = 0;  // 超出大小限制的请求数
        uint64_t requests_duplicate = 0;  // 重复命令ID的请求数
        uint64_t active_connections = 0;  // 当前活跃连接数
    };
    Stats getStats() const;  // 获取当前运行时统计信息（原子读取保证线程安全）

    // 解析 JSON 请求数据
    static bool parseRequest(const std::string& raw_json, Request& req, std::string& err_msg);  // 将原始 JSON 字符串解析为 Request 结构体，失败时返回 false 并填充错误信息

private:
    void serverLoop();  // 后台线程主循环：接受连接、处理客户端请求
    void handleClient(int client_fd);  // 处理单个客户端连接：读取请求、调用回调、返回响应
    bool readMessage(int fd, std::string& out_msg);  // 从文件描述符读取完整消息（处理粘包）
    bool writeMessage(int fd, const std::string& msg);  // 向文件描述符写入消息（处理分片）
    bool validatePeerCredentials(int client_fd, pid_t& pid, uid_t& uid, gid_t& gid);  // 使用 SO_PEERCRED 获取并验证对端进程凭据

    bool checkAndRecordCmdId(const std::string& cmd_id, int64_t timeout_ms);  // 检查命令ID是否重复，未重复则记录到缓存
    void cleanupExpiredCmdIds();  // 清理已超时的命令ID记录，防止内存泄漏

private:
    Config config_;  // IPC 服务配置，包含 socket 路径、协议版本、大小限制等参数
    std::atomic<bool> running_{false};  // 服务运行状态标志，false 时线程退出
    int server_fd_{-1};  // 服务端 socket 文件描述符，-1 表示未初始化
    std::thread server_thread_;  // 后台监听线程，负责 accept 新连接
    RequestHandler request_handler_;  // 业务请求处理器回调，由外部设置

    // 统计指标 (线程安全)
    std::atomic<uint64_t> requests_total_{0};  // 收到的请求总数
    std::atomic<uint64_t> requests_success_{0};  // 成功处理的请求数
    std::atomic<uint64_t> requests_failed_{0};  // 处理失败的请求数
    std::atomic<uint64_t> requests_invalid_version_{0};  // 协议版本不匹配的请求数
    std::atomic<uint64_t> requests_expired_{0};  // 超时过期的请求数
    std::atomic<uint64_t> requests_oversized_{0};  // 超出大小限制的请求数
    std::atomic<uint64_t> requests_duplicate_{0};  // 重复命令ID的请求数
    std::atomic<uint64_t> active_connections_{0};  // 当前活跃连接数

    // cmd_id 去重与超时记录
    struct ProcessedCmd {  // 已处理命令记录
        std::string cmd_id;  // 命令唯一标识符
        int64_t expire_time_ms;  // 过期时间戳（毫秒），用于超时清理
    };
    mutable std::mutex cmd_mutex_;  // 保护命令ID缓存的互斥锁
    std::vector<ProcessedCmd> processed_cmds_;  // 已处理命令ID列表，用于去重检测
};

} // namespace remote
