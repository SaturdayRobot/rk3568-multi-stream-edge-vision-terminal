/**
 * @file recording_uploader.cpp
 * @brief 录音文件云端上传模块实现
 *
 * 功能概述：
 * - 支持异步/同步上传录音文件到云端 HTTP 服务器
 * - 使用 HMAC-SHA256 进行请求签名认证
 * - 支持自动重试、进度回调、完成回调
 * - 线程安全的设计，支持多线程并发上传
 *
 * 安全特性：
 * - nonce 随机数防重放攻击
 * - 时间戳有效期验证
 * - 设备 ID 格式白名单校验
 * - 文件内容 SHA256 校验
 *
 * 依赖：
 * - FFmpeg libavutil（SHA256 计算）
 * - POSIX sockets（HTTP 通信）
 * - C++17 filesystem（文件操作）
 */

#include "storage/recording_uploader.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <netdb.h>
#include <random>
#include <sstream>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

extern "C" {
#include <libavutil/mem.h>
#include <libavutil/sha.h>
}

#include "platform/runtime/thread_runtime.h"

namespace recording {
namespace {

// ========== 常量定义 ==========
constexpr size_t kSha256Bytes = 32;      // SHA256 哈希输出字节数（256位 = 32字节）
constexpr size_t kHmacBlockBytes = 64;   // HMAC-SHA256 内部块大小（64字节）
constexpr size_t kMaxResponseBytes = 16 * 1024;  // HTTP 响应最大接收字节数（16KB）

// ========== 内部结构体 ==========

/**
 * @brief 解析后的 HTTP URL 结构
 * @details 从完整 URL 中提取 host、port、target 三个组成部分
 */
struct ParsedHttpUrl {
    std::string host;    // 主机名或 IP 地址
    std::string port;    // 端口号（字符串形式）
    std::string target;  // URL 路径（不含 host:port）
};

// ========== 时间函数 ==========

/**
 * @brief 获取当前时间戳（毫秒）
 * @return 自 Unix 纪元（1970-01-01）以来的毫秒数
 * @note 使用 system_clock 保证与云端时间同步
 */
int64_t nowRealMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

// ========== 字符串处理函数 ==========

/**
 * @brief 去除字符串首尾空白字符
 * @param[in] value 输入字符串
 * @return 去除空白后的字符串，若全为空白则返回空字符串
 * @note 去除的空白字符包括：空格、制表符、回车、换行
 */
std::string trimWhitespace(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");  // 找第一个非空白字符位置
    if (first == std::string::npos) return {};              // 全是空白，返回空
    const auto last = value.find_last_not_of(" \t\r\n");    // 找最后一个非空白字符位置
    return value.substr(first, last - first + 1);           // 截取首尾之间的内容
}

/**
 * @brief 检查字符串是否包含控制字符
 * @param[in] value 待检查的字符串
 * @return true 表示包含控制字符（ASCII 0x00-0x1F 或 0x7F），false 表示安全
 * @note 用于防止 HTTP 头注入攻击
 */
bool containsHeaderControl(const std::string& value) {
    return std::any_of(value.begin(), value.end(), [](unsigned char ch) {
        return ch < 0x20 || ch == 0x7f;  // 控制字符范围
    });
}

/**
 * @brief 验证设备 ID 格式是否安全
 * @param[in] value 设备 ID 字符串
 * @return true 表示格式安全，false 表示格式不安全
 * @note 安全格式：仅允许字母、数字、点号、下划线、连字符，长度 1-80
 */
bool isSafeDeviceId(const std::string& value) {
    if (value.empty() || value.size() > 80) return false;  // 长度检查
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return std::isalnum(ch) || ch == '.' || ch == '_' || ch == '-';  // 白名单字符
    });
}

/**
 * @brief 将二进制数据转换为十六进制字符串
 * @param[in] data 二进制数据指针
 * @param[in] size 数据字节数
 * @return 十六进制字符串（大写，如 "DEADBEEF"）
 */
std::string bytesToHex(const uint8_t* data, size_t size) {
    std::ostringstream output;
    output << std::hex << std::setfill('0');  // 十六进制格式，填充 0
    for (size_t index = 0; index < size; ++index) {
        output << std::setw(2) << static_cast<unsigned>(data[index]);  // 每字节两位十六进制
    }
    return output.str();
}

// ========== SHA256 哈希函数 ==========

/**
 * @brief 分块更新 SHA256 上下文（处理大数据时的安全分段调用）
 * @param[in] context SHA256 上下文指针
 * @param[in] data 数据指针
 * @param[in] size 数据大小
 * @return true 表示更新成功，false 表示参数无效
 * @note av_sha_update() 每次最多处理 unsigned int 最大值的数据，因此需要分块
 */
bool sha256Update(AVSHA* context, const uint8_t* data, size_t size) {
    if (!context || (!data && size != 0)) return false;  // 参数校验
    while (size > 0) {
        // 取当前块大小：size 与 unsigned int 最大值中的较小值
        const size_t chunk = std::min<size_t>(
            size, static_cast<size_t>(std::numeric_limits<unsigned int>::max()));
        av_sha_update(context, data, static_cast<unsigned int>(chunk));  // 更新哈希
        data += chunk;        // 指针前移
        size -= chunk;        // 剩余大小减少
    }
    return true;
}

/**
 * @brief 计算二进制数据的 SHA256 哈希值
 * @param[in] data 输入数据指针
 * @param[in] size 输入数据大小
 * @param[out] digest 输出 32 字节哈希值
 * @return true 表示计算成功，false 表示失败
 * @note 使用 RAII 自动管理 AVSHA 上下文内存
 */
