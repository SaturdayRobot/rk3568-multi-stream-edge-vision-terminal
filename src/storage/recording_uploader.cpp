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

constexpr size_t kSha256Bytes = 32;
constexpr size_t kHmacBlockBytes = 64;
constexpr size_t kMaxResponseBytes = 16 * 1024;

struct ParsedHttpUrl {
    std::string host;
    std::string port;
    std::string target;
};

int64_t nowRealMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string trimWhitespace(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

bool containsHeaderControl(const std::string& value) {
    return std::any_of(value.begin(), value.end(), [](unsigned char ch) {
        return ch < 0x20 || ch == 0x7f;
    });
}

bool isSafeDeviceId(const std::string& value) {
    if (value.empty() || value.size() > 80) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return std::isalnum(ch) || ch == '.' || ch == '_' || ch == '-';
    });
}

std::string bytesToHex(const uint8_t* data, size_t size) {
    std::ostringstream output;
    output << std::hex << std::setfill('0');
    for (size_t index = 0; index < size; ++index) {
        output << std::setw(2) << static_cast<unsigned>(data[index]);
    }
    return output.str();
}

bool sha256Update(AVSHA* context, const uint8_t* data, size_t size) {
    if (!context || (!data && size != 0)) return false;
    while (size > 0) {
        const size_t chunk = std::min<size_t>(
            size, static_cast<size_t>(std::numeric_limits<unsigned int>::max()));
        av_sha_update(context, data, static_cast<unsigned int>(chunk));
        data += chunk;
        size -= chunk;
    }
    return true;
}

bool sha256Buffer(const uint8_t* data, size_t size,
                  std::array<uint8_t, kSha256Bytes>& digest) {
    std::unique_ptr<AVSHA, void (*)(void*)> context(av_sha_alloc(), av_free);
    if (!context || av_sha_init(context.get(), 256) < 0 ||
        !sha256Update(context.get(), data, size)) {
        return false;
    }
    av_sha_final(context.get(), digest.data());
    return true;
}

std::string hmacSha256(const std::string& secret, const std::string& message) {
    if (secret.empty()) return {};

    std::array<uint8_t, kHmacBlockBytes> key{};
    if (secret.size() > key.size()) {
        std::array<uint8_t, kSha256Bytes> hashed_key{};
        if (!sha256Buffer(
                reinterpret_cast<const uint8_t*>(secret.data()), secret.size(),
                hashed_key)) {
            return {};
        }
        std::copy(hashed_key.begin(), hashed_key.end(), key.begin());
    } else {
        std::copy(secret.begin(), secret.end(), key.begin());
    }

    std::array<uint8_t, kHmacBlockBytes> inner_pad{};
    std::array<uint8_t, kHmacBlockBytes> outer_pad{};
    for (size_t index = 0; index < key.size(); ++index) {
        inner_pad[index] = static_cast<uint8_t>(key[index] ^ 0x36U);
        outer_pad[index] = static_cast<uint8_t>(key[index] ^ 0x5cU);
    }

    std::array<uint8_t, kSha256Bytes> inner_digest{};
    std::unique_ptr<AVSHA, void (*)(void*)> inner(av_sha_alloc(), av_free);
    if (!inner || av_sha_init(inner.get(), 256) < 0 ||
        !sha256Update(inner.get(), inner_pad.data(), inner_pad.size()) ||
        !sha256Update(inner.get(),
                      reinterpret_cast<const uint8_t*>(message.data()),
                      message.size())) {
        return {};
    }
    av_sha_final(inner.get(), inner_digest.data());

    std::array<uint8_t, kSha256Bytes> digest{};
    std::unique_ptr<AVSHA, void (*)(void*)> outer(av_sha_alloc(), av_free);
    if (!outer || av_sha_init(outer.get(), 256) < 0 ||
        !sha256Update(outer.get(), outer_pad.data(), outer_pad.size()) ||
        !sha256Update(outer.get(), inner_digest.data(), inner_digest.size())) {
        return {};
    }
    av_sha_final(outer.get(), digest.data());
    return bytesToHex(digest.data(), digest.size());
}

std::string readSecretFile(const std::string& path) {
    if (path.empty()) return {};
    std::ifstream source(path, std::ios::binary);
    if (!source) return {};
    std::string secret((std::istreambuf_iterator<char>(source)),
                       std::istreambuf_iterator<char>());
    secret = trimWhitespace(std::move(secret));
    return containsHeaderControl(secret) ? std::string{} : secret;
}

