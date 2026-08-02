#pragma once  // 头文件保护宏，防止重复包含

// 标准库头文件
#include <array>       // std::array 固定大小数组容器
#include <atomic>      // std::atomic 原子操作类型
#include <cstdint>     // int64_t / uint8_t 等定宽整数类型
#include <memory>      // std::unique_ptr 独占所有权智能指针
#include <mutex>       // std::mutex 互斥锁
#include <set>         // std::set 集合容器，用于类别白名单过滤
#include <shared_mutex> // std::shared_mutex 服务生命周期读写锁
#include <string>      // std::string 字符串类型
#include <vector>      // std::vector 动态数组容器

// 项目内部头文件
#include "inference/postprocess/postprocess.h"       // detect_result_group_t 检测结果结构体
#include "inference/scheduling/inference_job.h"        // InferenceJob, InferenceFrameRef
#include "inference/model/model_registry.h"           // 模型元数据、generation 与上下文状态
#include "core/stream_identity.h"          // 六路稳定 StreamId 与配置策略映射
#include "rknn_api.h"                          // Rockchip NPU API (rknn_core_mask 等)
#include "monitoring/runtime_statistics.h"      // 统一统计基类

class rknn_lite;                               // 前向声明 RKNN Lite 推理运行时封装类
namespace utils { class NpuThermalManager; }   // 前向声明 NPU 热管理类

namespace pipeline {  // 管线命名空间

/// 最大推理模型数量（Coco + Fire + Ppe + 1 备用槽位）
constexpr size_t kMaxInferenceModels = 4;

/**
 * @enum InferenceModelId
 * @brief 推理模型标识枚举
 *
 * 三个模型槽位：COCO（人员/猫狗）、Fire（火焰/烟雾）、PPE（安全装备）
 * 额外保留 Spare 备用槽位。
 */
enum class InferenceModelId : uint8_t {
    Coco = 0,  // COCO 模型索引：人员/猫狗检测
    Fire = 1,  // Fire 模型索引：火焰/烟雾检测
    Ppe = 2,   // PPE 模型索引：安全装备检测
    Spare = 3  // 备用槽位索引：预留扩展
};

/**
 * @struct InferenceModelConfig
 * @brief 单个推理模型的配置
 *
 * 描述模型路径、标签文件、类别过滤等参数。
 */
struct InferenceModelConfig {
    std::string name;                // 模型名称（用于日志标识）
    std::string path;                // RKNN 模型文件路径
    std::string label_path;          // 标签文件路径（每行一个类别名）
    int class_count = 1;             // 该模型的类别总数
    // 按配置策略的类别白名单：ExternalRtsp / Imx415
    // 空集 = 允许所有类别（不过滤）
    std::array<std::set<int>, kInferencePolicyCount> policy_class_filter;
    float confidence_threshold = 0.40F;  // 置信度阈值（低于此值的检测结果被丢弃）
    float nms_threshold = 0.50F;         // NMS（非极大值抑制）的 IoU 阈值
    std::string version = "startup";    // 模型版本；远程替换时必须生成新 generation
};

/**
 * @struct InferenceServiceConfig
 * @brief 推理服务的总体配置
 *
 * 包含所有模型的配置、每路流使用哪些模型的位掩码等。
 */
struct InferenceServiceConfig {
    std::array<InferenceModelConfig, kMaxInferenceModels> models{}; // 各模型的配置数组
    // 两类配置策略：ExternalRtsp / Imx415。每个位选择一个模型。
    // 默认: 五路 RTSP 与 IMX415 都执行 Coco+Ppe (0x05)
    std::array<uint8_t, kInferencePolicyCount> policy_model_masks{{0x05, 0x05}};
};

/**
 * @class InferenceService
 * @brief 全局推理服务
 *
 * 管理所有 RKNN 模型的加载、单模型执行和运行时统计。
 *
 * 职责：
 *   1. 加载多个 .rknn 模型到 NPU 内存
 *   2. 提供 executeJob() 单任务执行接口
 *   3. 收集各模型的运行时统计
 *   4. 结合 NPU 热管理进行频率/电压控制
 *
 * 线程安全：内部使用 NPU 全局互斥锁和每模型独立锁。
 */
class InferenceService {
public:
    /**
     * @struct ModelRuntimeStats
     * @brief 模型运行时统计
     *
     * 公开的只读统计快照，供外部监控使用。
     */
    struct ModelRuntimeStats {
        std::array<uint64_t, kMaxInferenceModels> count{};      // 各模型累计推理次数
        std::array<int64_t, kMaxInferenceModels> last_us{};     // 各模型最近一次推理耗时（微秒）
        std::array<int64_t, kMaxInferenceModels> average_us{};  // 各模型平均推理耗时（微秒）
        std::array<int64_t, kMaxInferenceModels> max_us{};      // 各模型最大推理耗时（微秒）
    };