bool sha256Buffer(const uint8_t* data, size_t size,
                  std::array<uint8_t, kSha256Bytes>& digest) {
    // 创建并自动释放 SHA256 上下文
    std::unique_ptr<AVSHA, void (*)(void*)> context(av_sha_alloc(), av_free);
    if (!context || av_sha_init(context.get(), 256) < 0 ||  // 初始化 SHA256（256位）
        !sha256Update(context.get(), data, size)) {           // 分块更新数据
        return false;
    }
    av_sha_final(context.get(), digest.data());  // 生成最终哈希值
    return true;
}

// ========== HMAC-SHA256 签名函数 ==========

/**
 * @brief 计算 HMAC-SHA256 签名
 * @param[in] secret 密钥字符串
 * @param[in] message 待签名消息
 * @return 签名的十六进制字符串，失败返回空字符串
 * @note 实现 RFC 2104 标准 HMAC 算法
 * @note 若密钥超过 64 字节，先对其进行 SHA256 哈希
 */
std::string hmacSha256(const std::string& secret, const std::string& message) {
    if (secret.empty()) return {};  // 空密钥直接返回

    // 第一步：密钥处理（若超过块大小则哈希压缩）
    std::array<uint8_t, kHmacBlockBytes> key{};  // 初始化为 0
    if (secret.size() > key.size()) {
        // 密钥太长，先 SHA256 哈希压缩到 32 字节
        std::array<uint8_t, kSha256Bytes> hashed_key{};
        if (!sha256Buffer(
                reinterpret_cast<const uint8_t*>(secret.data()), secret.size(),
                hashed_key)) {
            return {};  // 哈希失败
        }
        std::copy(hashed_key.begin(), hashed_key.end(), key.begin());  // 复制到 key
    } else {
        // 密钥正常，直接复制并补零（已在 key{} 初始化时完成）
        std::copy(secret.begin(), secret.end(), key.begin());
    }

    // 第二步：计算 inner_pad 和 outer_pad
    // inner_pad = key XOR 0x36（64 字节）
    // outer_pad = key XOR 0x5c（64 字节）
    std::array<uint8_t, kHmacBlockBytes> inner_pad{};
    std::array<uint8_t, kHmacBlockBytes> outer_pad{};
    for (size_t index = 0; index < key.size(); ++index) {
        inner_pad[index] = static_cast<uint8_t>(key[index] ^ 0x36U);
        outer_pad[index] = static_cast<uint8_t>(key[index] ^ 0x5cU);
    }

    // 第三步：inner_hash = SHA256(inner_pad || message)
    std::array<uint8_t, kSha256Bytes> inner_digest{};
    std::unique_ptr<AVSHA, void (*)(void*)> inner(av_sha_alloc(), av_free);
    if (!inner || av_sha_init(inner.get(), 256) < 0 ||
        !sha256Update(inner.get(), inner_pad.data(), inner_pad.size()) ||  // 填入 inner_pad
        !sha256Update(inner.get(),                                        // 填入消息
                      reinterpret_cast<const uint8_t*>(message.data()),
                      message.size())) {
        return {};  // 初始化或更新失败
    }
    av_sha_final(inner.get(), inner_digest.data());  // 获取 inner 哈希结果

    // 第四步：outer_hash = SHA256(outer_pad || inner_hash)
    std::array<uint8_t, kSha256Bytes> digest{};
    std::unique_ptr<AVSHA, void (*)(void*)> outer(av_sha_alloc(), av_free);
    if (!outer || av_sha_init(outer.get(), 256) < 0 ||
        !sha256Update(outer.get(), outer_pad.data(), outer_pad.size()) ||  // 填入 outer_pad
        !sha256Update(outer.get(), inner_digest.data(), inner_digest.size())) {  // 填入 inner 哈希
        return {};
    }
    av_sha_final(outer.get(), digest.data());  // 获取最终 HMAC
    return bytesToHex(digest.data(), digest.size());  // 转换为十六进制字符串
}

// ========== 密钥文件读取 ==========

/**
 * @brief 从文件读取 HMAC 密钥
 * @param[in] path 密钥文件路径
 * @return 读取的密钥字符串，失败返回空字符串
 * @note 会自动去除首尾空白字符，并检查是否包含控制字符
 */
std::string readSecretFile(const std::string& path) {
    if (path.empty()) return {};  // 路径为空
    std::ifstream source(path, std::ios::binary);  // 二进制模式读取
    if (!source) return {};  // 打开失败
    // 读取整个文件内容
    std::string secret((std::istreambuf_iterator<char>(source)),
                       std::istreambuf_iterator<char>());
    secret = trimWhitespace(std::move(secret));  // 去除首尾空白
    return containsHeaderControl(secret) ? std::string{} : secret;  // 检查控制字符
}

// ========== Nonce 生成 ==========

/**
 * @brief 生成随机 Nonce 字符串
 * @return 32 字符的十六进制随机数（16 字节随机数据）
 * @note 优先使用 /dev/urandom 获取高质量随机数，回退到 random_device
 * @note Nonce 用于防止重放攻击，每次请求必须不同
 */
std::string makeNonce() {
    std::array<uint8_t, 16> bytes{};  // 16 字节随机数据
    std::ifstream random_source("/dev/urandom", std::ios::binary);  // 打开随机设备
    if (random_source) {
        random_source.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
        if (random_source.gcount() == static_cast<std::streamsize>(bytes.size())) {
            return bytesToHex(bytes.data(), bytes.size());  // 成功读取全部字节
        }
    }

    // 回退方案：使用 C++ random_device
    std::random_device random;
    for (auto& byte : bytes) byte = static_cast<uint8_t>(random());
    return bytesToHex(bytes.data(), bytes.size());
}

// ========== HTTP URL 解析 ==========

/**
 * @brief 解析 HTTP URL
 * @param[in] url 完整 HTTP URL（格式：http://host[:port][/path]）
 * @param[out] parsed 解析结果结构体
 * @param[out] error 错误信息
 * @return true 表示解析成功，false 表示解析失败
 * @note 不支持 HTTPS（需要 TLS 支持）
 * @note port 默认为 80
 */
