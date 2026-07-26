#pragma once

#include "remote/error_codes.h"
#include <nlohmann/json.hpp>

#include <string>
#include <vector>
#include <memory>
#include <atomic>
#include <thread>
#include <mutex>
#include <functional>
#include <chrono>
#include <sys/types.h>
#include <sys/stat.h>

namespace remote {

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
        std::string socket_path = "/tmp/video_ai_ipc.sock";
        std::string protocol_version = "1.0";
        size_t max_message_size = 1024 * 1024; // 1MB
        int max_pending_requests = 64;
        int default_timeout_ms = 5000;
        mode_t socket_permissions = 0660;
        bool check_peer_credentials = true;
    };

    // IPC 请求包
    struct Request {
        std::string ipc_version;
        std::string cmd_id;
        std::string command;
        int64_t timestamp_ms = 0;
        int64_t timeout_ms = 5000;
        nlohmann::json payload;
    };

    // IPC 响应包
    struct Response {
        std::string ipc_version = "1.0";
        std::string cmd_id;
        std::string status = "SUCCESS"; // SUCCESS, FAILED, TIMEOUT, INVALID_VERSION, OVERSIZED, EXPIRED, BAD_REQUEST, DUPLICATE
        ErrorCode error_code = ErrorCode::SUCCESS;
        std::string error_message;
        nlohmann::json result;

        nlohmann::json toJson() const {
            nlohmann::json j;
            j["ipc_version"] = ipc_version;
            j["cmd_id"] = cmd_id;
            j["status"] = status;
            j["error_code"] = static_cast<int>(error_code);
            j["error_message"] = error_message;
            j["result"] = result;
            return j;
        }

        static Response makeError(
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
    RemoteIPCServer();
    explicit RemoteIPCServer(const Config& config);
    ~RemoteIPCServer();

    // 启动服务 (监听 Unix Socket)
    bool start(const std::string& socket_path = "");

    // 停止服务并清理套接字文件
    void stop();

    // 检查服务是否运行中
    bool isRunning() const { return running_.load(); }

    // 设置请求处理器
    void setRequestHandler(RequestHandler handler) { request_handler_ = std::move(handler); }

    // 获取配置
    const Config& getConfig() const { return config_; }

    // 运行时统计信息
    struct Stats {
        uint64_t requests_total = 0;
        uint64_t requests_success = 0;
        uint64_t requests_failed = 0;
        uint64_t requests_invalid_version = 0;
        uint64_t requests_expired = 0;
        uint64_t requests_oversized = 0;
        uint64_t requests_duplicate = 0;
        uint64_t active_connections = 0;
    };
    Stats getStats() const;

    // 解析 JSON 请求数据
    static bool parseRequest(const std::string& raw_json, Request& req, std::string& err_msg);

private:
    void serverLoop();
    void handleClient(int client_fd);
    bool readMessage(int fd, std::string& out_msg);
    bool writeMessage(int fd, const std::string& msg);
    bool validatePeerCredentials(int client_fd, pid_t& pid, uid_t& uid, gid_t& gid);

    bool checkAndRecordCmdId(const std::string& cmd_id, int64_t timeout_ms);
    void cleanupExpiredCmdIds();

private:
    Config config_;
    std::atomic<bool> running_{false};
    int server_fd_{-1};
    std::thread server_thread_;
    RequestHandler request_handler_;

    // 统计指标 (线程安全)
    std::atomic<uint64_t> requests_total_{0};
    std::atomic<uint64_t> requests_success_{0};
    std::atomic<uint64_t> requests_failed_{0};
    std::atomic<uint64_t> requests_invalid_version_{0};
    std::atomic<uint64_t> requests_expired_{0};
    std::atomic<uint64_t> requests_oversized_{0};
    std::atomic<uint64_t> requests_duplicate_{0};
    std::atomic<uint64_t> active_connections_{0};

    // cmd_id 去重与超时记录
    struct ProcessedCmd {
        std::string cmd_id;
        int64_t expire_time_ms;
    };
    mutable std::mutex cmd_mutex_;
    std::vector<ProcessedCmd> processed_cmds_;
};

} // namespace remote