std::string makeNonce() {
    std::array<uint8_t, 16> bytes{};
    std::ifstream random_source("/dev/urandom", std::ios::binary);
    if (random_source) {
        random_source.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
        if (random_source.gcount() == static_cast<std::streamsize>(bytes.size())) {
            return bytesToHex(bytes.data(), bytes.size());
        }
    }

    std::random_device random;
    for (auto& byte : bytes) byte = static_cast<uint8_t>(random());
    return bytesToHex(bytes.data(), bytes.size());
}

bool parseHttpUrl(const std::string& url, ParsedHttpUrl& parsed,
                  std::string& error) {
    constexpr std::string_view kHttp = "http://";
    constexpr std::string_view kHttps = "https://";
    if (url.compare(0, kHttps.size(), kHttps) == 0) {
        error = "https requires a TLS-enabled uploader build";
        return false;
    }
    if (url.compare(0, kHttp.size(), kHttp) != 0) {
        error = "upload endpoint must use http://";
        return false;
    }

    const std::string_view remainder(url.data() + kHttp.size(),
                                     url.size() - kHttp.size());
    const size_t slash = remainder.find('/');
    const std::string_view authority = remainder.substr(0, slash);
    parsed.target = slash == std::string_view::npos
        ? "/"
        : std::string(remainder.substr(slash));
    if (authority.empty() || authority.find('@') != std::string_view::npos ||
        containsHeaderControl(std::string(authority))) {
        error = "invalid upload endpoint";
        return false;
    }

    const size_t colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
        parsed.host = std::string(authority.substr(0, colon));
        parsed.port = std::string(authority.substr(colon + 1));
    } else {
        parsed.host = std::string(authority);
        parsed.port = "80";
    }
    if (parsed.host.empty() || parsed.port.empty() ||
        parsed.host.find(':') != std::string::npos ||
        !std::all_of(parsed.port.begin(), parsed.port.end(), [](unsigned char ch) {
            return std::isdigit(ch) != 0;
        })) {
        error = "invalid upload endpoint host or port";
        return false;
    }

    try {
        const int port = std::stoi(parsed.port);
        if (port < 1 || port > 65535) throw std::out_of_range("port");
    } catch (const std::exception&) {
        error = "invalid upload endpoint port";
        return false;
    }
    return true;
}