bool parseHttpUrl(const std::string& url, ParsedHttpUrl& parsed,
                  std::string& error) {
    constexpr std::string_view kHttp = "http://";   // HTTP 协议前缀
    constexpr std::string_view kHttps = "https://"; // HTTPS 协议前缀（不支持）

    // 检查协议类型
    if (url.compare(0, kHttps.size(), kHttps) == 0) {  // 不支持 HTTPS
        error = "https requires a TLS-enabled uploader build";
        return false;
    }
    if (url.compare(0, kHttp.size(), kHttp) != 0) {    // 必须以 http:// 开头
        error = "upload endpoint must use http://";
        return false;
    }

    // 提取 host:port/path 部分（去掉 http:// 前缀）
    const std::string_view remainder(url.data() + kHttp.size(),
                                     url.size() - kHttp.size());
    const size_t slash = remainder.find('/');                  // 找路径分隔符
    const std::string_view authority = remainder.substr(0, slash);  // host:port 部分
    // 提取路径（默认 /）
    parsed.target = slash == std::string_view::npos
        ? "/"
        : std::string(remainder.substr(slash));

    // 验证 authority 格式（不能为空、不能包含 @、不能包含控制字符）
    if (authority.empty() || authority.find('@') != std::string_view::npos ||
        containsHeaderControl(std::string(authority))) {
        error = "invalid upload endpoint";
        return false;
    }

    // 分离 host 和 port
    const size_t colon = authority.rfind(':');  // 从右边找冒号（处理 IPv6 地址情况）
    if (colon != std::string_view::npos) {
        parsed.host = std::string(authority.substr(0, colon));     // 冒号前为 host
        parsed.port = std::string(authority.substr(colon + 1));    // 冒号后为 port
    } else {
        parsed.host = std::string(authority);  // 无端口，使用默认 80
        parsed.port = "80";
    }

    // 验证 host 和 port 格式
    if (parsed.host.empty() || parsed.port.empty() ||
        parsed.host.find(':') != std::string::npos ||  // host 中不能有冒号（IPv6 用 [] 包围）
        !std::all_of(parsed.port.begin(), parsed.port.end(), [](unsigned char ch) {
            return std::isdigit(ch) != 0;  // port 必须是纯数字
        })) {
        error = "invalid upload endpoint host or port";
        return false;
    }

    // 验证 port 范围（1-65535）
    try {
        const int port = std::stoi(parsed.port);
        if (port < 1 || port > 65535) throw std::out_of_range("port");
    } catch (const std::exception&) {
        error = "invalid upload endpoint port";
        return false;
    }
    return true;
}

// ========== Socket 通信函数 ==========

/**
 * @brief 安全发送所有数据（处理部分发送情况）
 * @param[in] socket_fd  socket 文件描述符
 * @param[in] data       待发送数据指针
 * @param[in] size       待发送数据大小（字节）
 * @return true 表示全部发送成功，false 表示发送失败
 * @note send() 可能只发送部分数据，需要循环调用直到全部发送
 * @note EINTR 中断会自动重试
 */
bool sendAll(int socket_fd, const void* data, size_t size) {
    const auto* cursor = static_cast<const uint8_t*>(data);  // 当前发送位置指针
    while (size > 0) {  // 直到全部发送完毕
        const ssize_t sent = send(socket_fd, cursor, size, 0);  // 发送数据
        if (sent < 0) {  // 发送错误
            if (errno == EINTR) continue;  // 系统中断，继续重试
            return false;  // 其他错误
        }
        if (sent == 0) return false;  // 连接断开
        cursor += sent;        // 前移指针
        size -= static_cast<size_t>(sent);  // 减少剩余大小
    }
    return true;
}

/**
 * @brief 建立 HTTP 连接
 * @param[in] parsed      解析后的 URL 信息
 * @param[in] timeout_sec 连接超时时间（秒）
 * @param[out] error      错误信息
 * @return 成功的 socket 描述符，-1 表示连接失败
 * @note 支持 IPv4/IPv6 自动选择
 * @note 设置接收和发送超时
 */
int connectHttpSocket(const ParsedHttpUrl& parsed, int timeout_sec,
                      std::string& error) {
    struct addrinfo hints {};  // 地址查询参数
    hints.ai_family = AF_UNSPEC;   // 支持 IPv4 和 IPv6
    hints.ai_socktype = SOCK_STREAM;  // 流式 socket（TCP）
    hints.ai_protocol = IPPROTO_TCP;   // TCP 协议

    struct addrinfo* addresses = nullptr;
    // DNS 解析：主机名 -> IP 地址列表
    const int resolve = getaddrinfo(parsed.host.c_str(), parsed.port.c_str(),
                                    &hints, &addresses);
    if (resolve != 0) {  // DNS 解析失败
        error = "DNS resolution failed";
        return -1;
    }

    // 限制超时时间范围（1-300秒）
    int socket_fd = -1;
    const int bounded_timeout = std::clamp(timeout_sec, 1, 300);
    const timeval timeout {bounded_timeout, 0};  // 秒级超时

    // 遍历所有解析出的地址，尝试连接
    for (auto* address = addresses; address; address = address->ai_next) {
        socket_fd = socket(address->ai_family, address->ai_socktype,
                           address->ai_protocol);  // 创建 socket
        if (socket_fd < 0) continue;  // 创建失败，尝试下一个地址
        // 设置 socket 超时
        setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        if (connect(socket_fd, address->ai_addr, address->ai_addrlen) == 0) break;  // 连接成功
        close(socket_fd);  // 连接失败，关闭 socket
        socket_fd = -1;
    }
    freeaddrinfo(addresses);  // 释放地址信息内存
    if (socket_fd < 0) error = "connection failed";
    return socket_fd;
}

/**
 * @brief 读取并验证 HTTP 响应状态
 * @param[in] socket_fd socket 文件描述符
 * @param[out] error    错误信息
 * @return true 表示收到 2xx 成功状态码，false 表示失败
 * @note 读取响应首行，解析 HTTP 状态码
 * @note 要求 200-299 范围内的成功状态码
 */
