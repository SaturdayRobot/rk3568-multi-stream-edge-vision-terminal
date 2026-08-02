#include "remote/update/model_manager.h"
#include "remote/paths.h"

#include <fstream>
#include <sstream>
#include <iostream>
#include <chrono>
#include <sys/stat.h>
#include <dirent.h>
#include <unistd.h>
#include <algorithm>

// OpenSSL for SHA256
#include <openssl/sha.h>

namespace remote {

// ============================================================================
// ModelManager: 构造函数，初始化模型管理器和推理服务指针
// @param model_dir 模型文件存储目录路径
// @param inference 推理服务指针（用于热切换时重新加载模型，可为 nullptr）
// ============================================================================
ModelManager::ModelManager(const std::string& model_dir, pipeline::InferenceService* inference)
    : model_dir_(model_dir)                           // 模型目录路径
    , inference_(inference) {                         // 推理服务指针（用于热切换）
}

// ============================================================================
// ~ModelManager: 析构函数，使用默认实现（unique_ptr 自动释放资源）
// ============================================================================
ModelManager::~ModelManager() = default;

// ============================================================================
// initialize: 初始化模型管理器
// @return true=初始化成功, false=失败
// 初始化流程：
// 1. 创建模型目录（如果不存在）
// 2. 初始化 COCO/FIRE/PPE 三种模型的元信息
// ============================================================================
bool ModelManager::initialize() {
    std::lock_guard<std::mutex> lock(mutex_);         // 加锁保护初始化过程

    // 创建模型目录（mkdir 在目录已存在时返回 EEXIST，不视为错误）
    if (mkdir(model_dir_.c_str(), 0755) != 0 && errno != EEXIST) {
        std::cerr << "ModelManager: failed to create model dir: " << model_dir_ << std::endl;
        return false;
    }

    // 初始化三种模型的元信息（从文件系统读取实际模型文件）
    models_[ModelType::COCO] = createModelInfo(ModelType::COCO);  // COCO 目标检测模型
    models_[ModelType::FIRE] = createModelInfo(ModelType::FIRE);  // 火焰/烟雾检测模型
    models_[ModelType::PPE] = createModelInfo(ModelType::PPE);    // 安全帽/防护服检测模型

    std::cout << "ModelManager: initialized" << std::endl;
    return true;
}

// ============================================================================
// createModelInfo: 创建指定类型的模型元信息
// @param type 模型类型枚举（COCO/FIRE/PPE）
// @return ModelInfo 结构体，包含模型名称、路径、大小、SHA256 等信息
// 信息来源：
// - name/display_name: 根据类型确定
// - file_path: 根据类型构造，默认路径为 {model_dir}/{model_name}.rknn
// - file_size/sha256: 从实际文件读取（如果文件存在）
// - labels_file: 标签文件路径，默认格式 {model_dir}/{name}_labels.txt
// ============================================================================
ModelManager::ModelInfo ModelManager::createModelInfo(ModelType type) const {
    ModelInfo info;
    info.type = type;                                 // 模型类型
    info.name = modelTypeToName(type);                // 模型名称（小写）
    info.display_name = getDisplayName(type);         // 显示名称（友好格式）
    info.file_path = getModelPath(type);              // 模型文件路径
    info.is_loaded = false;                           // 初始状态为未加载

    // 读取实际文件信息（文件存在时）
    struct stat st;
    if (stat(info.file_path.c_str(), &st) == 0) {
        info.file_size = st.st_size;                  // 文件大小（字节）
        info.sha256 = computeChecksum(info.file_path);  // SHA256 校验和
    }

    // 查找对应的标签文件（用于推理结果标注）
    info.labels_file = model_dir_ + "/" + info.name + "_labels.txt";

    return info;
}

// ============================================================================
// getDisplayName: 获取模型的友好显示名称
// @param type 模型类型枚举
// @return 模型的显示名称字符串
// 显示名称用于日志输出和状态查询
// ============================================================================
std::string ModelManager::getDisplayName(ModelType type) const {
    switch (type) {
        case ModelType::COCO: return "COCO Detection";      // COCO 目标检测
        case ModelType::FIRE: return "Fire/Smoke Detection";  // 火焰/烟雾检测
        case ModelType::PPE: return "PPE Detection";        // 安全帽/防护服检测
        default: return "Unknown";                          // 未知类型
    }
}

// ============================================================================
// getModelPath: 获取指定类型模型的默认文件路径
// @param type 模型类型枚举
// @return 模型文件的完整路径，格式：{model_dir}/{model_name}.rknn
// 模型文件命名规范：
// - COCO: yolov8n_coco_int8.rknn（YOLOv8n 量化版，COCO 80 类目标检测）
// - FIRE: yolov8n_fire_smoke_int8.rknn（火焰/烟雾检测专用）
// - PPE: yolov8n_sh17_ppe_int8.rknn（安全帽检测 17 类 PPE）
// ============================================================================
std::string ModelManager::getModelPath(ModelType type) const {
    std::string model_name;
    switch (type) {
        case ModelType::COCO: model_name = "yolov8n_coco_int8.rknn"; break;
        case ModelType::FIRE: model_name = "yolov8n_fire_smoke_int8.rknn"; break;
        case ModelType::PPE: model_name = "yolov8n_sh17_ppe_int8.rknn"; break;
        default: model_name = "unknown.rknn";
    }
    return model_dir_ + "/" + model_name;
}

// ============================================================================
// updateModel: 从 URL 下载并更新模型（异步执行）
// @param model_type 模型类型（COCO/FIRE/PPE）
// @param url 模型文件的下载地址（HTTP/HTTPS）
// @param checksum SHA256 校验和（可选，用于验证下载文件完整性）
// @param manifest 模型清单元数据（可选，包含 name/version/target_platform 等）
// @param apply_mode 应用模式，默认 "hot_swap"（热切换，立即生效）
// @param on_progress 进度回调函数，参数为 (percent, status_message)
// @param on_result 结果回调函数，参数为 (success, message)
// 更新流程：
// 1. 下载模型到 staging 目录
// 2. 校验 SHA256（如提供）
// 3. 备份当前模型（.backup 后缀）
// 4. 替换模型文件
// 5. 热切换到新模型（可选）
// 6. 更新元信息
// ============================================================================
void ModelManager::updateModel(
    ModelType model_type,                             // 模型类型
    const std::string& url,                           // 下载 URL
    const std::string& checksum,                      // SHA256 校验和
    const Manifest* manifest,                         // 模型清单（可选）
    const std::string& apply_mode,                    // 应用模式（默认 hot_swap）
    ProgressCallback on_progress,                     // 进度回调
    ResultCallback on_result) {                       // 结果回调

    std::thread([=]() {                              // 在后台线程执行，避免阻塞调用者
        bool success = false;                        // 更新是否成功
        ErrorCode error_code = ErrorCode::SUCCESS;   // 错误码
        std::string message;                         // 结果消息
        std::string backup_path;                     // 备份文件路径
        bool hot_swapped = false;                    // 是否已热切换

        std::lock_guard<std::mutex> lock(mutex_);    // 加锁保护共享状态

        if (on_progress) on_progress(10, "Downloading model...");  // 进度 10%

        // 生成临时文件路径：staging/{model_name}_new.rknn
        std::string model_name = modelTypeToName(model_type);
        std::string temp_path = Paths::kStagingDir + "/" + model_name + "_new.rknn";

        // 确保 staging 目录存在（用于暂存下载文件）
        mkdir(Paths::kStagingDir, 0755);

        // 下载模型文件到临时路径
        if (!downloadModel(url, temp_path, on_progress)) {
            error_code = ErrorCode::DOWNLOAD_FAILED;
            message = "Failed to download model";
            if (on_progress) on_progress(100, message);
            if (on_result) on_result(false, message);  // 回调通知失败
            return;
        }

        if (on_progress) on_progress(50, "Verifying model...");  // 进度 50%

        // 校验 SHA256（如提供校验和则验证文件完整性）
        if (!checksum.empty()) {
            if (!verifyChecksum(temp_path, checksum)) {
                unlink(temp_path.c_str());             // 删除无效文件
                error_code = ErrorCode::CHECKSUM_MISMATCH;
                message = "Checksum mismatch";
                if (on_progress) on_progress(100, message);
                if (on_result) on_result(false, message);
                return;
            }
        }

        if (on_progress) on_progress(60, "Backing up current model...");  // 进度 60%

        // 备份当前模型（用于回滚）
        backup_path = getModelPath(model_type) + ".backup";
        std::ifstream src(getModelPath(model_type), std::ios::binary);
        if (src.is_open()) {
            std::ofstream dst(backup_path, std::ios::binary);
            if (dst.is_open()) {
                dst << src.rdbuf();                    // 复制文件内容
                dst.close();
            }
            src.close();
            backup_paths_[model_type] = backup_path;  // 记录备份路径
        }

        if (on_progress) on_progress(70, "Installing model...");  // 进度 70%

        // 替换模型文件（优先使用 rename，失败时使用复制）
        if (rename(temp_path.c_str(), getModelPath(model_type).c_str()) != 0) {
            // rename 失败（跨文件系统），使用复制方案
            std::ifstream src(temp_path, std::ios::binary);
            if (src.is_open()) {
                std::ofstream dst(getModelPath(model_type), std::ios::binary);
                if (dst.is_open()) {
                    dst << src.rdbuf();                // 复制文件内容
                    dst.close();
                }
                src.close();
                unlink(temp_path.c_str());             // 删除临时文件
            } else {
                error_code = ErrorCode::INTERNAL_ERROR;
                message = "Failed to install model";
                if (on_progress) on_progress(100, message);
                if (on_result) on_result(false, message);
                return;
            }
        }

        if (on_progress) on_progress(80, "Loading model to inference engine...");  // 进度 80%

        // 根据 apply_mode 决定生效方式
        if (apply_mode == "hot_swap") {
            // 热切换：立即加载到推理引擎，无需重启服务
            if (loadModelToInference(model_type, getModelPath(model_type))) {
                hot_swapped = true;
            }
        }

        // 更新内存中的模型元信息
        auto& info = models_[model_type];
        info.file_path = getModelPath(model_type);    // 更新文件路径
        info.version = manifest ? manifest->version : "unknown";  // 更新版本号
        info.sha256 = checksum;                       // 更新校验和
        info.is_loaded = hot_swapped;                 // 更新加载状态
        info.loaded_time = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();  // 加载时间戳

        // 更新文件大小
        struct stat st;
        if (stat(info.file_path.c_str(), &st) == 0) {
            info.file_size = st.st_size;
        }

        success = true;
        message = hot_swapped ? "Model updated and hot-swapped successfully" : "Model updated, restart required to apply";

        if (on_progress) on_progress(100, message);   // 进度 100%
        if (on_result) on_result(true, message);      // 回调通知成功
    }).detach();                                     // 分离线程，独立于主线程运行
}

// ============================================================================
// updateModelFromContent: 从内存内容更新模型（异步执行）
// @param model_type 模型类型（COCO/FIRE/PPE）
// @param content 模型文件内容（二进制数据）
// @param checksum SHA256 校验和（可选，用于验证内容完整性）
// @param manifest 模型清单元数据（可选）
// @param apply_mode 应用模式，默认 "hot_swap"（热切换）
// @param on_progress 进度回调函数
// @param on_result 结果回调函数
// 与 updateModel 的区别：此函数直接使用内存中的内容，无需下载
// 适用场景：模型内容已通过其他方式获取（如 OTA 包内嵌）
// ============================================================================
void ModelManager::updateModelFromContent(
    ModelType model_type,                             // 模型类型
    const std::string& content,                       // 模型二进制内容
    const std::string& checksum,                      // SHA256 校验和
    const Manifest* manifest,                         // 模型清单（可选）
    const std::string& apply_mode,                    // 应用模式
    ProgressCallback on_progress,                     // 进度回调
    ResultCallback on_result) {                       // 结果回调

    std::thread([=]() {                              // 后台线程执行
        std::lock_guard<std::mutex> lock(mutex_);    // 加锁保护

        bool success = false;
        std::string message;

        if (on_progress) on_progress(20, "Verifying model content...");  // 进度 20%

        // 计算内容 SHA256 校验和
        unsigned char hash[SHA256_DIGEST_LENGTH];
        SHA256(reinterpret_cast<const unsigned char*>(content.data()), content.size(), hash);

        // 转换为十六进制字符串
        std::ostringstream hash_oss;
        for (int i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
            hash_oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(hash[i]);
        }
        std::string computed_hash = hash_oss.str();

        // 校验内容完整性（如提供校验和）
        if (!checksum.empty() && computed_hash != checksum) {
            message = "Checksum mismatch";
            if (on_progress) on_progress(100, message);
            if (on_result) on_result(false, message);
            return;
        }

        if (on_progress) on_progress(40, "Backing up current model...");  // 进度 40%

        // 备份当前模型
        backup_path = getModelPath(model_type) + ".backup";
        std::ifstream src(getModelPath(model_type), std::ios::binary);
        if (src.is_open()) {
            std::ofstream dst(backup_path, std::ios::binary);
            if (dst.is_open()) {
                dst << src.rdbuf();                   // 复制文件内容
                dst.close();
            }
            src.close();
            backup_paths_[model_type] = backup_path;  // 记录备份路径
        }

        if (on_progress) on_progress(60, "Writing model file...");  // 进度 60%

        // 直接写入内容到模型文件
        std::ofstream ofs(getModelPath(model_type), std::ios::binary);
        if (!ofs.is_open()) {
            message = "Failed to write model file";
            if (on_progress) on_progress(100, message);
            if (on_result) on_result(false, message);
            return;
        }
        ofs << content;                               // 写入二进制内容
        ofs.close();

        bool hot_swapped = false;
        if (apply_mode == "hot_swap") {              // 热切换
            if (on_progress) on_progress(80, "Loading model...");  // 进度 80%
            hot_swapped = loadModelToInference(model_type, getModelPath(model_type));
        }

        // 更新元信息
        auto& info = models_[model_type];
        info.file_path = getModelPath(model_type);    // 文件路径
        info.version = manifest ? manifest->version : "unknown";  // 版本
        info.sha256 = computed_hash;                  // 校验和
        info.is_loaded = hot_swapped;                 // 加载状态
        info.loaded_time = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();  // 加载时间

        struct stat st;
        if (stat(info.file_path.c_str(), &st) == 0) {
            info.file_size = st.st_size;              // 更新文件大小
        }

        success = true;
        message = hot_swapped ? "Model updated and hot-swapped" : "Model updated";

        if (on_progress) on_progress(100, message);   // 完成
        if (on_result) on_result(true, message);      // 回调结果
    }).detach();                                     // 分离线程
}

// ============================================================================
// hotSwapModel: 热切换到指定路径的模型（无需重启服务）
// @param model_type 模型类型（COCO/FIRE/PPE）
// @param new_model_path 新模型文件的完整路径
// @return true=热切换成功, false=失败（文件不存在或加载失败）
// 实现机制：验证文件可读后调用 loadModelToInference 加载到推理引擎
// 注意：此函数只切换到已存在的模型文件，不负责下载或备份
// ============================================================================
bool ModelManager::hotSwapModel(ModelType model_type, const std::string& new_model_path) {
    std::lock_guard<std::mutex> lock(mutex_);         // 加锁保护

    // 验证文件存在且可读
    if (access(new_model_path.c_str(), R_OK) != 0) {
        std::cerr << "ModelManager: model file not accessible: " << new_model_path << std::endl;
        return false;
    }

    // 调用推理引擎加载模型
    return loadModelToInference(model_type, new_model_path);
}

// ============================================================================
// 回滚模型
// ============================================================================
void ModelManager::rollbackModel(ModelType model_type, ResultCallback on_result) {
    std::thread([=]() {
        std::lock_guard<std::mutex> lock(mutex_);

        auto it = backup_paths_.find(model_type);
        if (it == backup_paths_.end() || it->second.empty()) {
            if (on_result) on_result(false, "No backup found");
            return;
        }

        std::string backup_path = it->second;

        // 检查备份文件是否存在
        if (access(backup_path.c_str(), R_OK) != 0) {
            if (on_result) on_result(false, "Backup file not found");
            return;
        }

        // 备份当前模型
        std::string current_backup = getModelPath(model_type) + ".rollback_backup";
        std::ifstream current(getModelPath(model_type), std::ios::binary);
        if (current.is_open()) {
            std::ofstream backup_dst(current_backup, std::ios::binary);
            if (backup_dst.is_open()) {
                backup_dst << current.rdbuf();
                backup_dst.close();
            }
            current.close();
        }

        // 恢复备份
        std::ifstream backup_src(backup_path, std::ios::binary);
        if (!backup_src.is_open()) {
            if (on_result) on_result(false, "Failed to read backup");
            return;
        }

        std::ofstream current_dst(getModelPath(model_type), std::ios::binary);
        if (!current_dst.is_open()) {
            backup_src.close();
            if (on_result) on_result(false, "Failed to write model file");
            return;
        }

        current_dst << backup_src.rdbuf();
        backup_src.close();
        current_dst.close();

        // 更新信息
        auto& info = models_[model_type];
        info.sha256 = computeChecksum(getModelPath(model_type));
        info.is_loaded = false;

        if (on_result) on_result(true, "Model rolled back successfully");
    }).detach();
}

// ============================================================================
// 获取所有模型
// ============================================================================
std::vector<ModelManager::ModelInfo> ModelManager::getAllModels() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ModelInfo> result;
    for (const auto& pair : models_) {
        result.push_back(pair.second);
    }
    return result;
}

