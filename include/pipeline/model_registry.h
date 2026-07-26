#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pipeline {

struct ModelRegistryEntry;
struct ModelHandleState;

class ModelHandle {
public:
    ModelHandle() = default;
    explicit operator bool() const { return static_cast<bool>(state_); }
    std::uint32_t generation() const;
    std::string modelId() const;
    std::shared_ptr<const ModelRegistryEntry> entry() const;

    friend bool operator==(const ModelHandle& lhs, const ModelHandle& rhs) {
        return lhs.state_ == rhs.state_;
    }

    friend bool operator!=(const ModelHandle& lhs, const ModelHandle& rhs) {
        return !(lhs == rhs);
    }

private:
    explicit ModelHandle(std::shared_ptr<ModelHandleState> state)
        : state_(std::move(state)) {}

    std::shared_ptr<ModelHandleState> state_;
    friend class ModelRegistry;
};

enum class ModelContextState : std::uint8_t {
    Registered = 0,
    Loading,
    Ready,
    Failed,
    Retired,
};

struct TensorDescriptor {
    std::uint32_t index = 0;
    std::string name;
    std::vector<std::uint32_t> dimensions;
    std::uint32_t element_count = 0;
    std::uint32_t size_bytes = 0;
    std::uint32_t size_with_stride = 0;
    std::uint32_t width_stride = 0;
    std::uint32_t height_stride = 0;
    std::int32_t format = 0;
    std::int32_t data_type = 0;
    std::int32_t quantization_type = 0;
    std::int32_t fractional_length = 0;
    std::int32_t zero_point = 0;
    float scale = 0.0F;
    bool pass_through = false;
};

struct ModelRegistration {
    std::string model_id;
    std::string version;
    std::string path;
    std::string label_path;
    std::string sha256;
    int class_count = 0;
    float confidence_threshold = 0.0F;
    float nms_threshold = 0.0F;
};

struct ModelRegistryEntry {
    std::uint64_t registration_order = 0;
    std::uint32_t generation = 0;
    ModelRegistration registration;
    std::string sha256;
    ModelContextState context_state = ModelContextState::Registered;
    std::vector<TensorDescriptor> inputs;
    std::vector<TensorDescriptor> outputs;
    std::string last_error;
};

class ModelRegistry {
public:
    using EntryPtr = std::shared_ptr<const ModelRegistryEntry>;

    static bool validateSha256(
        const std::string& file_path,
        const std::string& expected_sha256,
        std::string* error = nullptr);

    static std::string computeSha256(
        const std::string& file_path,
        std::string* error = nullptr);

    std::optional<ModelHandle> registerModel(
        const ModelRegistration& registration, std::string* error = nullptr);

    std::optional<ModelHandle> beginReplacement(
        ModelHandle handle,
        const ModelRegistration& registration,
        std::string* error = nullptr);

    bool updateContext(
        ModelHandle handle,
        std::uint32_t expected_generation,
        ModelContextState state,
        std::vector<TensorDescriptor> inputs,
        std::vector<TensorDescriptor> outputs,
        std::string last_error = {});

    std::optional<ModelHandle> find(std::string_view model_id) const;
    EntryPtr get(ModelHandle handle) const;
    std::vector<EntryPtr> snapshot() const;
    std::size_t size() const;
    void clear();

private:
    static bool validateRegistration(
        const ModelRegistration& registration, std::string* error);
    static void setError(std::string* error, const char* message);

    mutable std::shared_mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<ModelHandleState>>
        entries_by_id_;
    // clear() 仅清活动 entry；历史 generation 必须保留，避免旧 Handle
    // 与同 model_id 的新注册产生身份碰撞。
    std::unordered_map<std::string, std::uint32_t> last_generation_by_id_;
    std::uint64_t next_registration_order_ = 1;
};

const char* modelContextStateName(ModelContextState state);

}  // namespace pipeline