bool readSuccessStatus(int socket_fd, std::string& error) {
    std::string response;
    std::array<char, 1024> buffer{};  // 接收缓冲区

    // 循环接收响应数据，直到遇到 \r\n 或达到最大长度
    while (response.size() < kMaxResponseBytes) {
        const ssize_t received = recv(socket_fd, buffer.data(), buffer.size(), 0);
        if (received < 0) {  // 接收错误
            if (errno == EINTR) continue;  // 中断重试
            error = "failed to receive upload response";
            return false;
        }
        if (received == 0) break;  // 连接关闭
        response.append(buffer.data(), static_cast<size_t>(received));
        const size_t eol = response.find("\r\n");  // 查找行尾
        if (eol != std::string::npos) break;
    }

    // 解析状态行
    const size_t eol = response.find("\r\n");
    if (eol == std::string::npos) {
        error = "invalid upload response";
        return false;
    }
    std::istringstream status(response.substr(0, eol));
    std::string protocol;
    int code = 0;
    status >> protocol >> code;  // 解析 "HTTP/1.1 200 OK"

    // 验证协议和状态码（必须是 HTTP/1.x 且 2xx）
    if (protocol.rfind("HTTP/", 0) != 0 || code < 200 || code >= 300) {
        error = "cloud returned HTTP " + std::to_string(code);
        return false;
    }
    return true;
}

}  // anonymous namespace

// ========== RecordingUploader 构造函数 ==========

/**
 * @brief 构造函数
 * @param[in] config 上传器配置
 * @note 会自动修正配置参数的边界值，防止异常配置
 */
RecordingUploader::RecordingUploader(const UploaderConfig& config) : config_(config) {
    // 去除 URL 末尾的斜杠
    if (!config_.cloud_endpoint.empty() && config_.cloud_endpoint.back() == '/') {
        config_.cloud_endpoint.pop_back();
    }
    // 边界限制：重试次数 0-10
    config_.max_retries = std::clamp(config_.max_retries, 0, 10);
    // 边界限制：重试延迟 0-300 秒
    config_.retry_delay_sec = std::clamp(config_.retry_delay_sec, 0, 300);
    // 边界限制：分块大小 4KB-1MB
    config_.chunk_size_bytes = std::clamp(config_.chunk_size_bytes, 4096, 1024 * 1024);
    // 边界限制：连接超时 1-300 秒
    config_.connect_timeout_sec = std::clamp(config_.connect_timeout_sec, 1, 300);
    // 边界限制：上传超时 1-900 秒
    config_.upload_timeout_sec = std::clamp(config_.upload_timeout_sec, 1, 900);
    // 边界限制：待处理队列 1-64
    config_.max_pending_uploads = std::clamp(config_.max_pending_uploads, 1, 64);
    // 边界限制：文件大小 1-500 MB
    config_.max_file_size_mb = std::clamp(config_.max_file_size_mb, 1, 500);
}

// ========== 析构函数 ==========

RecordingUploader::~RecordingUploader() {
    stop();  // 确保停止工作线程
}

// ========== 配置方法 ==========

/**
 * @brief 设置云端上传端点
 * @param[in] endpoint 云端 HTTP 地址（不含末尾斜杠）
 */
void RecordingUploader::setCloudEndpoint(const std::string& endpoint) {
    std::lock_guard<std::mutex> lock(config_mutex_);  // 线程安全
    config_.cloud_endpoint = endpoint;
    // 去除末尾斜杠
    while (!config_.cloud_endpoint.empty() &&
           config_.cloud_endpoint.back() == '/') {
        config_.cloud_endpoint.pop_back();
    }
}

/**
 * @brief 设置设备 ID
 * @param[in] device_id 设备唯一标识
 * @note 会验证格式：字母数字、点、下划线、连字符
 */
void RecordingUploader::setDeviceId(const std::string& device_id) {
    std::lock_guard<std::mutex> lock(config_mutex_);
    config_.device_id = device_id;
}

/**
 * @brief 设置重试策略
 * @param[in] max_retries    最大重试次数（0-10）
 * @param[in] retry_delay_sec 每次重试间隔（秒，0-300）
 */
void RecordingUploader::setRetryPolicy(int max_retries, int retry_delay_sec) {
    std::lock_guard<std::mutex> lock(config_mutex_);
    config_.max_retries = std::clamp(max_retries, 0, 10);
    config_.retry_delay_sec = std::clamp(retry_delay_sec, 0, 300);
}

/**
 * @brief 设置上传进度回调
 * @param[in] callback 进度回调函数
 * @note 回调在上传过程中被调用，包含已上传字节数和百分比
 */
void RecordingUploader::setProgressCallback(ProgressCallback callback) {
    std::lock_guard<std::mutex> lock(progress_mutex_);
    progress_callback_ = std::move(callback);
}

/**
 * @brief 设置上传完成回调
 * @param[in] callback 完成回调函数
 * @note 回调包含上传结果（成功/失败、错误信息、云端路径）
 */
void RecordingUploader::setCompletionCallback(CompletionCallback callback) {
    std::lock_guard<std::mutex> lock(progress_mutex_);
    completion_callback_ = std::move(callback);
}

// ========== 配置检查与公开接口 ==========

/**
 * @brief 检查上传器是否已正确配置
 * @return true 表示配置有效，false 表示配置不完整
 * @note 检查项：HTTP 端点、设备 ID 格式、密钥文件路径
 */
bool RecordingUploader::configured() const {
    std::lock_guard<std::mutex> lock(config_mutex_);
    return config_.cloud_endpoint.rfind("http://", 0) == 0 &&  // 必须以 http:// 开头
           isSafeDeviceId(config_.device_id) &&                // 设备 ID 格式安全
           !config_.hmac_secret_file.empty();                  // 密钥文件已设置
}

// ========== 异步上传 ==========

