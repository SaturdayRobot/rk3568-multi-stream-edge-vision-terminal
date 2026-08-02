/**
 * @file model_registry.cpp
 * @brief 模型注册中心实现
 *
 * 负责管理 RKNN 模型的注册、版本控制、上下文状态追踪：
 * - 模型注册：跟踪已注册模型的元数据
 * - 代次管理：支持模型热切换，每代有唯一 generation
 * - 状态机：Registered → Loading → Ready → Retired
 * - SHA256 校验：可选的文件完整性验证
 */

#include "inference/model/model_registry.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iomanip>
#include <limits>
#include <mutex>
#include <sstream>
#include <utility>

namespace pipeline {

// 模型句柄内部状态结构体
struct ModelHandleState {
    mutable std::shared_mutex mutex;  // 读写锁，支持多读单写
    std::shared_ptr<const ModelRegistryEntry> entry;  // 模型条目指针
};

namespace {

/**
 * @brief SHA256 哈希计算器
 *
 * 内嵌实现，避免引入外部依赖。用于模型文件的完整性校验。
 */
class Sha256 {
public:
    Sha256() { reset(); }

    // 重置哈希状态，初始化 SHA-256 常量
    void reset() {
        state_[0] = 0x6a09e667;
        state_[1] = 0xbb67ae85;
        state_[2] = 0x3c6ef372;
        state_[3] = 0xa54ff53a;
        state_[4] = 0x510e527f;
        state_[5] = 0x9b05688c;
        state_[6] = 0x1f83d9ab;
        state_[7] = 0x5be0cd19;
        count_ = 0;
        buffer_len_ = 0;
    }

    // 更新哈希：累积输入数据，64字节块处理
    void update(const uint8_t* data, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            buffer_[buffer_len_++] = data[i];
            if (buffer_len_ == 64) {
                transform(buffer_);
                count_ += 512;
                buffer_len_ = 0;
            }
        }
    }

    // 完成哈希计算，返回十六进制字符串（64字符）
    std::string finalHex() {
        uint64_t total_bits = count_ + buffer_len_ * 8;
        buffer_[buffer_len_++] = 0x80;
        if (buffer_len_ > 56) {
            while (buffer_len_ < 64) buffer_[buffer_len_++] = 0x00;
            transform(buffer_);
            buffer_len_ = 0;
        }
        while (buffer_len_ < 56) buffer_[buffer_len_++] = 0x00;
        for (int i = 7; i >= 0; --i) {
            buffer_[56 + (7 - i)] = static_cast<uint8_t>((total_bits >> (i * 8)) & 0xff);
        }
        transform(buffer_);

        std::ostringstream oss;
        for (int i = 0; i < 8; ++i) {
            oss << std::hex << std::setfill('0') << std::setw(8) << state_[i];
        }
        return oss.str();
    }

private:
    // SHA-256 右旋转操作
    static uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

    // SHA-256 单块压缩：处理 64 字节输入块，更新内部状态
    void transform(const uint8_t block[64]) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   (static_cast<uint32_t>(block[i * 4 + 3]));
        }
        // SHA-256 消息调度：W[i] = σ1(W[i-2]) + W[i-7] + σ0(W[i-15]) + W[i-16]
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        static const uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3
        };

        uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
        uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];

        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = h + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t temp2 = S0 + maj;

            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        state_[0] += a; state_[1] += b; state_[2] += c; state_[3] += d;
        state_[4] += e; state_[5] += f; state_[6] += g; state_[7] += h;
    }

    uint32_t state_[8];    // SHA-256 内部状态寄存器 (a~h)
    uint64_t count_;        // 已处理的比特数
    uint8_t buffer_[64];   // 输入缓冲区
    size_t buffer_len_;     // 缓冲区当前数据长度
};

/**
 * @brief 校验阈值是否在 [0, 1] 范围内
 */
bool validThreshold(float value) {
    return value >= 0.0F && value <= 1.0F;
}

/**
 * @brief 校验模型上下文状态转换是否合法
 *
 * 合法状态转换：
 * - Registered → Loading/Failed/Retired
 * - Loading → Ready/Failed/Retired
 * - Ready → Retired
 * - Failed → Retired
 * - Retired 是终态，不可转换
 */
