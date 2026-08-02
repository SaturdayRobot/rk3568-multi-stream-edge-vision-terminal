#include "remote/transport/remote_ipc_server.h"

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
    : config_(Config()) {  // 使用默认配置初始化，确保 config_ 成员变量被正确构造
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
    if (running_.load()) {  // 检查服务是否已在运行，防止重复启动
        std::cerr << "RemoteIPCServer: already running" << std::endl;
        return true;  // 返回 true 表示服务已就绪（不是错误状态）
    }

    if (!socket_path.empty()) {  // 如果传入了自定义 socket 路径，则更新配置
        config_.socket_path = socket_path;
    }

    // 1. 删除残留的 socket 文件，防止 bind 失败
    ::unlink(config_.socket_path.c_str());

    // 2. 创建 Unix Domain Socket（AF_UNIX 用于本地进程间通信，比 TCP 更快更安全）
    server_fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);  // SOCK_STREAM 表示面向连接的字节流
    if (server_fd_ < 0) {
        std::cerr << "RemoteIPCServer: failed to create AF_UNIX socket: " << strerror(errno) << std::endl;
        return false;
    }

    // 3. 绑定 socket 地址，配置 Unix Domain Socket 的文件系统路径
    struct sockaddr_un addr;
    std::memset(&addr, 0, sizeof(addr));  // 清零结构体，避免未定义数据
    addr.sun_family = AF_UNIX;  // 指定地址族为 Unix Domain Socket
    std::strncpy(addr.sun_path, config_.socket_path.c_str(), sizeof(addr.sun_path) - 1);  // 复制路径，保留 null 终止符位置

    if (::bind(server_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "RemoteIPCServer: failed to bind socket (" << config_.socket_path << "): " << strerror(errno) << std::endl;
        ::close(server_fd_);  // 绑定失败时清理已分配的 socket fd
        server_fd_ = -1;
        return false;
    }

    // 4. 设置 socket 文件安全权限 (OPS-002: 默认 0660，仅所有者和服务进程可读写)
    ::chmod(config_.socket_path.c_str(), config_.socket_permissions);

    // 5. 监听连接，max_pending_requests 限制 pending 队列长度
    if (::listen(server_fd_, config_.max_pending_requests) < 0) {
        std::cerr << "RemoteIPCServer: failed to listen on socket: " << strerror(errno) << std::endl;
        ::close(server_fd_);  // 清理资源
        ::unlink(config_.socket_path.c_str());  // 删除已创建的 socket 文件
        server_fd_ = -1;
        return false;
    }

    running_.store(true);  // 标记服务为运行状态，必须在启动线程前设置

    // 6. 启动后台独立监听线程，隔离视频主处理链，避免阻塞主线程
    server_thread_ = std::thread(&RemoteIPCServer::serverLoop, this);

    std::cout << "RemoteIPCServer: listening on UDS socket " << config_.socket_path
              << " (protocol version " << config_.protocol_version << ")" << std::endl;
    return true;
}

// ============================================================================
// 停止 IPC 服务
// ============================================================================
void RemoteIPCServer::stop() {
    if (!running_.load()) {  // 检查服务是否已停止，避免重复操作
        return;
    }

    running_.store(false);  // 标记为停止状态，serverLoop 中的循环将退出

    if (server_fd_ >= 0) {  // 检查 fd 是否有效
        ::shutdown(server_fd_, SHUT_RDWR);  // 关闭读写通道，强制终止阻塞的 accept 调用
        ::close(server_fd_);  // 关闭服务器 socket 文件描述符
        server_fd_ = -1;  // 重置为无效值，防止重复关闭
    }

    if (server_thread_.joinable()) {  // 检查线程是否可 join（未被 detach）
        server_thread_.join();  // 等待 serverLoop 线程结束，确保资源安全释放
    }

    ::unlink(config_.socket_path.c_str());  // 删除 socket 文件，清理文件系统残留
    std::cout << "RemoteIPCServer: stopped and cleaned up socket " << config_.socket_path << std::endl;
}