/**
 * @brief 异步上传录音文件
 * @param[in] meta      录音元数据
 * @param[in] file_path  本地文件路径
 * @return true 表示任务已入队，false 表示失败
 * @note 非阻塞，立即返回，通过回调获取结果
 */
bool RecordingUploader::uploadAsync(const RecordingMetadata& meta,
                                    const std::string& file_path) {
    if (stopping_.load(std::memory_order_acquire) || !configured()) return false;
    auto task = std::make_shared<UploadTask>();
    task->metadata = meta;
    task->file_path = file_path;
    if (!enqueueTask(task)) return false;  // 入队失败
    startWorkerIfNeeded();                  // 启动工作线程
    return true;
}

// ========== 同步上传 ==========

/**
 * @brief 同步上传录音文件
 * @param[in] meta      录音元数据
 * @param[in] file_path 本地文件路径
 * @return 上传结果（包含 recording_id、success、error_message 等）
 * @note 阻塞调用，直到上传完成或失败
 * @note 可通过返回的 error_message 判断失败原因
 */
UploadResult RecordingUploader::uploadSync(const RecordingMetadata& meta,
                                           const std::string& file_path) {
    UploadResult rejected;
    rejected.recording_id = generateRecordingId(meta);  // 生成录音 ID 备用
    if (stopping_.load(std::memory_order_acquire) || !configured()) {
        rejected.error_message = "recording uploader is not configured";
        return rejected;
    }

    auto task = std::make_shared<UploadTask>();
    task->metadata = meta;
    task->file_path = file_path;
    task->completion = std::make_shared<std::promise<UploadResult>>();  // 创建 promise
    auto future = task->completion->get_future();  // 获取 future
    if (!enqueueTask(task)) {  // 入队
        rejected.error_message = "recording upload queue is full or stopping";
        return rejected;
    }
    startWorkerIfNeeded();  // 确保工作线程运行
    return future.get();  // 阻塞等待结果
}

// ========== 任务队列管理 ==========

/**
 * @brief 将上传任务加入队列
 * @param[in] task 上传任务智能指针
 * @return true 表示入队成功，false 表示队列满或正在停止
 * @note 线程安全
 * @note 超出队列容量时丢弃任务并记录 dropped 计数
 */
bool RecordingUploader::enqueueTask(const std::shared_ptr<UploadTask>& task) {
    UploaderConfig config;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);  // 获取当前配置快照
        config = config_;
    }
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);  // 加锁保护队列
        // 检查是否正在停止或队列已满
        if (stopping_.load(std::memory_order_acquire) ||
            task_queue_.size() >= static_cast<size_t>(config.max_pending_uploads)) {
            dropped_upload_tasks_.fetch_add(1, std::memory_order_relaxed);  // 记录丢弃数
            return false;
        }
        task_queue_.push_back(task);  // 入队
    }
    queue_cv_.notify_one();  // 通知工作线程
    return true;
}

// ========== 工作线程管理 ==========

/**
 * @brief 启动工作线程（如未运行）
 * @note 使用 CAS 保证只启动一个工作线程
 */
void RecordingUploader::startWorkerIfNeeded() {
    if (stopping_.load(std::memory_order_acquire)) return;  // 正在停止则不启动
    bool expected = false;
    // compare_exchange_strong: 如果 running_==false，则设为 true 并返回 true
    if (running_.compare_exchange_strong(expected, true,
                                         std::memory_order_acq_rel)) {
        worker_thread_ = std::thread(&RecordingUploader::workerLoop, this);  // 创建工作线程
    }
}

// ========== 状态查询 ==========

/**
 * @brief 获取待处理任务数量
 * @return 队列中的任务数
 */
size_t RecordingUploader::pendingCount() const {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    return task_queue_.size();
}

/**
 * @brief 获取当前正在上传的任务数
 * @return 活跃上传数
 */
size_t RecordingUploader::activeCount() const {
    return active_uploads_.load(std::memory_order_relaxed);
}

// ========== 停止与清空 ==========

/**
 * @brief 停止上传服务
 * @note 取消所有待处理任务，通知其 completion callback
 * @note 等待工作线程结束
 * @note 线程安全
 */
void RecordingUploader::stop() {
    std::deque<std::shared_ptr<UploadTask>> cancelled;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        stopping_.store(true, std::memory_order_release);  // 标记停止
        running_.store(false, std::memory_order_release);  // 标记线程结束
        cancelled.swap(task_queue_);  // 取出并清空队列
    }
    // 为所有取消的任务设置失败结果
    for (const auto& task : cancelled) {
        if (task && task->completion) {
            UploadResult result;
            result.recording_id = generateRecordingId(task->metadata);
            result.error_message = "upload cancelled during shutdown";
            task->completion->set_value(std::move(result));
        }
    }
    queue_cv_.notify_all();  // 唤醒所有等待的线程
    if (worker_thread_.joinable()) worker_thread_.join();  // 等待线程结束
    stopping_.store(false, std::memory_order_release);  // 重置停止标志
}

/**
 * @brief 清空任务队列
 * @note 不停止工作线程，只取消队列中的任务
 * @note 线程安全
 */
void RecordingUploader::clearQueue() {
    std::deque<std::shared_ptr<UploadTask>> cancelled;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        cancelled.swap(task_queue_);  // 取出并清空队列
    }
    // 为所有取消的任务设置失败结果
    for (const auto& task : cancelled) {
        if (task && task->completion) {
            UploadResult result;
            result.recording_id = generateRecordingId(task->metadata);
            result.error_message = "upload queue cleared";
            task->completion->set_value(std::move(result));
        }
    }
}

// ========== 工作线程主循环 ==========

/**
 * @brief 工作线程主循环
 * @note 从队列取任务、执行上传、报告结果
 * @note 使用条件变量等待新任务
 * @note 线程入口，自动设置线程运行时属性
 */