bool sendAll(int socket_fd, const void* data, size_t size) {
    const auto* cursor = static_cast<const uint8_t*>(data);
    while (size > 0) {
        const ssize_t sent = send(socket_fd, cursor, size, 0);
        if (sent < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (sent == 0) return false;
        cursor += sent;
        size -= static_cast<size_t>(sent);
    }
    return true;
}

int connectHttpSocket(const ParsedHttpUrl& parsed, int timeout_sec,
                      std::string& error) {
    struct addrinfo hints {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    struct addrinfo* addresses = nullptr;
    const int resolve = getaddrinfo(parsed.host.c_str(), parsed.port.c_str(),
                                    &hints, &addresses);
    if (resolve != 0) {
        error = "DNS resolution failed";
        return -1;
    }

    int socket_fd = -1;
    const int bounded_timeout = std::clamp(timeout_sec, 1, 300);
    const timeval timeout {bounded_timeout, 0};
    for (auto* address = addresses; address; address = address->ai_next) {
        socket_fd = socket(address->ai_family, address->ai_socktype,
                           address->ai_protocol);
        if (socket_fd < 0) continue;
        setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        if (connect(socket_fd, address->ai_addr, address->ai_addrlen) == 0) break;
        close(socket_fd);
        socket_fd = -1;
    }
    freeaddrinfo(addresses);
    if (socket_fd < 0) error = "connection failed";
    return socket_fd;
}

bool readSuccessStatus(int socket_fd, std::string& error) {
    std::string response;
    std::array<char, 1024> buffer{};
    while (response.size() < kMaxResponseBytes) {
        const ssize_t received = recv(socket_fd, buffer.data(), buffer.size(), 0);
        if (received < 0) {
            if (errno == EINTR) continue;
            error = "failed to receive upload response";
            return false;
        }
        if (received == 0) break;
        response.append(buffer.data(), static_cast<size_t>(received));
        const size_t eol = response.find("\r\n");
        if (eol != std::string::npos) break;
    }
    const size_t eol = response.find("\r\n");
    if (eol == std::string::npos) {
        error = "invalid upload response";
        return false;
    }
    std::istringstream status(response.substr(0, eol));
    std::string protocol;
    int code = 0;
    status >> protocol >> code;
    if (protocol.rfind("HTTP/", 0) != 0 || code < 200 || code >= 300) {
        error = "cloud returned HTTP " + std::to_string(code);
        return false;
    }
    return true;
}

}  // namespace

RecordingUploader::RecordingUploader(const UploaderConfig& config) : config_(config) {
    if (!config_.cloud_endpoint.empty() && config_.cloud_endpoint.back() == '/') {
        config_.cloud_endpoint.pop_back();
    }
    config_.max_retries = std::clamp(config_.max_retries, 0, 10);
    config_.retry_delay_sec = std::clamp(config_.retry_delay_sec, 0, 300);
    config_.chunk_size_bytes = std::clamp(config_.chunk_size_bytes, 4096, 1024 * 1024);
    config_.connect_timeout_sec = std::clamp(config_.connect_timeout_sec, 1, 300);
    config_.upload_timeout_sec = std::clamp(config_.upload_timeout_sec, 1, 900);
    config_.max_pending_uploads = std::clamp(config_.max_pending_uploads, 1, 64);
    config_.max_file_size_mb = std::clamp(config_.max_file_size_mb, 1, 500);
}

RecordingUploader::~RecordingUploader() {
    stop();
}

void RecordingUploader::setCloudEndpoint(const std::string& endpoint) {
    std::lock_guard<std::mutex> lock(config_mutex_);
    config_.cloud_endpoint = endpoint;
    while (!config_.cloud_endpoint.empty() &&
           config_.cloud_endpoint.back() == '/') {
        config_.cloud_endpoint.pop_back();
    }
}

void RecordingUploader::setDeviceId(const std::string& device_id) {
    std::lock_guard<std::mutex> lock(config_mutex_);
    config_.device_id = device_id;
}

void RecordingUploader::setRetryPolicy(int max_retries, int retry_delay_sec) {
    std::lock_guard<std::mutex> lock(config_mutex_);
    config_.max_retries = std::clamp(max_retries, 0, 10);
    config_.retry_delay_sec = std::clamp(retry_delay_sec, 0, 300);
}

void RecordingUploader::setProgressCallback(ProgressCallback callback) {
    std::lock_guard<std::mutex> lock(progress_mutex_);
    progress_callback_ = std::move(callback);
}

void RecordingUploader::setCompletionCallback(CompletionCallback callback) {
    std::lock_guard<std::mutex> lock(progress_mutex_);
    completion_callback_ = std::move(callback);
}

bool RecordingUploader::configured() const {
    std::lock_guard<std::mutex> lock(config_mutex_);
    return config_.cloud_endpoint.rfind("http://", 0) == 0 &&
           isSafeDeviceId(config_.device_id) &&
           !config_.hmac_secret_file.empty();
}

bool RecordingUploader::uploadAsync(const RecordingMetadata& meta,
                                    const std::string& file_path) {
    if (stopping_.load(std::memory_order_acquire) || !configured()) return false;
    auto task = std::make_shared<UploadTask>();
    task->metadata = meta;
    task->file_path = file_path;
    if (!enqueueTask(task)) return false;
    startWorkerIfNeeded();
    return true;
}

UploadResult RecordingUploader::uploadSync(const RecordingMetadata& meta,
                                           const std::string& file_path) {
    UploadResult rejected;
    rejected.recording_id = generateRecordingId(meta);
    if (stopping_.load(std::memory_order_acquire) || !configured()) {
        rejected.error_message = "recording uploader is not configured";
        return rejected;
    }

    auto task = std::make_shared<UploadTask>();
    task->metadata = meta;
    task->file_path = file_path;
    task->completion = std::make_shared<std::promise<UploadResult>>();
    auto future = task->completion->get_future();
    if (!enqueueTask(task)) {
        rejected.error_message = "recording upload queue is full or stopping";
        return rejected;
    }
    startWorkerIfNeeded();
    return future.get();
}

bool RecordingUploader::enqueueTask(const std::shared_ptr<UploadTask>& task) {
    UploaderConfig config;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        config = config_;
    }
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (stopping_.load(std::memory_order_acquire) ||
            task_queue_.size() >= static_cast<size_t>(config.max_pending_uploads)) {
            dropped_upload_tasks_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        task_queue_.push_back(task);
    }
    queue_cv_.notify_one();
    return true;
}

