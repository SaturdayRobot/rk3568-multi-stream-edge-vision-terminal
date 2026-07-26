#include "remote/remote_ipc_server.h"

#include <iostream>
#include <sstream>
#include <algorithm>
#include <cstring>
#include <cerrno>

#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <netinet/in.h>

#if defined(__linux__)
#include <sys/types.h>
#endif

namespace remote {

// ============================================================================
// 构造与析构
// ============================================================================
RemoteIPCServer::RemoteIPCServer()
    : config_(Config()) {
}

RemoteIPCServer::RemoteIPCServer(const Config& config)
    : config_(config) {
}

RemoteIPCServer::~RemoteIPCServer() {
    stop();
}

// ============================================================================
// 启动 IPC 服务
// ============================================================================
bool RemoteIPCServer::start(const std::string& socket_path) {
    if (running_.load()) {
        std::cerr << "RemoteIPCServer: already running" << std::endl;
        return true;
    }

    if (!socket_path.empty()) {
        config_.socket_path = socket_path;
    }

    // 1. 删除残留的 socket 文件
    ::unlink(config_.socket_path.c_str());

    // 2. 创建 Unix Domain Socket
    server_fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (server_fd_ < 0) {
        std::cerr << "RemoteIPCServer: failed to create AF_UNIX socket: " << strerror(errno) << std::endl;
        return false;
    }

    // 3. 绑定 socket 地址
    struct sockaddr_un addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, config_.socket_path.c_str(), sizeof(addr.sun_path) - 1);