bool validStateTransition(ModelContextState from, ModelContextState to) {
    switch (from) {
        case ModelContextState::Registered:
            return to == ModelContextState::Loading ||
                   to == ModelContextState::Failed ||
                   to == ModelContextState::Retired;
        case ModelContextState::Loading:
            return to == ModelContextState::Ready ||
                   to == ModelContextState::Failed ||
                   to == ModelContextState::Retired;
        case ModelContextState::Ready:
            return to == ModelContextState::Retired;
        case ModelContextState::Failed:
            return to == ModelContextState::Retired;
        case ModelContextState::Retired:
            return false;
    }
    return false;
}

}  // namespace

/**
 * @brief 获取模型代次
 *
 * 通过快照安全读取 generation，避免锁竞争
 */
std::uint32_t ModelHandle::generation() const {
    const auto snapshot = entry();
    return snapshot ? snapshot->generation : 0;
}

std::string ModelHandle::modelId() const {
    const auto snapshot = entry();
    return snapshot ? snapshot->registration.model_id : std::string{};
}

std::shared_ptr<const ModelRegistryEntry> ModelHandle::entry() const {
    if (!state_) return {};
    std::shared_lock<std::shared_mutex> lock(state_->mutex);
    return state_->entry;
}

/**
 * @brief 设置错误消息
 * @param error 错误输出指针
 * @param message 错误消息
 */
void ModelRegistry::setError(std::string* error, const char* message) {
    if (error) *error = message;
}

/**
 * @brief 校验文件 SHA256 哈希值
 * @param file_path 文件路径
 * @param expected_sha256 期望的 SHA256 哈希值
 * @param error 错误输出指针
 * @return 是否校验通过
 *
 * 空 expected_sha256 表示跳过校验
 */
bool ModelRegistry::validateSha256(
    const std::string& file_path,
    const std::string& expected_sha256,
    std::string* error) {
    if (expected_sha256.empty()) {
        return true;
    }
    if (expected_sha256.length() != 64) {
        setError(error, "expected sha256 must be 64 hex characters");
        return false;
    }
    for (char c : expected_sha256) {
        if (!std::isxdigit(static_cast<unsigned char>(c))) {
            setError(error, "expected sha256 contains non-hex characters");
            return false;
        }
    }
    std::string computed_err;
    const std::string computed = computeSha256(file_path, &computed_err);
    if (computed.empty()) {
        setError(error, computed_err.empty() ? "failed to compute sha256" : computed_err.c_str());
        return false;
    }
    if (computed.length() != expected_sha256.length()) {
        setError(error, "sha256 checksum mismatch");
        return false;
    }
    for (size_t i = 0; i < 64; ++i) {
        if (std::tolower(static_cast<unsigned char>(computed[i])) !=
            std::tolower(static_cast<unsigned char>(expected_sha256[i]))) {
            setError(error, "sha256 checksum mismatch");
            return false;
        }
    }
    return true;
}

/**
 * @brief 计算文件 SHA256 哈希值
 * @param file_path 文件路径
 * @param error 错误输出指针
 * @return SHA256 哈希值，失败返回空
 *
 * 使用 8KB 分块读取，避免大文件内存问题
 */
std::string ModelRegistry::computeSha256(
    const std::string& file_path,
    std::string* error) {
    std::ifstream ifs(file_path, std::ios::binary);
    if (!ifs.is_open()) {
        setError(error, "cannot open file to compute sha256");
        return {};
    }
    Sha256 hasher;
    char buffer[8192];
    while (ifs.good()) {
        ifs.read(buffer, sizeof(buffer));
        const auto bytes_read = ifs.gcount();
        if (bytes_read > 0) {
            hasher.update(reinterpret_cast<const uint8_t*>(buffer), static_cast<size_t>(bytes_read));
        }
    }
    return hasher.finalHex();
}

/**
 * @brief 校验模型注册参数合法性
 * @param registration 模型注册信息
 * @param error 错误输出指针
 * @return 是否合法
 *
 * 校验项：
 * - model_id/version/path 非空
 * - class_count > 0
 * - 置信度阈值和 NMS 阈值在 [0, 1] 范围
 * - SHA256 校验（如果提供）
 */