void RecordingUploader::startWorkerIfNeeded() {
    if (stopping_.load(std::memory_order_acquire)) return;
    bool expected = false;
    if (running_.compare_exchange_strong(expected, true,
                                         std::memory_order_acq_rel)) {
        worker_thread_ = std::thread(&RecordingUploader::workerLoop, this);
    }
}

size_t RecordingUploader::pendingCount() const {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    return task_queue_.size();
}

size_t RecordingUploader::activeCount() const {
    return active_uploads_.load(std::memory_order_relaxed);
}

void RecordingUploader::stop() {
    std::deque<std::shared_ptr<UploadTask>> cancelled;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        stopping_.store(true, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        cancelled.swap(task_queue_);
    }
    for (const auto& task : cancelled) {
        if (task && task->completion) {
            UploadResult result;
            result.recording_id = generateRecordingId(task->metadata);
            result.error_message = "upload cancelled during shutdown";
            task->completion->set_value(std::move(result));
        }
    }
    queue_cv_.notify_all();
    if (worker_thread_.joinable()) worker_thread_.join();
    stopping_.store(false, std::memory_order_release);
}

void RecordingUploader::clearQueue() {
    std::deque<std::shared_ptr<UploadTask>> cancelled;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        cancelled.swap(task_queue_);
    }
    for (const auto& task : cancelled) {
        if (task && task->completion) {
            UploadResult result;
            result.recording_id = generateRecordingId(task->metadata);
            result.error_message = "upload queue cleared";
            task->completion->set_value(std::move(result));
        }
    }
}

void RecordingUploader::workerLoop() {
    utils::applyThreadRuntime("recording_upload", "record-upload");
    while (true) {
        std::shared_ptr<UploadTask> task;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait(lock, [this] {
                return stopping_.load(std::memory_order_acquire) || !task_queue_.empty();
            });
            if (stopping_.load(std::memory_order_acquire) && task_queue_.empty()) break;
            task = std::move(task_queue_.front());
            task_queue_.pop_front();
        }

        active_uploads_.fetch_add(1, std::memory_order_relaxed);
        const UploadResult result = doUpload(task->metadata, task->file_path);
        active_uploads_.fetch_sub(1, std::memory_order_relaxed);
        reportCompletion(result);
        if (task->completion) task->completion->set_value(result);
    }
    running_.store(false, std::memory_order_release);
}