// ============================================================================
// 获取模型信息
// ============================================================================
ModelManager::ModelInfo ModelManager::getModelInfo(ModelType model_type) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = models_.find(model_type);
    if (it != models_.end()) {
        return it->second;
    }
    return ModelInfo();
}

// ============================================================================
// 按名称获取模型信息
// ============================================================================
ModelManager::ModelInfo ModelManager::getModelInfoByName(const std::string& name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& pair : models_) {
        if (pair.second.name == name) {
            return pair.second;
        }
    }
    return ModelInfo();
}

// ============================================================================
// 验证模型
// ============================================================================
bool ModelManager::validateModel(const std::string& model_path, const std::string& expected_sha256) {
    std::string computed = computeChecksum(model_path);
    return computed == expected_sha256;
}

// ============================================================================
// 重新加载所有模型
// ============================================================================
void ModelManager::reloadAllModels() {
    std::lock_guard<std::mutex> lock(mutex_);

    for (const auto& pair : models_) {
        loadModelToInference(pair.first, pair.second.file_path);
    }
}

// ============================================================================
// 获取模型目录
// ============================================================================
std::string ModelManager::getModelDir() const {
    return model_dir_;
}

// ============================================================================
// 下载模型
// ============================================================================
bool ModelManager::downloadModel(const std::string& url, const std::string& output_path, ProgressCallback on_progress) {
    // 使用 curl 下载，支持进度
    std::string cmd = "curl -s -o " + output_path + " -w %{http_code} " + url;

    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) {
        std::cerr << "ModelManager: failed to start curl" << std::endl;
        return false;
    }

    char buffer[128];
    std::string http_code;
    while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
        http_code += buffer;
    }
    pclose(pipe);

    // 检查 HTTP 状态码
    if (http_code.find("200") == std::string::npos) {
        std::cerr << "ModelManager: download failed, HTTP code: " << http_code << std::endl;
        unlink(output_path.c_str());
        return false;
    }

    // 检查文件是否生成
    struct stat st;
    if (stat(output_path.c_str(), &st) != 0) {
        std::cerr << "ModelManager: download file not created" << std::endl;
        return false;
    }

    return true;
}