    if (::bind(server_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "RemoteIPCServer: failed to bind socket (" << config_.socket_path << "): " << strerror(errno) << std::endl;
        ::close(server_fd_);
        server_fd_ = -1;
        return false;
    }

    // 4. 设置 socket 文件安全权限 (OPS-002: 默认 0660)
    ::chmod(config_.socket_path.c_str(), config_.socket_permissions);

    // 5. 监听连接
    if (::listen(server_fd_, config_.max_pending_requests) < 0) {
        std::cerr << "RemoteIPCServer: failed to listen on socket: " << strerror(errno) << std::endl;
        ::close(server_fd_);
        ::unlink(config_.socket_path.c_str());
        server_fd_ = -1;
        return false;
    }

    running_.store(true);

    // 6. 启动后台独立监听线程 (隔离视频主处理链)
    server_thread_ = std::thread(&RemoteIPCServer::serverLoop, this);

    std::cout << "RemoteIPCServer: listening on UDS socket " << config_.socket_path
              << " (protocol version " << config_.protocol_version << ")" << std::endl;
    return true;
}

// ============================================================================
// 停止 IPC 服务
// ============================================================================
void RemoteIPCServer::stop() {
    if (!running_.load()) {
        return;
    }

    running_.store(false);

    if (server_fd_ >= 0) {
        ::shutdown(server_fd_, SHUT_RDWR);
        ::close(server_fd_);
        server_fd_ = -1;
    }

    if (server_thread_.joinable()) {
        server_thread_.join();
    }

    ::unlink(config_.socket_path.c_str());
    std::cout << "RemoteIPCServer: stopped and cleaned up socket " << config_.socket_path << std::endl;
}

// ============================================================================
// 服务主循环
// ============================================================================
void RemoteIPCServer::serverLoop() {
    while (running_.load()) {
        struct sockaddr_un client_addr;
        socklen_t client_len = sizeof(client_addr);

        int client_fd = ::accept(server_fd_, reinterpret_cast<struct sockaddr*>(&client_addr), &client_len);
        if (client_fd < 0) {
            if (!running_.load()) break;
            if (errno == EINTR || errno == EAGAIN) continue;
            std::cerr << "RemoteIPCServer: accept error: " << strerror(errno) << std::endl;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }

        // 创建分离线程处理客户端请求，防止阻塞 accept 线程
        std::thread client_thread(&RemoteIPCServer::handleClient, this, client_fd);
        client_thread.detach();
    }
}

// ============================================================================
// 对端凭据校验 (Linux SO_PEERCRED)
// ============================================================================
bool RemoteIPCServer::validatePeerCredentials(int client_fd, pid_t& pid, uid_t& uid, gid_t& gid) {
    pid = -1;
    uid = -1;
    gid = -1;

#if defined(__linux__)
    struct ucred cred;
    socklen_t len = sizeof(cred);
    if (::getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0) {
        pid = cred.pid;
        uid = cred.uid;
        gid = cred.gid;
        return true;
    }
#endif
    return false;
}

// ============================================================================
// 帧读取 (支持 4 字节 Big-Endian 长度前缀与换行截断降级)
// ============================================================================
bool RemoteIPCServer::readMessage(int fd, std::string& out_msg) {
    out_msg.clear();
    if (fd < 0) return false;

    char peek_buf[4];
    ssize_t npeek = ::recv(fd, peek_buf, 4, MSG_PEEK);
    if (npeek <= 0) {
        return false;
    }

    if (npeek == 4) {
        uint32_t net_len = 0;
        std::memcpy(&net_len, peek_buf, 4);
        uint32_t payload_len = ntohl(net_len);

        // 如果开头不是 JSON 的起始字符 '{'，判定为长度前缀帧
        if (peek_buf[0] != '{' && peek_buf[0] != ' ' && peek_buf[0] != '\t' && peek_buf[0] != '\n') {
            if (payload_len > config_.max_message_size) {
                requests_oversized_++;
                return false;
            }

            char dummy[4];
            if (::read(fd, dummy, 4) != 4) return false;

            out_msg.resize(payload_len);
            size_t bytes_read = 0;
            while (bytes_read < payload_len) {
                ssize_t r = ::read(fd, &out_msg[bytes_read], payload_len - bytes_read);
                if (r <= 0) return false;
                bytes_read += r;
            }
            return true;
        }
    }

    // 降级: 逐块读取普通 JSON
    char buf[1024];
    while (out_msg.size() <= config_.max_message_size) {
        ssize_t r = ::read(fd, buf, sizeof(buf));
        if (r <= 0) break;
        out_msg.append(buf, r);

        if (!out_msg.empty() && out_msg.back() == '\n') {
            out_msg.pop_back();
            if (!out_msg.empty() && out_msg.back() == '\r') {
                out_msg.pop_back();
            }
            break;
        }
    }

    if (out_msg.size() > config_.max_message_size) {
        requests_oversized_++;
        return false;
    }

    return !out_msg.empty();
}

// ============================================================================
// 帧写入
// ============================================================================
bool RemoteIPCServer::writeMessage(int fd, const std::string& msg) {
    if (fd < 0) return false;

    uint32_t len = static_cast<uint32_t>(msg.size());
    uint32_t net_len = htonl(len);

    std::string frame;
    frame.reserve(4 + msg.size());
    frame.append(reinterpret_cast<const char*>(&net_len), 4);
    frame.append(msg);

    size_t total_written = 0;
    while (total_written < frame.size()) {
        ssize_t w = ::write(fd, frame.data() + total_written, frame.size() - total_written);
        if (w <= 0) return false;
        total_written += w;
    }
    return true;
}

// ============================================================================
// 解析 JSON 请求
// ============================================================================
bool RemoteIPCServer::parseRequest(const std::string& raw_json, Request& req, std::string& err_msg) {
    try {
        auto j = nlohmann::json::parse(raw_json);
        if (!j.is_object()) {
            err_msg = "Root element is not a JSON object";
            return false;
        }

        if (j.contains("ipc_version") && j["ipc_version"].is_string()) {
            req.ipc_version = j["ipc_version"].get<std::string>();
        } else {
            req.ipc_version = "";
        }

        if (j.contains("cmd_id") && j["cmd_id"].is_string()) {
            req.cmd_id = j["cmd_id"].get<std::string>();
        } else {
            err_msg = "Missing or invalid 'cmd_id' field";
            return false;
        }

        if (j.contains("command") && j["command"].is_string()) {
            req.command = j["command"].get<std::string>();
        } else if (j.contains("type") && j["type"].is_string()) {
            req.command = j["type"].get<std::string>();
        } else {
            err_msg = "Missing or invalid 'command' field";
            return false;
        }

        if (j.contains("timestamp_ms") && j["timestamp_ms"].is_number()) {
            req.timestamp_ms = j["timestamp_ms"].get<int64_t>();
        }

        if (j.contains("timeout_ms") && j["timeout_ms"].is_number()) {
            req.timeout_ms = j["timeout_ms"].get<int64_t>();
        } else {
            req.timeout_ms = 5000;
        }

        if (j.contains("payload")) {
            req.payload = j["payload"];
        } else {
            req.payload = nlohmann::json::object();
        }

        return true;
    } catch (const std::exception& e) {
        err_msg = std::string("JSON parse exception: ") + e.what();
        return false;
    }
}

// ============================================================================
// cmd_id 去重与超时记录
// ============================================================================
bool RemoteIPCServer::checkAndRecordCmdId(const std::string& cmd_id, int64_t timeout_ms) {
    if (cmd_id.empty()) return true;

    std::lock_guard<std::mutex> lock(cmd_mutex_);
    cleanupExpiredCmdIds();

    int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    for (const auto& item : processed_cmds_) {
        if (item.cmd_id == cmd_id) {
            return false; // 重复 cmd_id
        }
    }

    int64_t expire_at = now_ms + std::max<int64_t>(timeout_ms, 60000);
    processed_cmds_.push_back({cmd_id, expire_at});
    return true;
}

void RemoteIPCServer::cleanupExpiredCmdIds() {
    int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    processed_cmds_.erase(
        std::remove_if(processed_cmds_.begin(), processed_cmds_.end(),
            [now_ms](const ProcessedCmd& item) {
                return now_ms > item.expire_time_ms;
            }),
        processed_cmds_.end());
}

// ============================================================================
// 处理单个客户端
// ============================================================================
void RemoteIPCServer::handleClient(int client_fd) {
    active_connections_++;

    pid_t peer_pid = -1;
    uid_t peer_uid = -1;
    gid_t peer_gid = -1;
    if (config_.check_peer_credentials) {
        validatePeerCredentials(client_fd, peer_pid, peer_uid, peer_gid);
    }

    std::string raw_msg;
    if (!readMessage(client_fd, raw_msg)) {
        if (raw_msg.size() > config_.max_message_size) {
            Response err = Response::makeError("", "OVERSIZED", ErrorCode::CONFIG_INVALID, "Payload size exceeds limit", config_.protocol_version);
            writeMessage(client_fd, err.toJson().dump());
        }
        ::close(client_fd);
        active_connections_--;
        return;
    }

    requests_total_++;

    Request req;
    std::string parse_err;
    Response resp;

    if (!parseRequest(raw_msg, req, parse_err)) {
        requests_failed_++;
        resp = Response::makeError("", "BAD_REQUEST", ErrorCode::CONFIG_PARSE_FAILED, "Failed to parse IPC request: " + parse_err, config_.protocol_version);
    } else {
        // 1. 协议版本校验 (OPS-002)
        std::string server_major = config_.protocol_version.substr(0, config_.protocol_version.find('.'));
        std::string req_major = req.ipc_version.empty() ? server_major : req.ipc_version.substr(0, req.ipc_version.find('.'));

        if (req_major != server_major) {
            requests_invalid_version_++;
            resp = Response::makeError(req.cmd_id, "INVALID_VERSION", ErrorCode::VERSION_INVALID, "Unsupported IPC protocol version: " + req.ipc_version + " (server: " + config_.protocol_version + ")", config_.protocol_version);
        } else {
            // 2. 超时 / 过期检查 (OPS-002)
            int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();

            if (req.timestamp_ms > 0 && req.timeout_ms > 0 && (now_ms > req.timestamp_ms + req.timeout_ms)) {
                requests_expired_++;
                resp = Response::makeError(req.cmd_id, "EXPIRED", ErrorCode::TIMEOUT, "IPC request timed out / expired", config_.protocol_version);
            } else if (!checkAndRecordCmdId(req.cmd_id, req.timeout_ms)) {
                // 3. cmd_id 去重检查
                requests_duplicate_++;
                resp = Response::makeError(req.cmd_id, "DUPLICATE", ErrorCode::CONFIG_INVALID, "Duplicate cmd_id: " + req.cmd_id, config_.protocol_version);
            } else {
                // 4. 执行业务回调函数
                if (request_handler_) {
                    try {
                        resp = request_handler_(req);
                        if (resp.ipc_version.empty()) resp.ipc_version = config_.protocol_version;
                        if (resp.cmd_id.empty()) resp.cmd_id = req.cmd_id;
                        if (resp.status == "SUCCESS") {
                            requests_success_++;
                        } else {
                            requests_failed_++;
                        }
                    } catch (const std::exception& ex) {
                        requests_failed_++;
                        resp = Response::makeError(req.cmd_id, "FAILED", ErrorCode::INTERNAL_ERROR, "IPC handler exception: " + std::string(ex.what()), config_.protocol_version);
                    }
                } else {
                    requests_failed_++;
                    resp = Response::makeError(req.cmd_id, "FAILED", ErrorCode::INTERNAL_ERROR, "No IPC request handler registered", config_.protocol_version);
                }
            }
        }
    }

    writeMessage(client_fd, resp.toJson().dump());
    ::close(client_fd);
    active_connections_--;
}

// ============================================================================
// 获取统计信息
// ============================================================================
RemoteIPCServer::Stats RemoteIPCServer::getStats() const {
    Stats stats;
    stats.requests_total = requests_total_.load();
    stats.requests_success = requests_success_.load();
    stats.requests_failed = requests_failed_.load();
    stats.requests_invalid_version = requests_invalid_version_.load();
    stats.requests_expired = requests_expired_.load();
    stats.requests_oversized = requests_oversized_.load();
    stats.requests_duplicate = requests_duplicate_.load();
    stats.active_connections = active_connections_.load();
    return stats;
}

} // namespace remote