// ============================================================================
// 服务主循环
// ============================================================================
void RemoteIPCServer::serverLoop() {
    while (running_.load()) {  // 主循环：running_ 为 false 时退出循环
        struct sockaddr_un client_addr;
        socklen_t client_len = sizeof(client_addr);

        int client_fd = ::accept(server_fd_, reinterpret_cast<struct sockaddr*>(&client_addr), &client_len);  // 接受客户端连接
        if (client_fd < 0) {
            if (!running_.load()) break;  // 服务停止时直接退出，不记录错误
            if (errno == EINTR || errno == EAGAIN) continue;  // 信号中断或资源临时不可用，重试
            std::cerr << "RemoteIPCServer: accept error: " << strerror(errno) << std::endl;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));  // 避免错误日志刷屏
            continue;
        }

        // 创建分离线程处理客户端请求，防止阻塞 accept 线程导致无法响应其他客户端
        std::thread client_thread(&RemoteIPCServer::handleClient, this, client_fd);
        client_thread.detach();  // 分离线程由系统自动回收，无需主线程管理
    }
}

// ============================================================================
// 对端凭据校验 (Linux SO_PEERCRED)
// ============================================================================
bool RemoteIPCServer::validatePeerCredentials(int client_fd, pid_t& pid, uid_t& uid, gid_t& gid) {
    pid = -1;  // 初始化为无效值
    uid = -1;
    gid = -1;

#if defined(__linux__)
    // Linux 特有：通过 SO_PEERCRED 获取连接对端的进程凭证，用于验证客户端身份
    struct ucred cred;
    socklen_t len = sizeof(cred);
    if (::getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0) {
        pid = cred.pid;   // 对端进程 ID
        uid = cred.uid;   // 对端用户 ID
        gid = cred.gid;   // 对端组 ID
        return true;
    }
#endif
    return false;  // 非 Linux 平台或获取失败
}

// ============================================================================
// 帧读取 (支持 4 字节 Big-Endian 长度前缀与换行截断降级)
// ============================================================================
bool RemoteIPCServer::readMessage(int fd, std::string& out_msg) {
    out_msg.clear();  // 清空输出缓冲区
    if (fd < 0) return false;  // 无效文件描述符检查

    char peek_buf[4];
    ssize_t npeek = ::recv(fd, peek_buf, 4, MSG_PEEK);  // 预读 4 字节查看帧格式，不移出缓冲区
    if (npeek <= 0) {
        return false;  // 连接关闭或读取失败
    }

    if (npeek == 4) {  // 成功读取 4 字节，检查是否为长度前缀格式
        uint32_t net_len = 0;
        std::memcpy(&net_len, peek_buf, 4);  // 从网络字节序复制长度值
        uint32_t payload_len = ntohl(net_len);  // 转换为主机字节序（大端转本地）

        // 检查帧头：若开头不是 JSON 起始字符，判定为二进制长度前缀帧
        if (peek_buf[0] != '{' && peek_buf[0] != ' ' && peek_buf[0] != '\t' && peek_buf[0] != '\n') {
            if (payload_len > config_.max_message_size) {  // 防止恶意大消息耗尽内存
                requests_oversized_++;
                return false;
            }

            char dummy[4];
            if (::read(fd, dummy, 4) != 4) return false;  // 消费 4 字节长度前缀

            out_msg.resize(payload_len);  // 预分配精确大小的缓冲区
            size_t bytes_read = 0;
            while (bytes_read < payload_len) {  // 循环读取直到完成
                ssize_t r = ::read(fd, &out_msg[bytes_read], payload_len - bytes_read);
                if (r <= 0) return false;  // 读取中断
                bytes_read += r;
            }
            return true;
        }
    }

    // 降级路径：逐块读取普通 JSON 文本（无长度前缀）
    char buf[1024];
    while (out_msg.size() <= config_.max_message_size) {
        ssize_t r = ::read(fd, buf, sizeof(buf));
        if (r <= 0) break;  // 读取完毕或连接关闭
        out_msg.append(buf, r);

        // 检测行尾换行符，支持 \n 和 \r\n 两种格式
        if (!out_msg.empty() && out_msg.back() == '\n') {
            out_msg.pop_back();  // 移除 \n
            if (!out_msg.empty() && out_msg.back() == '\r') {
                out_msg.pop_back();  // 移除 \r（处理 \r\n）
            }
            break;  // 读取到完整行，退出循环
        }
    }

    if (out_msg.size() > config_.max_message_size) {  // 消息超长检查
        requests_oversized_++;
        return false;
    }

    return !out_msg.empty();  // 确保消息非空
}