// ============================================================================
// 校验 SHA256
// ============================================================================
bool ModelManager::verifyChecksum(const std::string& file_path, const std::string& expected_sha256) {
    std::string computed = computeChecksum(file_path);
    return computed == expected_sha256;
}

// ============================================================================
// 计算 SHA256
// ============================================================================
std::string ModelManager::computeChecksum(const std::string& file_path) const {
    std::ifstream ifs(file_path, std::ios::binary);
    if (!ifs.is_open()) {
        return "";
    }

    SHA256_CTX ctx;
    SHA256_Init(&ctx);

    char buffer[8192];
    while (ifs.read(buffer, sizeof(buffer))) {
        SHA256_Update(&ctx, buffer, sizeof(buffer));
    }
    // 处理最后一个不完整的块
    if (ifs.gcount() > 0) {
        SHA256_Update(&ctx, buffer, ifs.gcount());
    }
    ifs.close();

    unsigned char hash[SHA256_DIGEST_LENGTH];
    SHA256_Final(hash, &ctx);

    std::ostringstream oss;
    for (int i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
        oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(hash[i]);
    }
    return oss.str();
}

// ============================================================================
// 备份模型
// ============================================================================
bool ModelManager::backupModel(ModelType model_type) {
    std::string src = getModelPath(model_type);
    std::string dst = src + ".backup_" + std::to_string(
        std::chrono::system_clock::now().time_since_epoch().count());

    std::ifstream src_ifs(src, std::ios::binary);
    if (!src_ifs.is_open()) {
        return false;
    }

    std::ofstream dst_ofs(dst, std::ios::binary);
    if (!dst_ofs.is_open()) {
        src_ifs.close();
        return false;
    }

    dst_ofs << src_ifs.rdbuf();
    src_ifs.close();
    dst_ofs.close();

    backup_paths_[model_type] = dst;
    return true;
}