void RecordingUploader::workerLoop() {
    utils::applyThreadRuntime("recording_upload", "record-upload");  // 设置线程名称和调度策略
    while (true) {
        std::shared_ptr<UploadTask> task;
        {
            // 使用 unique_lock 以便条件变量解锁
            std::unique_lock<std::mutex> lock(queue_mutex_);
            // 等待：有新任务 或 正在停止
            queue_cv_.wait(lock, [this] {
                return stopping_.load(std::memory_order_acquire) || !task_queue_.empty();
            });
            // 停止且队列为空则退出
            if (stopping_.load(std::memory_order_acquire) && task_queue_.empty()) break;
            task = std::move(task_queue_.front());  // 取出队首任务
            task_queue_.pop_front();  // 出队
        }

        active_uploads_.fetch_add(1, std::memory_order_relaxed);  // 活跃计数 +1
        const UploadResult result = doUpload(task->metadata, task->file_path);  // 执行上传
        active_uploads_.fetch_sub(1, std::memory_order_relaxed);  // 活跃计数 -1
        reportCompletion(result);  // 报告完成（回调）
        if (task->completion) task->completion->set_value(result);  // 设置同步结果
    }
    running_.store(false, std::memory_order_release);  // 标记线程已停止
}

// ========== 单个文件上传核心逻辑 ==========

/**
 * @brief 执行单个录音文件上传
 * @param[in] meta      录音元数据
 * @param[in] file_path 本地文件路径
 * @return 上传结果结构体
 * @note 包含前置验证、SHA256 计算、重试循环
 * @note 线程安全（读取配置时加锁）
 */
UploadResult RecordingUploader::doUpload(const RecordingMetadata& meta,
                                         const std::string& file_path) {
    UploadResult result;
    result.recording_id = generateRecordingId(meta);  // 生成录音唯一标识

    // 读取当前配置（快照）
    UploaderConfig config;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        config = config_;
    }

    // 验证配置：端点和设备 ID
    if (config.cloud_endpoint.empty() || !isSafeDeviceId(config.device_id)) {
        result.error_message = "invalid recording upload configuration";
        total_upload_errors_.fetch_add(1, std::memory_order_relaxed);  // 错误计数 +1
        return result;
    }

    // 验证文件：检查文件大小
    std::error_code error;
    const uint64_t file_size = std::filesystem::file_size(file_path, error);
    if (error || file_size == 0) {  // 文件不存在或为空
        result.error_message = "cannot read completed recording";
        total_upload_errors_.fetch_add(1, std::memory_order_relaxed);
        return result;
    }
    // 检查是否超过最大限制
    const uint64_t max_file_bytes = static_cast<uint64_t>(config.max_file_size_mb) *
        1024ULL * 1024ULL;
    if (file_size > max_file_bytes) {
        result.error_message = "recording exceeds configured upload size limit";
        total_upload_errors_.fetch_add(1, std::memory_order_relaxed);
        return result;
    }
    result.file_size_bytes = file_size;  // 记录文件大小

    // 计算文件 SHA256 校验和
    result.sha256 = computeSha256(file_path);
    if (result.sha256.empty()) {
        result.error_message = "failed to calculate recording checksum";
        total_upload_errors_.fetch_add(1, std::memory_order_relaxed);
        return result;
    }

    // 读取 HMAC 密钥
    const std::string hmac_secret = readSecretFile(config.hmac_secret_file);
    if (hmac_secret.size() < 32) {  // 密钥至少 32 字符
        result.error_message = "recording upload credential is unavailable";
        total_upload_errors_.fetch_add(1, std::memory_order_relaxed);
        return result;
    }

    // 初始化进度信息
    UploadProgress progress;
    progress.recording_id = result.recording_id;
    progress.total_bytes = file_size;
    const std::string url = config.cloud_endpoint + config.upload_path;  // 完整 URL
    const int attempt_count = config.max_retries + 1;  // 总尝试次数

    // 重试循环
    for (int attempt = 0; attempt < attempt_count; ++attempt) {
        // 检查是否正在停止
        if (stopping_.load(std::memory_order_acquire)) {
            result.error_message = "upload cancelled";
            return result;
        }

        // 重试等待（第一次尝试不等待）
        if (attempt > 0) {
            progress.status = "retrying upload";
            reportProgress(progress);
            for (int second = 0; second < config.retry_delay_sec; ++second) {
                if (stopping_.load(std::memory_order_acquire)) {
                    result.error_message = "upload cancelled";
                    return result;
                }
                std::this_thread::sleep_for(std::chrono::seconds(1));  // 每秒检查一次
            }
        }

        // 重置进度状态
        progress.bytes_sent = 0;
        progress.percent = 0;
        progress.status = "uploading";

        // 执行 HTTP 上传
        if (performHttpUpload(config, url, file_path, file_size, result.sha256,
                              hmac_secret, meta, progress)) {
            result.success = true;  // 上传成功
            result.cloud_file_path = result.recording_id;  // 云端路径等于录音 ID
            result.uploaded_at_ms = nowRealMs();  // 记录上传时间
            total_files_uploaded_.fetch_add(1, std::memory_order_relaxed);  // 成功计数 +1
            total_bytes_uploaded_.fetch_add(file_size, std::memory_order_relaxed);  // 字节计数累加
            return result;
        }
        // 上传失败，记录错误信息
        result.error_message = progress.status.empty() ? "upload failed" : progress.status;
    }

    total_upload_errors_.fetch_add(1, std::memory_order_relaxed);  // 最终失败计数
    return result;
}

// ========== HTTP 上传实现 ==========

/**
 * @brief 执行 HTTP 上传
 * @param[in] config        上传配置
 * @param[in] url           完整上传 URL
 * @param[in] file_path     本地文件路径
 * @param[in] file_size     文件大小（字节）
 * @param[in] content_sha256 文件内容 SHA256 哈希
 * @param[in] hmac_secret   HMAC 签名密钥
 * @param[in] meta          录音元数据
 * @param[out] progress     进度信息（会被更新）
 * @return true 表示上传成功，false 表示失败
 * @note 包含请求签名、分块发送、响应验证
 * @note 签名遵循云端 API 规范（v1 版本）
 */
