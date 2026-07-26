#include "remote/model_manager.h"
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
// 构造函数
// ============================================================================
ModelManager::ModelManager(const std::string& model_dir, pipeline::InferenceService* inference)
    : model_dir_(model_dir)
    , inference_(inference) {
}

// ============================================================================
// 析构函数
// ============================================================================
ModelManager::~ModelManager() = default;

// ============================================================================
// 初始化
// ============================================================================
bool ModelManager::initialize() {
    std::lock_guard<std::mutex> lock(mutex_);

    // 创建模型目录
    if (mkdir(model_dir_.c_str(), 0755) != 0 && errno != EEXIST) {
        std::cerr << "ModelManager: failed to create model dir: " << model_dir_ << std::endl;
        return false;
    }

    // 初始化各模型信息
    models_[ModelType::COCO] = createModelInfo(ModelType::COCO);
    models_[ModelType::FIRE] = createModelInfo(ModelType::FIRE);
    models_[ModelType::PPE] = createModelInfo(ModelType::PPE);

    std::cout << "ModelManager: initialized" << std::endl;
    return true;
}

// ============================================================================
// 创建模型信息
// ============================================================================
ModelManager::ModelInfo ModelManager::createModelInfo(ModelType type) const {
    ModelInfo info;
    info.type = type;
    info.name = modelTypeToName(type);
    info.display_name = getDisplayName(type);
    info.file_path = getModelPath(type);
    info.is_loaded = false;

    // 读取文件信息
    struct stat st;
    if (stat(info.file_path.c_str(), &st) == 0) {
        info.file_size = st.st_size;
        info.sha256 = computeChecksum(info.file_path);
    }

    // 查找标签文件
    info.labels_file = model_dir_ + "/" + info.name + "_labels.txt";

    return info;
}

// ============================================================================
// 获取显示名称
// ============================================================================
std::string ModelManager::getDisplayName(ModelType type) const {
    switch (type) {
        case ModelType::COCO: return "COCO Detection";
        case ModelType::FIRE: return "Fire/Smoke Detection";
        case ModelType::PPE: return "PPE Detection";
        default: return "Unknown";
    }
}

// ============================================================================
// 获取模型路径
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
// 更新模型
// ============================================================================
void ModelManager::updateModel(
    ModelType model_type,
    const std::string& url,
    const std::string& checksum,
    const Manifest* manifest,
    const std::string& apply_mode,
    ProgressCallback on_progress,
    ResultCallback on_result) {

    std::thread([=]() {
        bool success = false;
        ErrorCode error_code = ErrorCode::SUCCESS;
        std::string message;
        std::string backup_path;
        bool hot_swapped = false;

        std::lock_guard<std::mutex> lock(mutex_);

        if (on_progress) on_progress(10, "Downloading model...");

        // 生成临时文件路径
        std::string model_name = modelTypeToName(model_type);
        std::string temp_path = Paths::kStagingDir + "/" + model_name + "_new.rknn";

        // 确保 staging 目录存在
        mkdir(Paths::kStagingDir, 0755);

        // 下载模型
        if (!downloadModel(url, temp_path, on_progress)) {
            error_code = ErrorCode::DOWNLOAD_FAILED;
            message = "Failed to download model";
            if (on_progress) on_progress(100, message);
            if (on_result) on_result(false, message);
            return;
        }

        if (on_progress) on_progress(50, "Verifying model...");

        // 校验 SHA256
        if (!checksum.empty()) {
            if (!verifyChecksum(temp_path, checksum)) {
                unlink(temp_path.c_str());
                error_code = ErrorCode::CHECKSUM_MISMATCH;
                message = "Checksum mismatch";
                if (on_progress) on_progress(100, message);
                if (on_result) on_result(false, message);
                return;
            }
        }

        if (on_progress) on_progress(60, "Backing up current model...");

        // 备份当前模型
        backup_path = getModelPath(model_type) + ".backup";
        std::ifstream src(getModelPath(model_type), std::ios::binary);
        if (src.is_open()) {
            std::ofstream dst(backup_path, std::ios::binary);
            if (dst.is_open()) {
                dst << src.rdbuf();
                dst.close();
            }
            src.close();
            backup_paths_[model_type] = backup_path;
        }

        if (on_progress) on_progress(70, "Installing model...");

        // 替换模型文件
        if (rename(temp_path.c_str(), getModelPath(model_type).c_str()) != 0) {
            // 移动失败，尝试复制
            std::ifstream src(temp_path, std::ios::binary);
            if (src.is_open()) {
                std::ofstream dst(getModelPath(model_type), std::ios::binary);
                if (dst.is_open()) {
                    dst << src.rdbuf();
                    dst.close();
                }
                src.close();
                unlink(temp_path.c_str());
            } else {
                error_code = ErrorCode::INTERNAL_ERROR;
                message = "Failed to install model";
                if (on_progress) on_progress(100, message);
                if (on_result) on_result(false, message);
                return;
            }
        }

        if (on_progress) on_progress(80, "Loading model to inference engine...");

        // 根据 apply_mode 决定如何生效
        if (apply_mode == "hot_swap") {
            // 热切换：重新加载模型到推理引擎
            if (loadModelToInference(model_type, getModelPath(model_type))) {
                hot_swapped = true;
            }
        }

        // 更新内存中的模型信息
        auto& info = models_[model_type];
        info.file_path = getModelPath(model_type);
        info.version = manifest ? manifest->version : "unknown";
        info.sha256 = checksum;
        info.is_loaded = hot_swapped;
        info.loaded_time = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();

        struct stat st;
        if (stat(info.file_path.c_str(), &st) == 0) {
            info.file_size = st.st_size;
        }

        success = true;
        message = hot_swapped ? "Model updated and hot-swapped successfully" : "Model updated, restart required to apply";

        if (on_progress) on_progress(100, message);
        if (on_result) on_result(true, message);
    }).detach();
}