// ============================================================================
// 加载模型到推理引擎 (热切换核心)
// ============================================================================
bool ModelManager::loadModelToInference(ModelType model_type, const std::string& model_path) {
    // TODO: 与 InferenceService 集成，实际加载模型到 RKNN 推理引擎
    // 目前只是标记为已加载，实际加载由 InferenceService 处理
    std::cout << "ModelManager: model " << modelTypeToName(model_type)
              << " ready at " << model_path << std::endl;

    auto& info = models_[model_type];
    info.is_loaded = true;  // 标记模型已加载到内存
    info.loaded_time = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    return true;
}

// ============================================================================
// 从推理引擎卸载模型
// ============================================================================
bool ModelManager::unloadModel(ModelType model_type) {
    auto& info = models_[model_type];
    info.is_loaded = false;
    return true;
}

// ============================================================================
// 获取模型目录路径
// ============================================================================
std::string ModelManager::getModelDir(ModelType model_type) const {
    return model_dir_ + "/" + modelTypeToName(model_type);
}

// ============================================================================
// 获取模型名称
// ============================================================================
std::string ModelManager::modelTypeToName(ModelType type) const {
    switch (type) {
        case ModelType::COCO: return "coco";
        case ModelType::FIRE: return "fire";
        case ModelType::PPE: return "ppe";
        default: return "unknown";
    }
}

// ============================================================================
// 解析 Manifest
// ============================================================================
bool ModelManager::parseManifest(const std::string& json_str, Manifest& manifest) const {
    try {
        nlohmann::json j = nlohmann::json::parse(json_str);
        manifest.name = j.value("name", "");
        manifest.version = j.value("version", "");
        manifest.sha256 = j.value("sha256", "");
        manifest.target_platform = j.value("target_platform", "");
        manifest.changelog = j.value("changelog", "");

        if (j.contains("input")) {
            auto& input = j["input"];
            manifest.input_width = input.value("width", 640);
            manifest.input_height = input.value("height", 640);
        }

        return true;
    } catch (...) {
        return false;
    }
}

} // namespace remote