bool RecordingUploader::performHttpUpload(
    const UploaderConfig& config,
    const std::string& url,
    const std::string& file_path,
    uint64_t file_size,
    const std::string& content_sha256,
    const std::string& hmac_secret,
    const RecordingMetadata& meta,
    UploadProgress& progress) {
    // 解析 URL
    ParsedHttpUrl parsed;
    if (!parseHttpUrl(url, parsed, progress.status)) return false;

    // 验证请求参数
    if (!isSafeDeviceId(config.device_id) || content_sha256.size() != 64) {
        progress.status = "invalid upload request metadata";
        return false;
    }

    // 生成录音 ID 和文件名
    const std::string recording_id = generateRecordingId(meta);
    const std::string filename = std::filesystem::path(
        meta.file_path.empty() ? file_path : meta.file_path).filename().string();

    // 验证录音元数据安全性
    if (recording_id.empty() || filename.empty() || containsHeaderControl(filename) ||
        containsHeaderControl(meta.event_types)) {
        progress.status = "unsafe recording metadata";
        return false;
    }

    // 生成签名时间戳和随机数
    const int64_t issued_at_ms = nowRealMs();  // 签名时间戳（毫秒）
    const std::string nonce = makeNonce();     // 随机数

    // 计算录制时长（秒）
    const int64_t duration_sec = std::max<int64_t>(
        0, (meta.end_real_ms - meta.start_real_ms) / 1000);

    // ========== 构建规范请求字符串（用于签名） ==========
    // 格式：v1\nMETHOD\nPATH\nDEVICE_ID\nRECORDING_ID\nSHA256\nSIZE\nTIMESTAMP\nNONCE\nFILENAME\nEVENTS\nSTART_MS\nEND_MS\nTRIGGER_MS\nCAMERA_ID\nDURATION\n
    const std::string canonical = "v1\nPOST\n" + parsed.target + "\n" +  // 方法和路径
        config.device_id + "\n" +                                   // 设备 ID
        recording_id + "\n" +                                        // 录音 ID
        content_sha256 + "\n" +                                     // 内容哈希
        std::to_string(file_size) + "\n" +                         // 文件大小
        std::to_string(issued_at_ms) + "\n" +                      // 时间戳
        nonce + "\n" +                                              // 随机数
        filename + "\n" +                                          // 文件名
        meta.event_types + "\n" +                                  // 事件类型
        std::to_string(meta.start_real_ms) + "\n" +              // 开始时间
        std::to_string(meta.end_real_ms) + "\n" +                // 结束时间
        std::to_string(meta.trigger_real_ms) + "\n" +            // 触发时间
        std::to_string(meta.camera_id) + "\n" +                  // 摄像头 ID
        std::to_string(duration_sec) + "\n";                      // 录制时长

    // 计算 HMAC-SHA256 签名
    const std::string signature = hmacSha256(hmac_secret, canonical);
    if (signature.empty()) {
        progress.status = "failed to sign upload request";
        return false;
    }

    // ========== 构建 HTTP 请求头 ==========
    std::ostringstream request;
    request << "POST " << parsed.target << " HTTP/1.1\r\n";
    request << "Host: " << parsed.host << ':' << parsed.port << "\r\n";
    request << "Content-Type: application/octet-stream\r\n";        // 二进制流
    request << "Content-Length: " << file_size << "\r\n";           // 内容长度
    request << "X-Device-Id: " << config.device_id << "\r\n";      // 设备标识
    request << "X-Recording-Id: " << recording_id << "\r\n";        // 录音标识
    request << "X-File-Name: " << filename << "\r\n";             // 文件名
    request << "X-Event-Types: " << meta.event_types << "\r\n";   // 事件类型
    request << "X-Start-Ms: " << meta.start_real_ms << "\r\n";    // 开始时间
    request << "X-End-Ms: " << meta.end_real_ms << "\r\n";       // 结束时间
    request << "X-Trigger-Ms: " << meta.trigger_real_ms << "\r\n"; // 触发时间
    request << "X-Camera-Id: " << meta.camera_id << "\r\n";       // 摄像头 ID
    request << "X-Duration-Sec: " << duration_sec << "\r\n";      // 录制时长
    request << "X-Content-Sha256: " << content_sha256 << "\r\n";  // 内容哈希
    request << "X-Upload-Issued-At: " << issued_at_ms << "\r\n"; // 签名时间戳
    request << "X-Upload-Nonce: " << nonce << "\r\n";             // 随机数
    request << "X-Upload-Signature: " << signature << "\r\n";    // 签名
    request << "Connection: close\r\n\r\n";                        // 关闭连接标识
    const std::string headers = request.str();

    // ========== 建立 TCP 连接 ==========
    std::string connect_error;
    const int socket_fd = connectHttpSocket(parsed, config.connect_timeout_sec, connect_error);
    if (socket_fd < 0) {
        progress.status = connect_error;
        return false;
    }

    // 设置上传超时
    const timeval upload_timeout {
        std::clamp(config.upload_timeout_sec, 1, 900), 0};
    setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &upload_timeout,
               sizeof(upload_timeout));
    setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &upload_timeout,
               sizeof(upload_timeout));

    // ========== 发送请求和数据 ==========
    bool success = false;
    do {
        // 发送 HTTP 请求头
        if (!sendAll(socket_fd, headers.data(), headers.size())) {
            progress.status = "failed to send upload headers";
            break;
        }

        // 打开文件并分块发送
        std::ifstream source(file_path, std::ios::binary);
        if (!source) {
            progress.status = "failed to reopen recording";
            break;
        }
        std::vector<char> buffer(static_cast<size_t>(config.chunk_size_bytes));  // 分块缓冲区
        uint64_t sent = 0;
        while (source) {
            source.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = source.gcount();
            if (count <= 0) break;
            // 发送数据块
            if (stopping_.load(std::memory_order_acquire) ||
                !sendAll(socket_fd, buffer.data(), static_cast<size_t>(count))) {
                progress.status = stopping_.load(std::memory_order_acquire)
                    ? "upload cancelled" : "failed to send recording data";
                break;
            }
            sent += static_cast<uint64_t>(count);  // 累加已发送字节
            progress.bytes_sent = sent;  // 更新进度
            progress.percent = static_cast<int>((sent * 100ULL) / file_size);  // 计算百分比
            reportProgress(progress);  // 报告进度回调
        }

        // 验证发送完成
        if (progress.bytes_sent != file_size) {
            if (progress.status.empty()) progress.status = "failed to read recording data";
            break;
        }

        // 读取服务器响应
        std::string response_error;
        if (!readSuccessStatus(socket_fd, response_error)) {
            progress.status = response_error;
            break;
        }

        // 上传成功
        progress.bytes_sent = file_size;
        progress.percent = 100;
        progress.status = "upload complete";
        reportProgress(progress);  // 报告最终进度
        success = true;
    } while (false);

    close(socket_fd);  // 关闭 socket
    return success;
}