// ============================================================================
// 帧写入
// ============================================================================
bool RemoteIPCServer::writeMessage(int fd, const std::string& msg) {
    if (fd < 0) return false;  // 无效 fd 检查

    uint32_t len = static_cast<uint32_t>(msg.size());  // 获取消息长度
    uint32_t net_len = htonl(len);  // 转换为主机字节序（大端），网络传输标准格式

    std::string frame;
    frame.reserve(4 + msg.size());  // 预分配内存，避免多次重新分配
    frame.append(reinterpret_cast<const char*>(&net_len), 4);  // 追加 4 字节长度前缀
    frame.append(msg);  // 追加实际消息内容

    // 循环写入确保完整发送（处理部分写入情况）
    size_t total_written = 0;
    while (total_written < frame.size()) {
        ssize_t w = ::write(fd, frame.data() + total_written, frame.size() - total_written);
        if (w <= 0) return false;  // 写入失败
        total_written += w;
    }
    return true;
}

// ============================================================================
// 解析 JSON 请求
// ============================================================================
bool RemoteIPCServer::parseRequest(const std::string& raw_json, Request& req, std::string& err_msg) {
    try {
        auto j = nlohmann::json::parse(raw_json);  // 解析 JSON 字符串
        if (!j.is_object()) {  // 确保根元素是对象（JSON RPC 规范要求）
            err_msg = "Root element is not a JSON object";
            return false;
        }

        // 解析 ipc_version 字段（可选）
        if (j.contains("ipc_version") && j["ipc_version"].is_string()) {
            req.ipc_version = j["ipc_version"].get<std::string>();
        } else {
            req.ipc_version = "";  // 未提供时设为空字符串
        }

        // 解析 cmd_id 字段（必选，用于请求去重）
        if (j.contains("cmd_id") && j["cmd_id"].is_string()) {
            req.cmd_id = j["cmd_id"].get<std::string>();
        } else {
            err_msg = "Missing or invalid 'cmd_id' field";
            return false;  // cmd_id 是必需字段
        }

        // 解析 command 字段（必选），同时兼容 type 别名
        if (j.contains("command") && j["command"].is_string()) {
            req.command = j["command"].get<std::string>();
        } else if (j.contains("type") && j["type"].is_string()) {  // 兼容旧格式
            req.command = j["type"].get<std::string>();
        } else {
            err_msg = "Missing or invalid 'command' field";
            return false;
        }

        // 解析 timestamp_ms（可选，用于请求超时检查）
        if (j.contains("timestamp_ms") && j["timestamp_ms"].is_number()) {
            req.timestamp_ms = j["timestamp_ms"].get<int64_t>();
        }

        // 解析 timeout_ms（可选，默认 5000ms）
        if (j.contains("timeout_ms") && j["timeout_ms"].is_number()) {
            req.timeout_ms = j["timeout_ms"].get<int64_t>();
        } else {
            req.timeout_ms = 5000;  // 默认 5 秒超时
        }

        // 解析 payload（可选，默认为空对象）
        if (j.contains("payload")) {
            req.payload = j["payload"];
        } else {
            req.payload = nlohmann::json::object();  // 创建空对象作为默认值
        }

        return true;
    } catch (const std::exception& e) {
        err_msg = std::string("JSON parse exception: ") + e.what();  // 捕获并记录解析异常
        return false;
    }
}

// ============================================================================
// cmd_id 去重与超时记录
// ============================================================================
bool RemoteIPCServer::checkAndRecordCmdId(const std::string& cmd_id, int64_t timeout_ms) {
    if (cmd_id.empty()) return true;  // 空 cmd_id 不进行去重检查（允许通过）

    std::lock_guard<std::mutex> lock(cmd_mutex_);  // 加锁保护 processed_cmds_ 容器
    cleanupExpiredCmdIds();  // 清理已过期的 cmd_id，防止内存泄漏

    int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();  // 获取当前时间戳

    // 检查 cmd_id 是否已存在（防止重复请求）
    for (const auto& item : processed_cmds_) {
        if (item.cmd_id == cmd_id) {
            return false; // 发现重复 cmd_id，拒绝处理
        }
    }

    // 计算过期时间：取请求指定的 timeout_ms 和 60 秒中的较大值
    int64_t expire_at = now_ms + std::max<int64_t>(timeout_ms, 60000);
    processed_cmds_.push_back({cmd_id, expire_at});  // 记录新的 cmd_id
    return true;
}

