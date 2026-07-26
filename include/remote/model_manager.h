#pragma once

#include "error_codes.h"
#include "command_types.h"
#include <string>
#include <vector>
#include <functional>
#include <map>
#include <mutex>

// 前向声明
namespace pipeline { class InferenceService; }

namespace remote {

// ============================================================================
// ModelManager: 模型文件远程管理
//
// 功能：
//   - 接收云端下发的模型文件
//   - SHA256 校验
//   - 模型版本管理
//   - 模型热切换 (不中断推理)
//   - 模型回滚
//   - 模型信息查询
// ============================================================================
class ModelManager {
public:
    using ProgressCallback = std::function<void(int percent, const std::string& status)>;
    using ResultCallback = std::function<void(bool success, const std::string& message)>;

    // 模型类型
    enum class ModelType {
        COCO,   // 人员/猫狗检测
        FIRE,   // 火焰/烟雾检测
        PPE     // 安全装备检测
    };

    // 模型信息
    struct ModelInfo {
        ModelType type;
        std::string name;           // 模型名称 (coco/fire/ppe)
        std::string display_name;   // 显示名称
        std::string version;
        std::string file_path;      // 当前使用路径
        std::string staging_path;  // 临时存放路径
        std::string sha256;        // 文件哈希
        std::string labels_file;   // 标签文件
        bool is_loaded = false;     // 是否已加载到推理引擎
        int64_t loaded_time = 0;    // 加载时间
        int64_t file_size = 0;     // 文件大小
    };

    // Manifest信息
    struct Manifest {
        std::string name;
        std::string display_name;
        std::string version;
        std::string file;
        std::string sha256;
        std::string target_platform;
        std::string rknn_runtime_version;
        int input_width = 640;
        int input_height = 640;
        std::vector<std::string> classes;
        std::string labels_file;
        std::string changelog;
        int64_t release_date = 0;
        bool deprecated = false;
    };

    // 更新结果
    struct UpdateResult {
        bool success = false;
        ErrorCode error_code = ErrorCode::SUCCESS;
        std::string message;
        std::string backup_path;
        std::string applied_version;
        bool hot_swapped = false;  // 是否热切换
    };

    // 构造/析构
    ModelManager(const std::string& model_dir, pipeline::InferenceService* inference);
    ~ModelManager();

    // 初始化
    bool initialize();

    // 更新模型
    // @param model_type 模型类型
    // @param url 下载URL
    // @param checksum SHA256校验和
    // @param manifest 模型清单 (可选)
    // @param apply_mode 生效模式: "hot_swap" 或 "restart"
    // @param on_progress 进度回调
    // @param on_result 结果回调
    void updateModel(
        ModelType model_type,
        const std::string& url,
        const std::string& checksum,
        const Manifest* manifest = nullptr,
        const std::string& apply_mode = "hot_swap",
        ProgressCallback on_progress = nullptr,
        ResultCallback on_result = nullptr
    );

    // 从内容更新模型 (Base64或原始内容)
    void updateModelFromContent(
        ModelType model_type,
        const std::string& content,
        const std::string& checksum,
        const Manifest* manifest = nullptr,
        const std::string& apply_mode = "hot_swap",
        ProgressCallback on_progress = nullptr,
        ResultCallback on_result = nullptr
    );

    // 热切换模型 (不重启服务)
    bool hotSwapModel(ModelType model_type, const std::string& new_model_path);

    // 回滚模型
    void rollbackModel(ModelType model_type, ResultCallback on_result = nullptr);

    // 获取所有模型信息
    std::vector<ModelInfo> getAllModels() const;

    // 获取指定模型信息
    ModelInfo getModelInfo(ModelType model_type) const;

    // 获取模型信息 (按名称)
    ModelInfo getModelInfoByName(const std::string& name) const;

    // 验证模型文件
    bool validateModel(const std::string& model_path, const std::string& expected_sha256);

    // 重新加载所有模型 (服务重启后调用)
    void reloadAllModels();

    // 获取模型目录
    std::string getModelDir() const;

private:
    // 下载模型
    bool downloadModel(const std::string& url, const std::string& output_path, ProgressCallback on_progress);

    // 校验SHA256
    bool verifyChecksum(const std::string& file_path, const std::string& expected_sha256);

    // 计算SHA256
    std::string computeChecksum(const std::string& file_path) const;

    // 备份模型
    bool backupModel(ModelType model_type);

    // 加载模型到推理引擎
    bool loadModelToInference(ModelType model_type, const std::string& model_path);

    // 从推理引擎卸载模型
    bool unloadModel(ModelType model_type);

    // 获取模型目录路径
    std::string getModelDir(ModelType model_type) const;

    // 获取模型名称
    std::string modelTypeToName(ModelType type) const;

    // 解析Manifest
    bool parseManifest(const std::string& json_str, Manifest& manifest) const;

private:
    std::string model_dir_;
    pipeline::InferenceService* inference_;
    std::map<ModelType, ModelInfo> models_;
    std::map<ModelType, std::string> backup_paths_;
    mutable std::mutex mutex_;
};

} // namespace remote