UploadResult RecordingUploader::doUpload(const RecordingMetadata& meta,
                                         const std::string& file_path) {
    UploadResult result;
    result.recording_id = generateRecordingId(meta);

    UploaderConfig config;
    {
        std::lock_guard<std::mutex> lock(config_mutex_);
        config = config_;
    }
    if (config.cloud_endpoint.empty() || !isSafeDeviceId(config.device_id)) {
        result.error_message = "invalid recording upload configuration";
        total_upload_errors_.fetch_add(1, std::memory_order_relaxed);
        return result;
    }

    std::error_code error;
    const uint64_t file_size = std::filesystem::file_size(file_path, error);
    if (error || file_size == 0) {
        result.error_message = "cannot read completed recording";
        total_upload_errors_.fetch_add(1, std::memory_order_relaxed);
        return result;
    }
    const uint64_t max_file_bytes = static_cast<uint64_t>(config.max_file_size_mb) *
        1024ULL * 1024ULL;
    if (file_size > max_file_bytes) {
        result.error_message = "recording exceeds configured upload size limit";
        total_upload_errors_.fetch_add(1, std::memory_order_relaxed);
        return result;
    }
    result.file_size_bytes = file_size;
    result.sha256 = computeSha256(file_path);
    if (result.sha256.empty()) {
        result.error_message = "failed to calculate recording checksum";
        total_upload_errors_.fetch_add(1, std::memory_order_relaxed);
        return result;
    }

    const std::string hmac_secret = readSecretFile(config.hmac_secret_file);
    if (hmac_secret.size() < 32) {
        result.error_message = "recording upload credential is unavailable";
        total_upload_errors_.fetch_add(1, std::memory_order_relaxed);
        return result;
    }

    UploadProgress progress;
    progress.recording_id = result.recording_id;
    progress.total_bytes = file_size;
    const std::string url = config.cloud_endpoint + config.upload_path;
    const int attempt_count = config.max_retries + 1;
    for (int attempt = 0; attempt < attempt_count; ++attempt) {
        if (stopping_.load(std::memory_order_acquire)) {
            result.error_message = "upload cancelled";
            return result;
        }
        if (attempt > 0) {
            progress.status = "retrying upload";
            reportProgress(progress);
            for (int second = 0; second < config.retry_delay_sec; ++second) {
                if (stopping_.load(std::memory_order_acquire)) {
                    result.error_message = "upload cancelled";
                    return result;
                }
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
        }

        progress.bytes_sent = 0;
        progress.percent = 0;
        progress.status = "uploading";
        if (performHttpUpload(config, url, file_path, file_size, result.sha256,
                              hmac_secret, meta, progress)) {
            result.success = true;
            result.cloud_file_path = result.recording_id;
            result.uploaded_at_ms = nowRealMs();
            total_files_uploaded_.fetch_add(1, std::memory_order_relaxed);
            total_bytes_uploaded_.fetch_add(file_size, std::memory_order_relaxed);
            return result;
        }
        result.error_message = progress.status.empty() ? "upload failed" : progress.status;
    }

    total_upload_errors_.fetch_add(1, std::memory_order_relaxed);
    return result;
}

bool RecordingUploader::performHttpUpload(
    const UploaderConfig& config,
    const std::string& url,
    const std::string& file_path,
    uint64_t file_size,
    const std::string& content_sha256,
    const std::string& hmac_secret,
    const RecordingMetadata& meta,
    UploadProgress& progress) {
    ParsedHttpUrl parsed;
    if (!parseHttpUrl(url, parsed, progress.status)) return false;
    if (!isSafeDeviceId(config.device_id) || content_sha256.size() != 64) {
        progress.status = "invalid upload request metadata";
        return false;
    }

    const std::string recording_id = generateRecordingId(meta);
    const std::string filename = std::filesystem::path(
        meta.file_path.empty() ? file_path : meta.file_path).filename().string();
    if (recording_id.empty() || filename.empty() || containsHeaderControl(filename) ||
        containsHeaderControl(meta.event_types)) {
        progress.status = "unsafe recording metadata";
        return false;
    }

    const int64_t issued_at_ms = nowRealMs();
    const std::string nonce = makeNonce();
    const int64_t duration_sec = std::max<int64_t>(
        0, (meta.end_real_ms - meta.start_real_ms) / 1000);
    const std::string canonical = "v1\nPOST\n" + parsed.target + "\n" +
        config.device_id + "\n" + recording_id + "\n" + content_sha256 + "\n" +
        std::to_string(file_size) + "\n" + std::to_string(issued_at_ms) + "\n" +
        nonce + "\n" + filename + "\n" + meta.event_types + "\n" +
        std::to_string(meta.start_real_ms) + "\n" +
        std::to_string(meta.end_real_ms) + "\n" +
        std::to_string(meta.trigger_real_ms) + "\n" +
        std::to_string(meta.camera_id) + "\n" + std::to_string(duration_sec) + "\n";
    const std::string signature = hmacSha256(hmac_secret, canonical);
    if (signature.empty()) {
        progress.status = "failed to sign upload request";
        return false;
    }

    std::ostringstream request;
    request << "POST " << parsed.target << " HTTP/1.1\r\n";
    request << "Host: " << parsed.host << ':' << parsed.port << "\r\n";
    request << "Content-Type: application/octet-stream\r\n";
    request << "Content-Length: " << file_size << "\r\n";
    request << "X-Device-Id: " << config.device_id << "\r\n";
    request << "X-Recording-Id: " << recording_id << "\r\n";
    request << "X-File-Name: " << filename << "\r\n";
    request << "X-Event-Types: " << meta.event_types << "\r\n";
    request << "X-Start-Ms: " << meta.start_real_ms << "\r\n";
    request << "X-End-Ms: " << meta.end_real_ms << "\r\n";
    request << "X-Trigger-Ms: " << meta.trigger_real_ms << "\r\n";
    request << "X-Camera-Id: " << meta.camera_id << "\r\n";
    request << "X-Duration-Sec: " << duration_sec << "\r\n";
    request << "X-Content-Sha256: " << content_sha256 << "\r\n";
    request << "X-Upload-Issued-At: " << issued_at_ms << "\r\n";
    request << "X-Upload-Nonce: " << nonce << "\r\n";
    request << "X-Upload-Signature: " << signature << "\r\n";
    request << "Connection: close\r\n\r\n";
    const std::string headers = request.str();

    std::string connect_error;
    const int socket_fd = connectHttpSocket(parsed, config.connect_timeout_sec, connect_error);
    if (socket_fd < 0) {
        progress.status = connect_error;
        return false;
    }
    const timeval upload_timeout {
        std::clamp(config.upload_timeout_sec, 1, 900), 0};
    setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &upload_timeout,
               sizeof(upload_timeout));
    setsockopt(socket_fd, SOL_SOCKET, SO_SNDTIMEO, &upload_timeout,
               sizeof(upload_timeout));

    bool success = false;
    do {
        if (!sendAll(socket_fd, headers.data(), headers.size())) {
            progress.status = "failed to send upload headers";
            break;
        }
        std::ifstream source(file_path, std::ios::binary);
        if (!source) {
            progress.status = "failed to reopen recording";
            break;
        }
        std::vector<char> buffer(static_cast<size_t>(config.chunk_size_bytes));
        uint64_t sent = 0;
        while (source) {
            source.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = source.gcount();
            if (count <= 0) break;
            if (stopping_.load(std::memory_order_acquire) ||
                !sendAll(socket_fd, buffer.data(), static_cast<size_t>(count))) {
                progress.status = stopping_.load(std::memory_order_acquire)
                    ? "upload cancelled" : "failed to send recording data";
                break;
            }
            sent += static_cast<uint64_t>(count);
            progress.bytes_sent = sent;
            progress.percent = static_cast<int>((sent * 100ULL) / file_size);
            reportProgress(progress);
        }
        if (progress.bytes_sent != file_size) {
            if (progress.status.empty()) progress.status = "failed to read recording data";
            break;
        }
        std::string response_error;
        if (!readSuccessStatus(socket_fd, response_error)) {
            progress.status = response_error;
            break;
        }
        progress.bytes_sent = file_size;
        progress.percent = 100;
        progress.status = "upload complete";
        reportProgress(progress);
        success = true;
    } while (false);
    close(socket_fd);
    return success;
}