void RemoteIPCServer::cleanupExpiredCmdIds() {
    int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    // 移除所有已过期的 cmd_id，释放内存
    processed_cmds_.erase(
        std::remove_if(processed_cmds_.begin(), processed_cmds_.end(),
            [now_ms](const ProcessedCmd& item) {
                return now_ms > item.expire_time_ms;  // 当前时间超过过期时间则移除
            }),
        processed_cmds_.end());
}

// ============================================================================
// 处理单个客户端
// ============================================================================
void RemoteIPCServer::handleClient(int client_fd) {
    active_connections_++;  // 原子递增活跃连接计数

    // 可选：验证客户端进程凭证（获取对端 PID/UID/GID）
    pid_t peer_pid = -1;
    uid_t peer_uid = -1;
    gid_t peer_gid = -1;
    if (config_.check_peer_credentials) {
        validatePeerCredentials(client_fd, peer_pid, peer_uid, peer_gid);
    }

    std::string raw_msg;
    if (!readMessage(client_fd, raw_msg)) {  // 读取客户端请求
        if (raw_msg.size() > config_.max_message_size) {  // 如果消息过大，返回错误响应
            Response err = Response::makeError("", "OVERSIZED", ErrorCode::CONFIG_INVALID, "Payload size exceeds limit", config_.protocol_version);
            writeMessage(client_fd, err.toJson().dump());
        }
        ::close(client_fd);  // 关闭客户端连接
        active_connections_--;  // 减少活跃连接计数
        return;
    }

    requests_total_++;  // 递增请求总数统计

    Request req;
    std::string parse_err;
    Response resp;

    if (!parseRequest(raw_msg, req, parse_err)) {  // 解析 JSON 请求
        requests_failed_++;  // 解析失败计数
        resp = Response::makeError("", "BAD_REQUEST", ErrorCode::CONFIG_PARSE_FAILED, "Failed to parse IPC request: " + parse_err, config_.protocol_version);
    } else {
        // 1. 协议版本校验 (OPS-002: 主版本号必须匹配)
        std::string server_major = config_.protocol_version.substr(0, config_.protocol_version.find('.'));  // 提取服务器主版本
        std::string req_major = req.ipc_version.empty() ? server_major : req.ipc_version.substr(0, req.ipc_version.find('.'));  // 请求方主版本（空则默认匹配）

        if (req_major != server_major) {  // 主版本不匹配，拒绝请求
            requests_invalid_version_++;
            resp = Response::makeError(req.cmd_id, "INVALID_VERSION", ErrorCode::VERSION_INVALID, "Unsupported IPC protocol version: " + req.ipc_version + " (server: " + config_.protocol_version + ")", config_.protocol_version);
        } else {
            // 2. 超时/过期检查：请求时间戳 + 超时时间 < 当前时间 则判定过期
            int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();

            if (req.timestamp_ms > 0 && req.timeout_ms > 0 && (now_ms > req.timestamp_ms + req.timeout_ms)) {
                requests_expired_++;  // 过期请求计数
                resp = Response::makeError(req.cmd_id, "EXPIRED", ErrorCode::TIMEOUT, "IPC request timed out / expired", config_.protocol_version);
            } else if (!checkAndRecordCmdId(req.cmd_id, req.timeout_ms)) {  // 3. cmd_id 去重检查
                requests_duplicate_++;  // 重复请求计数
                resp = Response::makeError(req.cmd_id, "DUPLICATE", ErrorCode::CONFIG_INVALID, "Duplicate cmd_id: " + req.cmd_id, config_.protocol_version);
            } else {
                // 4. 执行业务回调函数
                if (request_handler_) {  // 检查是否有注册的处理器
                    try {
                        resp = request_handler_(req);  // 调用业务处理器
                        if (resp.ipc_version.empty()) resp.ipc_version = config_.protocol_version;  // 补全响应版本
                        if (resp.cmd_id.empty()) resp.cmd_id = req.cmd_id;  // 补全响应 cmd_id
                        if (resp.status == "SUCCESS") {
                            requests_success_++;  // 成功计数
                        } else {
                            requests_failed_++;  // 业务失败计数
                        }
                    } catch (const std::exception& ex) {  // 捕获处理器异常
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

    writeMessage(client_fd, resp.toJson().dump());  // 发送响应给客户端
    ::close(client_fd);  // 关闭客户端连接
    active_connections_--;  // 减少活跃连接计数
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