    InferenceService();   // 默认构造函数
    ~InferenceService();  // 析构函数（自动调用 shutdown）

    // 禁止拷贝（管理硬件资源，不可复制）
    InferenceService(const InferenceService&) = delete;
    InferenceService& operator=(const InferenceService&) = delete;

    /**
     * @brief 初始化推理服务
     * @param config 推理服务配置
     * @return true 所有模型加载成功；false 任一个模型加载失败
     *
     * 加载配置中的所有 .rknn 模型，初始化 NPU 推理上下文。
     */
    bool initialize(const InferenceServiceConfig& config);

    /// 关闭推理服务，释放所有模型资源和 NPU 上下文
    void shutdown();

    /// 推理服务是否已初始化并可用
    bool isReady() const { return initialized_.load(std::memory_order_acquire); }

    /// 获取运行统计的原子快照
    ModelRuntimeStats statsSnapshot() const;

    /// 获取启动期/替换期模型注册表的不可变快照（不在逐帧路径调用）
    std::vector<ModelRegistry::EntryPtr> modelRegistrySnapshot() const {
        return model_registry_.snapshot();
    }

    /// 按固定模型槽位取得注册表 entry；空槽或未注册返回 nullptr
    ModelRegistry::EntryPtr modelEntry(InferenceModelId model_id) const;

    /// 按固定模型槽位取得 ModelHandle
    ModelHandle modelHandle(InferenceModelId model_id) const {
        const size_t slot = static_cast<size_t>(model_id);
        if (slot >= kMaxInferenceModels) return {};
        return model_handles_[slot];
    }

    /// 设置 NPU 核心掩码（控制使用哪些 NPU 核心）
    void setCoreMask(rknn_core_mask mask);

    /// 注入 NPU 热管理器（用于根据温度调整 NPU 频率）
    void setThermalManager(utils::NpuThermalManager* mgr) { thermal_mgr_ = mgr; }

    /**
     * @brief 执行单个推理任务（供 NpuInferenceWorker 调用）
     * @param job   推理任务（包含 model_handle 和 frame 信息）
     * @param output 检测结果输出
     * @return true 执行成功；false 执行失败
     *
     * 通过 Job 的 model_handle 定位模型槽位，使用 InferenceFrameRef 中的
     * DMA-BUF 信息执行零拷贝推理。调度由 InferenceScheduler 完成，本函数
     * 只执行指定模型的单次推理。
     */
    bool executeJob(InferenceJob& job, detect_result_group_t& output);

    /// 按 ModelHandle 查找对应的固定槽位索引（-1 表示未找到）
    int modelSlotForHandle(const ModelHandle& handle) const;

private:
    InferenceServiceConfig config_;                                    // 推理服务配置副本
    std::atomic<bool> initialized_{false};                              // 初始化完成标志
    std::array<std::unique_ptr<rknn_lite>, kMaxInferenceModels> models_; // 各模型的运行时实例（unique_ptr 独占所有权）
    ModelRegistry model_registry_;                                     // 动态模型元数据/状态注册表
    std::array<ModelHandle, kMaxInferenceModels> model_handles_{};      // 固定槽到稳定 registry handle 的启动期适配
    mutable std::shared_mutex lifecycle_mutex_;                          // 防止推理期间释放模型
    std::mutex npu_mutex_;                                             // NPU 全局互斥锁（确保推理串行执行）
    std::array<std::mutex, kMaxInferenceModels> model_mutex_;          // 每个模型的独立锁（保护模型特定状态）
    utils::NpuThermalManager* thermal_mgr_ = nullptr;                  // NPU 热管理器指针（非持有）

    // 模型运行时统计（使用统一的 InferenceStats）
    std::array<monitoring::InferenceStats, kMaxInferenceModels> model_stats_{};
};

}  // namespace pipeline