std::string RecordingUploader::generateRecordingId(
    const RecordingMetadata& meta) const {
    const int64_t timestamp_ms = meta.start_real_ms > 0 ? meta.start_real_ms : nowRealMs();
    const std::time_t seconds = static_cast<std::time_t>(timestamp_ms / 1000);
    std::tm local_time {};
    localtime_r(&seconds, &local_time);

    const auto fingerprint = static_cast<uint32_t>(std::hash<std::string>{}(
        meta.file_path + "\n" + meta.event_types + "\n" +
        std::to_string(meta.start_real_ms) + "\n" +
        std::to_string(meta.trigger_real_ms) + "\n" +
        std::to_string(meta.camera_id)));
    std::ostringstream output;
    output << std::put_time(&local_time, "%Y%m%d_%H%M%S")
           << '_' << std::setw(3) << std::setfill('0')
           << static_cast<int>(timestamp_ms % 1000)
           << "_c" << std::max(-1, meta.camera_id);
    if (!meta.event_types.empty()) {
        for (const unsigned char ch : meta.event_types) {
            output << (std::isalnum(ch) ? static_cast<char>(ch) : '_');
        }
    }
    output << '_' << std::hex << std::setw(8) << std::setfill('0') << fingerprint;
    return output.str();
}

std::string RecordingUploader::computeSha256(const std::string& path) {
    std::ifstream source(path, std::ios::binary);
    if (!source) return {};
    std::unique_ptr<AVSHA, void (*)(void*)> context(av_sha_alloc(), av_free);
    if (!context || av_sha_init(context.get(), 256) < 0) return {};

    std::array<uint8_t, 64 * 1024> buffer{};
    while (source) {
        source.read(reinterpret_cast<char*>(buffer.data()), buffer.size());
        const std::streamsize count = source.gcount();
        if (count > 0 && !sha256Update(context.get(), buffer.data(),
                                       static_cast<size_t>(count))) {
            return {};
        }
    }
    if (!source.eof()) return {};
    std::array<uint8_t, kSha256Bytes> digest{};
    av_sha_final(context.get(), digest.data());
    return bytesToHex(digest.data(), digest.size());
}

void RecordingUploader::reportProgress(const UploadProgress& progress) {
    ProgressCallback callback;
    {
        std::lock_guard<std::mutex> lock(progress_mutex_);
        callback = progress_callback_;
    }
    if (callback) callback(progress);
}

void RecordingUploader::reportCompletion(const UploadResult& result) {
    CompletionCallback callback;
    {
        std::lock_guard<std::mutex> lock(progress_mutex_);
        callback = completion_callback_;
    }
    if (callback) callback(result);
}

}  // namespace recording
