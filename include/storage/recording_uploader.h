#pragma once

/**
 * @file recording_uploader.h
 * @brief 事件录制上传器
 *
 * 负责将录制完成的视频文件上传到云端服务器。
 * The uploader runs independently from video/recording threads. It uses a
 * bounded FIFO queue and streams files from disk instead of buffering clips in
 * RAM.
 */

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "storage/recording_metadata.h"

namespace recording {

// ============================================================================
// 上传配置
// ============================================================================
struct UploaderConfig {
    std::string cloud_endpoint;
    std::string upload_path = "/api/recordings/upload";
    std::string device_id;
    std::string hmac_secret_file;
    int max_retries = 3;
    int retry_delay_sec = 5;
    int chunk_size_bytes = 64 * 1024;
    int connect_timeout_sec = 15;
    int upload_timeout_sec = 300;
    int max_pending_uploads = 16;
    int max_file_size_mb = 500;
};

// ============================================================================
// 上传进度信息
// ============================================================================
struct UploadProgress {
    std::string recording_id;        // 录制 ID
    uint64_t bytes_sent = 0;         // 已发送字节数
    uint64_t total_bytes = 0;        // 总字节数
    int percent = 0;                 // 进度百分比 (0-100)
    std::string status;              // 状态描述
};

// ============================================================================
// 上传结果信息
// ============================================================================
struct UploadResult {
    std::string recording_id;        // 录制 ID
    bool success = false;            // 是否成功
    std::string error_message;       // 错误信息（失败时）
    std::string cloud_file_path;     // 云端文件路径（成功时）
    uint64_t file_size_bytes = 0;    // 文件大小
    std::string sha256;              // SHA256 校验码
    int64_t uploaded_at_ms = 0;      // 上传完成时间戳
};

// ============================================================================
// RecordingUploader 类
// ============================================================================
class RecordingUploader {
public:
    using ProgressCallback = std::function<void(const UploadProgress&)>;
    using CompletionCallback = std::function<void(const UploadResult&)>;

    explicit RecordingUploader(const UploaderConfig& config);
    ~RecordingUploader();

    // 禁止拷贝
    RecordingUploader(const RecordingUploader&) = delete;
    RecordingUploader& operator=(const RecordingUploader&) = delete;

    // ------------------------------------------------------------------------
    // 配置方法
    // ------------------------------------------------------------------------

    void setCloudEndpoint(const std::string& endpoint);
    void setDeviceId(const std::string& device_id);
    void setRetryPolicy(int max_retries, int retry_delay_sec);
    void setProgressCallback(ProgressCallback callback);
    void setCompletionCallback(CompletionCallback callback);

    // ------------------------------------------------------------------------
    // 上传接口
    // ------------------------------------------------------------------------

    /**
     * 异步上传录制文件
     * @param meta 录制元数据
     * @param file_path 本地文件路径
     * @return true 表示成功加入上传队列
     */
    bool uploadAsync(const RecordingMetadata& meta, const std::string& file_path);

    /**
     * 同步上传录制文件（会阻塞直到完成）
     * @param meta 录制元数据
     * @param file_path 本地文件路径
     * @return 上传结果
     */
    UploadResult uploadSync(const RecordingMetadata& meta, const std::string& file_path);

    // ------------------------------------------------------------------------
    // 状态查询
    // ------------------------------------------------------------------------

    bool isRunning() const { return running_.load(); }
    bool configured() const;
    size_t pendingCount() const;
    size_t activeCount() const;
    uint64_t droppedTaskCount() const {
        return dropped_upload_tasks_.load(std::memory_order_relaxed);
    }

    // ------------------------------------------------------------------------
    // 控制接口
    // ------------------------------------------------------------------------

    void stop();
    void clearQueue();

private:
    // 内部任务结构
    struct UploadTask {
        RecordingMetadata metadata;
        std::string file_path;
        std::shared_ptr<std::promise<UploadResult>> completion;
    };

    // 工作线程
    void workerLoop();
    UploadResult doUpload(const RecordingMetadata& meta, const std::string& file_path);
    bool performHttpUpload(const UploaderConfig& config,
                          const std::string& url,
                          const std::string& file_path,
                          uint64_t file_size,
                          const std::string& content_sha256,
                          const std::string& hmac_secret,
                          const RecordingMetadata& meta,
                          UploadProgress& progress);

    bool enqueueTask(const std::shared_ptr<UploadTask>& task);
    void startWorkerIfNeeded();

    // 工具方法
    std::string generateRecordingId(const RecordingMetadata& meta) const;
    std::string computeSha256(const std::string& path);
    void reportProgress(const UploadProgress& progress);
    void reportCompletion(const UploadResult& result);

    UploaderConfig config_;
    mutable std::mutex config_mutex_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stopping_{false};
    std::thread worker_thread_;

    mutable std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<std::shared_ptr<UploadTask>> task_queue_;

    std::mutex progress_mutex_;
    ProgressCallback progress_callback_;
    CompletionCallback completion_callback_;

    std::atomic<size_t> active_uploads_{0};
    std::atomic<uint64_t> total_bytes_uploaded_{0};
    std::atomic<uint64_t> total_files_uploaded_{0};
    std::atomic<uint64_t> total_upload_errors_{0};
    std::atomic<uint64_t> dropped_upload_tasks_{0};
};

}  // namespace recording