bool ModelRegistry::validateRegistration(
    const ModelRegistration& registration, std::string* error) {
    if (registration.model_id.empty()) {
        setError(error, "model_id is empty");
        return false;
    }
    if (registration.version.empty()) {
        setError(error, "version is empty");
        return false;
    }
    if (registration.path.empty()) {
        setError(error, "model path is empty");
        return false;
    }
    if (registration.class_count <= 0) {
        setError(error, "class_count must be positive");
        return false;
    }
    if (!validThreshold(registration.confidence_threshold)) {
        setError(error, "confidence_threshold must be in [0, 1]");
        return false;
    }
    if (!validThreshold(registration.nms_threshold)) {
        setError(error, "nms_threshold must be in [0, 1]");
        return false;
    }
    if (!registration.sha256.empty()) {
        if (!validateSha256(registration.path, registration.sha256, error)) {
            return false;
        }
    }
    return true;
}

/**
 * @brief 注册新模型
 * @param registration 模型注册信息
 * @param error 错误输出指针
 * @return 模型句柄，失败返回空
 *
 * 流程：
 * 1. 校验注册参数
 * 2. 检查 model_id 唯一性
 * 3. 分配 generation（首次注册为 1，后续 +1）
 * 4. 创建条目并加入注册表
 */
std::optional<ModelHandle> ModelRegistry::registerModel(
    const ModelRegistration& registration, std::string* error) {
    if (!validateRegistration(registration, error)) return std::nullopt;

    std::unique_lock<std::shared_mutex> lock(mutex_);
    if (entries_by_id_.find(registration.model_id) != entries_by_id_.end()) {
        setError(error, "model_id already exists");
        return std::nullopt;
    }
    if (next_registration_order_ == 0 ||
        next_registration_order_ == std::numeric_limits<std::uint64_t>::max()) {
        setError(error, "model registration order exhausted");
        return std::nullopt;
    }
    const auto generation_found =
        last_generation_by_id_.find(registration.model_id);
    if (generation_found != last_generation_by_id_.end() &&
        generation_found->second ==
            std::numeric_limits<std::uint32_t>::max()) {
        setError(error, "model generation space exhausted");
        return std::nullopt;
    }
    const std::uint32_t generation =
        generation_found == last_generation_by_id_.end()
            ? 1
            : generation_found->second + 1;

    auto entry = std::make_shared<ModelRegistryEntry>();
    entry->registration_order = next_registration_order_++;
    entry->generation = generation;
    entry->registration = registration;
    entry->sha256 = registration.sha256;
    entry->context_state = ModelContextState::Registered;

    auto state = std::make_shared<ModelHandleState>();
    state->entry = std::move(entry);
    entries_by_id_.emplace(
        state->entry->registration.model_id, state);
    last_generation_by_id_[state->entry->registration.model_id] = generation;
    return ModelHandle(std::move(state));
}

/**
 * @brief 开始模型替换（热切换准备）
 * @param handle 当前模型句柄
 * @param registration 新模型注册信息
 * @param error 错误输出指针
 * @return 新模型句柄
 *
 * 流程：
 * 1. 注册新模型（同 id 但新 generation）
 * 2. 当前模型状态变为 Retired
 * 3. 新模型状态为 Registered
 * 4. 需调用 finishReplacement 完成切换
 */
std::optional<ModelHandle> ModelRegistry::beginReplacement(
    ModelHandle handle,
    const ModelRegistration& registration,
    std::string* error) {
    if (!validateRegistration(registration, error)) return std::nullopt;
    if (!handle) {
        setError(error, "model handle is invalid");
        return std::nullopt;
    }

    std::unique_lock<std::shared_mutex> lock(mutex_);
    const auto current_snapshot = handle.entry();
    if (!current_snapshot) {
        setError(error, "model handle has no entry");
        return std::nullopt;
    }
    const auto found =
        entries_by_id_.find(current_snapshot->registration.model_id);
    if (found == entries_by_id_.end() || found->second != handle.state_) {
        setError(error, "model handle was not found");
        return std::nullopt;
    }

    const auto& current = current_snapshot;
    if (registration.model_id != current->registration.model_id) {
        setError(error, "replacement model_id does not match handle");
        return std::nullopt;
    }
    if (current->generation == std::numeric_limits<std::uint32_t>::max()) {
        setError(error, "model generation space exhausted");
        return std::nullopt;
    }

    auto replacement = std::make_shared<ModelRegistryEntry>();
    replacement->registration_order = current->registration_order;
    replacement->generation = current->generation + 1;
    replacement->registration = registration;
    replacement->sha256 = registration.sha256;
    replacement->context_state = ModelContextState::Loading;
    auto replacement_state = std::make_shared<ModelHandleState>();
    replacement_state->entry = std::move(replacement);
    found->second = replacement_state;
    last_generation_by_id_[registration.model_id] =
        replacement_state->entry->generation;
    return ModelHandle(std::move(replacement_state));
}