// ========== 辅助函数 ==========

/**
 * @brief 生成录音唯一标识符
 * @param[in] meta 录音元数据
 * @return 录音 ID 字符串
 * @note 格式：YYYYMMDD_HHMMSS_mmm_c{CAMERA_ID}_{EVENT_TYPES}_{FINGERPRINT}
 * @note EVENT_TYPES 中的非字母数字字符会被替换为下划线
 * @note FINGERPRINT 是文件路径、事件类型、时间戳的哈希值（8位十六进制）
 */
std::string RecordingUploader::generateRecordingId(
    const RecordingMetadata& meta) const {
    // 获取时间戳（优先使用元数据中的，否则使用当前时间）
    const int64_t timestamp_ms = meta.start_real_ms > 0 ? meta.start_real_ms : nowRealMs();
    const std::time_t seconds = static_cast<std::time_t>(timestamp_ms / 1000);
    std::tm local_time {};
    localtime_r(&seconds, &local_time);  // 转换为本地时间

    // 计算指纹：文件路径 + 事件类型 + 时间戳的哈希
    const auto fingerprint = static_cast<uint32_t>(std::hash<std::string>{}
        (meta.file_path + "\n" + meta.event_types + "\n" +
        std::to_string(meta.start_real_ms) + "\n" +
        std::to_string(meta.trigger_real_ms) + "\n" +
        std::to_string(meta.camera_id)));

    // 构建 ID 字符串
    std::ostringstream output;
    // 时间部分：20240115_143022_123
    output << std::put_time(&local_time, "%Y%m%d_%H%M%S")
           << '_' << std::setw(3) << std::setfill('0')
           << static_cast<int>(timestamp_ms % 1000)
           << "_c" << std::max(-1, meta.camera_id);  // 摄像头 ID

    // 事件类型：过滤非字母数字字符
    if (!meta.event_types.empty()) {
        for (const unsigned char ch : meta.event_types) {
            output << (std::isalnum(ch) ? static_cast<char>(ch) : '_');
        }
    }

    // 指纹：8 位十六进制
    output << '_' << std::hex << std::setw(8) << std::setfill('0') << fingerprint;
    return output.str();
}

/**
 * @brief 计算文件的 SHA256 哈希值
 * @param[in] path 文件路径
 * @return 64 字符的十六进制哈希字符串，失败返回空
 * @note 使用 64KB 分块读取，适合大文件
 * @note 使用 RAII 自动管理 FFmpeg SHA 上下文
 */
std::string RecordingUploader::computeSha256(const std::string& path) {
    std::ifstream source(path, std::ios::binary);  // 二进制模式打开
    if (!source) return {};  // 打开失败

    // 创建并初始化 SHA256 上下文
    std::unique_ptr<AVSHA, void (*)(void*)> context(av_sha_alloc(), av_free);
    if (!context || av_sha_init(context.get(), 256) < 0) return {};  // 初始化失败

    // 分块读取并更新哈希
    std::array<uint8_t, 64 * 1024> buffer{};  // 64KB 缓冲区
    while (source) {
        source.read(reinterpret_cast<char*>(buffer.data()), buffer.size());
        const std::streamsize count = source.gcount();  // 实际读取字节数
        if (count > 0 && !sha256Update(context.get(), buffer.data(),
                                       static_cast<size_t>(count))) {
            return {};  // 更新失败
        }
    }
    if (!source.eof()) return {};  // 非正常结束（读取错误）

    // 生成最终哈希
    std::array<uint8_t, kSha256Bytes> digest{};
    av_sha_final(context.get(), digest.data());
    return bytesToHex(digest.data(), digest.size());  // 转为十六进制字符串
}

// ========== 回调报告函数 ==========

/**
 * @brief 报告上传进度
 * @param[in] progress 当前进度信息
 * @note 线程安全地从 progress_mutex_ 中获取回调并调用
 */
void RecordingUploader::reportProgress(const UploadProgress& progress) {
    ProgressCallback callback;
    {
        std::lock_guard<std::mutex> lock(progress_mutex_);
        callback = progress_callback_;  // 复制回调（可能为空）
    }
    if (callback) callback(progress);  // 执行回调
}

/**
 * @brief 报告上传完成
 * @param[in] result 上传结果
 * @note 线程安全地从 progress_mutex_ 中获取回调并调用
 */
void RecordingUploader::reportCompletion(const UploadResult& result) {
    CompletionCallback callback;
    {
        std::lock_guard<std::mutex> lock(progress_mutex_);
        callback = completion_callback_;  // 复制回调（可能为空）
    }
    if (callback) callback(result);  // 执行回调
}

}  // namespace recording