// ============================================================================
// 从内容更新模型
// ============================================================================
void ModelManager::updateModelFromContent(
    ModelType model_type,
    const std::string& content,
    const std::string& checksum,
    const Manifest* manifest,
    const std::string& apply_mode,
    ProgressCallback on_progress,
    ResultCallback on_result) {

    std::thread([=]() {
        std::lock_guard<std::mutex> lock(mutex_);

        bool success = false;
        std::string message;

        if (on_progress) on_progress(20, "Verifying model content...");

        // 计算内容校验和
        unsigned char hash[SHA256_DIGEST_LENGTH];
        SHA256(reinterpret_cast<const unsigned char*>(content.data()), content.size(), hash);

        std::ostringstream hash_oss;
        for (int i = 0; i < SHA256_DIGEST_LENGTH; ++i) {
            hash_oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(hash[i]);
        }
        std::string computed_hash = hash_oss.str();

        if (!checksum.empty() && computed_hash != checksum) {
            message = "Checksum mismatch";
            if (on_progress) on_progress(100, message);
            if (on_result) on_result(false, message);
            return;
        }

        if (on_progress) on_progress(40, "Backing up current model...");

        // 备份
        backup_path = getModelPath(model_type) + ".backup";
        std::ifstream src(getModelPath(model_type), std::ios::binary);
        if (src.is_open()) {
            std::ofstream dst(backup_path, std::ios::binary);
            if (dst.is_open()) {
                dst << src.rdbuf();
                dst.close();
            }
            src.close();
            backup_paths_[model_type] = backup_path;
        }

        if (on_progress) on_progress(60, "Writing model file...");

        // 写入文件
        std::ofstream ofs(getModelPath(model_type), std::ios::binary);
        if (!ofs.is_open()) {
            message = "Failed to write model file";
            if (on_progress) on_progress(100, message);
            if (on_result) on_result(false, message);
            return;
        }
        ofs << content;
        ofs.close();

        bool hot_swapped = false;
        if (apply_mode == "hot_swap") {
            if (on_progress) on_progress(80, "Loading model...");
            hot_swapped = loadModelToInference(model_type, getModelPath(model_type));
        }

        // 更新信息
        auto& info = models_[model_type];
        info.file_path = getModelPath(model_type);
        info.version = manifest ? manifest->version : "unknown";
        info.sha256 = computed_hash;
        info.is_loaded = hot_swapped;
        info.loaded_time = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();

        struct stat st;
        if (stat(info.file_path.c_str(), &st) == 0) {
            info.file_size = st.st_size;
        }

        success = true;
        message = hot_swapped ? "Model updated and hot-swapped" : "Model updated";

        if (on_progress) on_progress(100, message);
        if (on_result) on_result(true, message);
    }).detach();
}

// ============================================================================
// 热切换模型
// ============================================================================
bool ModelManager::hotSwapModel(ModelType model_type, const std::string& new_model_path) {
    std::lock_guard<std::mutex> lock(mutex_);

    // 验证文件存在
    if (access(new_model_path.c_str(), R_OK) != 0) {
        std::cerr << "ModelManager: model file not accessible: " << new_model_path << std::endl;
        return false;
    }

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
// 加载模型到推理引擎
// ============================================================================
bool ModelManager::loadModelToInference(ModelType model_type, const std::string& model_path) {
    // TODO: 与 InferenceService 集成
    // 目前只是标记为已加载，实际加载由 InferenceService 处理
    std::cout << "ModelManager: model " << modelTypeToName(model_type)
              << " ready at " << model_path << std::endl;

    auto& info = models_[model_type];
    info.is_loaded = true;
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