/**
 * @brief 更新模型上下文状态
 * @param handle 模型句柄
 * @param expected_generation 期望的 generation（防止竞态）
 * @param state 新状态
 * @param inputs 输入张量描述符
 * @param outputs 输出张量描述符
 * @param last_error 最近错误信息
 * @return 是否更新成功
 *
 * 状态转换前检查：
 * - generation 必须匹配
 * - 状态转换必须合法
 * - Ready 状态必须提供完整的输入输出
 */
bool ModelRegistry::updateContext(
    ModelHandle handle,
    std::uint32_t expected_generation,
    ModelContextState state,
    std::vector<TensorDescriptor> inputs,
    std::vector<TensorDescriptor> outputs,
    std::string last_error) {
    if (!handle || expected_generation == 0) {
        return false;
    }
    if (state == ModelContextState::Ready &&
        (inputs.empty() || outputs.empty() || !last_error.empty())) {
        return false;
    }
    if (state == ModelContextState::Failed && last_error.empty()) return false;
    if (state == ModelContextState::Registered) return false;

    std::unique_lock<std::shared_mutex> lock(mutex_);
    const auto current_snapshot = handle.entry();
    if (!current_snapshot ||
        current_snapshot->generation != expected_generation ||
        !validStateTransition(current_snapshot->context_state, state)) {
        return false;
    }
    const auto found =
        entries_by_id_.find(current_snapshot->registration.model_id);
    if (found == entries_by_id_.end() || found->second != handle.state_) {
        return false;
    }

    auto updated = std::make_shared<ModelRegistryEntry>(*current_snapshot);
    updated->context_state = state;
    updated->inputs = std::move(inputs);
    updated->outputs = std::move(outputs);
    updated->last_error = std::move(last_error);
    {
        std::unique_lock<std::shared_mutex> state_lock(handle.state_->mutex);
        if (handle.state_->entry != current_snapshot) return false;
        handle.state_->entry = std::move(updated);
    }
    return true;
}

/**
 * @brief 查找模型句柄
 * @param model_id 模型 ID
 * @return 模型句柄，不存在返回空
 */
std::optional<ModelHandle> ModelRegistry::find(std::string_view model_id) const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    const auto found = entries_by_id_.find(std::string(model_id));
    if (found == entries_by_id_.end()) return std::nullopt;
    return ModelHandle(found->second);
}

/**
 * @brief 获取模型条目（获取句柄绑定的模型元数据）
 */
ModelRegistry::EntryPtr ModelRegistry::get(ModelHandle handle) const {
    return handle.entry();
}

/**
 * @brief 获取所有模型的快照（按注册顺序排序）
 * @return 模型条目列表
 */
std::vector<ModelRegistry::EntryPtr> ModelRegistry::snapshot() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    std::vector<EntryPtr> entries;
    entries.reserve(entries_by_id_.size());
    for (const auto& item : entries_by_id_) {
        const auto entry = ModelHandle(item.second).entry();
        if (entry) entries.push_back(entry);
    }
    std::sort(entries.begin(), entries.end(), [](const EntryPtr& lhs,
                                                  const EntryPtr& rhs) {
        return lhs->registration_order < rhs->registration_order;
    });
    return entries;
}

/**
 * @brief 获取已注册模型数量
 */
std::size_t ModelRegistry::size() const {
    std::shared_lock<std::shared_mutex> lock(mutex_);
    return entries_by_id_.size();
}

/**
 * @brief 清空所有已注册的模型
 */
void ModelRegistry::clear() {
    std::unique_lock<std::shared_mutex> lock(mutex_);
    entries_by_id_.clear();
}

const char* modelContextStateName(ModelContextState state) {
    switch (state) {
        case ModelContextState::Registered: return "registered";
        case ModelContextState::Loading: return "loading";
        case ModelContextState::Ready: return "ready";
        case ModelContextState::Failed: return "failed";
        case ModelContextState::Retired: return "retired";
    }
    return "unknown";
}

}  // namespace pipeline
