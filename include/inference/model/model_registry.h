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

struct ModelRegistryEntry;  // 前向声明：模型注册条目
struct ModelHandleState;     // 前向声明：模型句柄内部状态

/**
 * @brief 模型句柄
 *
 * 通过 shared_ptr 持有对模型条目的引用，支持复制和生命周期自动管理。
 * 提供 generation 追踪以检测模型热切换后的句柄失效。
 */
class ModelHandle {
public:
    ModelHandle() = default;  // 默认构造空句柄
    explicit operator bool() const { return static_cast<bool>(state_); }  // 检查句柄是否有效
    std::uint32_t generation() const;  // 获取模型代次
    std::string modelId() const;        // 获取模型ID
    std::shared_ptr<const ModelRegistryEntry> entry() const;  // 获取模型条目快照

    friend bool operator==(const ModelHandle& lhs, const ModelHandle& rhs) {  // 比较操作
        return lhs.state_ == rhs.state_;
    }

    friend bool operator!=(const ModelHandle& lhs, const ModelHandle& rhs) {
        return !(lhs == rhs);
    }

private:
    explicit ModelHandle(std::shared_ptr<ModelHandleState> state)  // 私有构造函数
        : state_(std::move(state)) {}

    std::shared_ptr<ModelHandleState> state_;  // 内部状态指针
    friend class ModelRegistry;  // 允许 ModelRegistry 创建句柄
};

/**
 * @brief 模型上下文状态枚举
 *
 * 状态转换规则：
 * Registered → Loading → Ready → Retired
 *                      ↘ Failed → Retired
 */
enum class ModelContextState : std::uint8_t {
    Registered = 0,  // 已注册，等待加载
    Loading,         // 正在加载 RKNN 上下文
    Ready,           // 加载完成，可用于推理
    Failed,          // 加载失败
    Retired,         // 已废弃（资源已释放）
};

/**
 * @brief 张量描述符
 *
 * 描述 RKNN 模型的输入/输出张量属性，包括维度、量化参数和布局信息。
 */
struct TensorDescriptor {
    std::uint32_t index = 0;                 // 张量索引
    std::string name;                        // 张量名称
    std::vector<std::uint32_t> dimensions;  // 维度数组
    std::uint32_t element_count = 0;         // 元素总数
    std::uint32_t size_bytes = 0;            // 原始大小（字节）
    std::uint32_t size_with_stride = 0;      // 含步长的大小
    std::uint32_t width_stride = 0;          // 宽度方向步长
    std::uint32_t height_stride = 0;         // 高度方向步长
    std::int32_t format = 0;                 // 像素格式
    std::int32_t data_type = 0;              // 数据类型
    std::int32_t quantization_type = 0;      // 量化类型
    std::int32_t fractional_length = 0;      // 小数位长度
    std::int32_t zero_point = 0;            // 量化零点
    float scale = 0.0F;                     // 量化比例因子
    bool pass_through = false;               // 直通标志
};

/**
 * @brief 模型注册信息
 *
 * 包含模型加载所需的所有元数据：标识、资源路径、检测参数和可选的文件校验。
 */
struct ModelRegistration {
    std::string model_id;                    // 模型唯一标识
    std::string version;                     // 模型版本
    std::string path;                        // RKNN 模型文件路径
    std::string label_path;                  // 类别标签文件路径
    std::string sha256;                      // 文件 SHA256 校验（可选）
    int class_count = 0;                    // 检测类别总数
    float confidence_threshold = 0.0F;       // 置信度阈值
    float nms_threshold = 0.0F;              // NMS IOU 阈值
};

/**
 * @brief 模型注册条目
 *
 * 存储已注册模型的完整状态：注册顺序、代次、上下文状态和张量描述。
 */
struct ModelRegistryEntry {
    std::uint64_t registration_order = 0;  // 注册顺序号
    std::uint32_t generation = 0;           // 模型代次
    ModelRegistration registration;           // 注册信息副本
    std::string sha256;                     // 文件校验值
    ModelContextState context_state = ModelContextState::Registered;  // 当前状态
    std::vector<TensorDescriptor> inputs;    // 输入张量描述
    std::vector<TensorDescriptor> outputs;   // 输出张量描述
    std::string last_error;                  // 最近错误信息
};

/**
 * @brief 模型注册中心
 *
 * 核心职责：
 * - 管理 RKNN 模型的注册、加载、卸载
 * - 追踪模型状态机转换
 * - 支持模型热切换（generation 递增）
 * - 提供线程安全的模型查找接口
 */
class ModelRegistry {
public:
    using EntryPtr = std::shared_ptr<const ModelRegistryEntry>;  // 条目指针类型别名

    static bool validateSha256(  // 校验文件 SHA256
        const std::string& file_path,
        const std::string& expected_sha256,
        std::string* error = nullptr);

    static std::string computeSha256(  // 计算文件 SHA256
        const std::string& file_path,
        std::string* error = nullptr);

    std::optional<ModelHandle> registerModel(  // 注册新模型
        const ModelRegistration& registration, std::string* error = nullptr);

    std::optional<ModelHandle> beginReplacement(  // 开始模型替换
        ModelHandle handle,
        const ModelRegistration& registration,
        std::string* error = nullptr);

    bool updateContext(  // 更新模型上下文状态
        ModelHandle handle,
        std::uint32_t expected_generation,
        ModelContextState state,
        std::vector<TensorDescriptor> inputs,
        std::vector<TensorDescriptor> outputs,
        std::string last_error = {});

    std::optional<ModelHandle> find(std::string_view model_id) const;  // 查找模型句柄
    EntryPtr get(ModelHandle handle) const;  // 获取模型条目
    std::vector<EntryPtr> snapshot() const;  // 获取所有条目快照
    std::size_t size() const;  // 获取已注册数量
    void clear();  // 清空所有注册

private:
    static bool validateRegistration(  // 校验注册参数
        const ModelRegistration& registration, std::string* error);
    static void setError(std::string* error, const char* message);  // 设置错误信息

    mutable std::shared_mutex mutex_;  // 读写锁（支持多读单写）
    std::unordered_map<std::string, std::shared_ptr<ModelHandleState>>  // 按 ID 索引
        entries_by_id_;
    std::unordered_map<std::string, std::uint32_t> last_generation_by_id_;  // 历史代次
    std::uint64_t next_registration_order_ = 1;  // 下一个注册序号
};

const char* modelContextStateName(ModelContextState state);  // 获取状态名称

}  // namespace pipeline
