/**
 * @file model_manager.h
 * @brief 模型文件远程管理
 *
 * 功能：
 *   - 接收云端下发的模型文件
 *   - SHA256 校验
 *   - 模型版本管理
 *   - 模型热切换 (不中断推理)
 *   - 模型回滚
 *   - 模型信息查询
 */

#pragma once

#include "remote/command/error_codes.h"  // 错误码定义
#include "remote/command/command_types.h"  // 命令类型定义
#include <string>  // 标准字符串
#include <vector>  // 动态数组
#include <functional>  // 函数对象
#include <map>  // 映射容器
#include <mutex>  // 互斥锁

// 前向声明
namespace pipeline { class InferenceService; }

namespace remote {  // 远程管理模块命名空间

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
    using ProgressCallback = std::function<void(int percent, const std::string& status)>;  // 进度回调函数类型：用于异步通知模型下载/更新进度百分比和状态描述
    using ResultCallback = std::function<void(bool success, const std::string& message)>;  // 结果回调函数类型：用于异步通知模型更新操作的最终成功/失败状态及详细原因

    // 模型类型
    enum class ModelType {  // 支持的AI模型类型
        COCO,   // 人员/猫狗检测模型
        FIRE,   // 火焰/烟雾检测模型
        PPE     // 安全装备检测模型
    };

    // 模型信息
    struct ModelInfo {  // 模型元数据：存储AI检测模型的完整信息
        ModelType type;  // 模型类型枚举：区分COCO/FIRE/PPE三种模型
        std::string name;  // 模型名称（coco/fire/ppe）：用于文件路径和API标识
        std::string display_name;  // 显示名称：如"COCO Detection"，用于界面展示
        std::string version;  // 模型版本号：如"v2.1.0"，用于版本管理和回滚
        std::string file_path;  // 当前使用路径：推理引擎实际加载的模型文件路径
        std::string staging_path;  // 临时存放路径（更新时使用）：新模型下载后的暂存位置，验证通过后生效
        std::string sha256;  // 文件哈希（SHA256）：用于校验模型文件完整性，防止下载损坏
        std::string labels_file;  // 关联的标签文件：该模型对应的检测类别标签文件路径
        bool is_loaded = false;  // 是否已加载到推理引擎：标识模型当前是否在RKNN引擎中运行
        int64_t loaded_time = 0;  // 加载时间戳（毫秒）：模型最近一次加载到引擎的Unix时间戳
        int64_t file_size = 0;  // 文件大小（字节）：模型文件的字节数，用于磁盘空间检查
    };

    // Manifest信息
    struct Manifest {  // 模型清单元数据：云端下发的模型包描述文件，包含模型的所有元信息
        std::string name;  // 模型名称：如"coco"或"fire"，与ModelInfo.name对应
        std::string display_name;  // 显示名称：用于管理界面展示的用户友好名称
        std::string version;  // 版本号：如"2.1.0"，标识模型文件的版本
        std::string file;  // 文件名：模型包中的主模型文件名（.rknn后缀）
        std::string sha256;  // 校验哈希：模型文件的SHA256校验值，用于完整性验证
        std::string target_platform;  // 目标平台：如"rk3568"，确保模型与硬件兼容
        std::string rknn_runtime_version;  // RKNN运行时版本要求：模型需要的RKNN SDK最低版本
        int input_width = 640;  // 输入图像宽度：模型期望的输入图像像素宽度
        int input_height = 640;  // 输入图像高度：模型期望的输入图像像素高度
        std::vector<std::string> classes;  // 类别列表：该模型支持检测的所有目标类别名称
        std::string labels_file;  // 标签文件：与该模型关联的标签文件名
        std::string changelog;  // 变更说明：描述该版本模型相比上一版本的主要变化
        int64_t release_date = 0;  // 发布日期：模型的发布时间戳（Unix毫秒）
        bool deprecated = false;  // 是否已废弃：标记为true时不应再使用此模型
    };

    // 更新结果
    struct UpdateResult {  // 模型更新结果：封装模型更新操作的完整结果信息
        bool success = false;  // 是否成功：标识更新操作是否顺利完成
        ErrorCode error_code = ErrorCode::SUCCESS;  // 错误码：详细的错误类型代码，成功时为SUCCESS
        std::string message;  // 结果消息：成功或失败的详细描述信息
        std::string backup_path;  // 备份路径：旧模型文件的备份路径，可用于问题排查和回滚
        std::string applied_version;  // 已应用版本：更新后模型的版本号
        bool hot_swapped = false;  // 是否热切换：true表示不中断推理服务完成更新
    };

    // 构造/析构
    ModelManager(const std::string& model_dir, pipeline::InferenceService* inference);  // 构造函数
    ~ModelManager();  // 析构函数

    // 初始化
    bool initialize();  // 初始化模型管理器

    // 更新模型
    // @param model_type 模型类型
    // @param url 下载URL
    // @param checksum SHA256校验和
    // @param manifest 模型清单 (可选)
    // @param apply_mode 生效模式: "hot_swap" 或 "restart"
    // @param on_progress 进度回调
    // @param on_result 结果回调
    void updateModel(  // 从URL更新模型
        ModelType model_type,  // 模型类型
        const std::string& url,  // 下载URL
        const std::string& checksum,  // SHA256校验和
        const Manifest* manifest = nullptr,  // 模型清单
        const std::string& apply_mode = "hot_swap",  // 生效模式
        ProgressCallback on_progress = nullptr,  // 进度回调
        ResultCallback on_result = nullptr  // 结果回调
    );

    // 从内容更新模型 (Base64或原始内容)
    void updateModelFromContent(  // 从内容更新模型
        ModelType model_type,  // 模型类型
        const std::string& content,  // 模型文件内容
        const std::string& checksum,  // SHA256校验和
        const Manifest* manifest = nullptr,  // 模型清单
        const std::string& apply_mode = "hot_swap",  // 生效模式
        ProgressCallback on_progress = nullptr,  // 进度回调
        ResultCallback on_result = nullptr  // 结果回调
    );

    // 热切换模型 (不重启服务)
    bool hotSwapModel(ModelType model_type, const std::string& new_model_path);  // 热切换到新模型

    // 回滚模型
    void rollbackModel(ModelType model_type, ResultCallback on_result = nullptr);  // 回滚到备份模型

    // 获取所有模型信息
    std::vector<ModelInfo> getAllModels() const;  // 返回所有模型的元数据

    // 获取指定模型信息
    ModelInfo getModelInfo(ModelType model_type) const;  // 获取指定类型的模型信息

    // 获取模型信息 (按名称)
    ModelInfo getModelInfoByName(const std::string& name) const;  // 按名称查找模型

    // 验证模型文件
    bool validateModel(const std::string& model_path, const std::string& expected_sha256);  // 验证模型完整性

    // 重新加载所有模型 (服务重启后调用)
    void reloadAllModels();  // 重新加载所有模型到推理引擎

    // 获取模型目录
    std::string getModelDir() const;  // 返回模型目录路径

private:
    // 下载模型
    bool downloadModel(const std::string& url, const std::string& output_path, ProgressCallback on_progress);  // 下载模型文件

    // 校验SHA256
    bool verifyChecksum(const std::string& file_path, const std::string& expected_sha256);  // 验证文件哈希

    // 计算SHA256
    std::string computeChecksum(const std::string& file_path) const;  // 计算文件哈希

    // 备份模型
    bool backupModel(ModelType model_type);  // 备份当前模型文件

    // 加载模型到推理引擎
    bool loadModelToInference(ModelType model_type, const std::string& model_path);  // 加载到RKNN引擎

    // 从推理引擎卸载模型
    bool unloadModel(ModelType model_type);  // 从引擎卸载模型

    // 获取模型目录路径
    std::string getModelDir(ModelType model_type) const;  // 获取指定类型的目录

    // 获取模型名称
    std::string modelTypeToName(ModelType type) const;  // 类型转名称字符串

    // 解析Manifest
    bool parseManifest(const std::string& json_str, Manifest& manifest) const;  // 解析JSON清单

    // 创建模型信息（内部使用）
    ModelInfo createModelInfo(ModelType type) const;  // 创建默认模型信息

    // 获取显示名称
    std::string getDisplayName(ModelType type) const;  // 获取显示名称

    // 获取模型路径
    std::string getModelPath(ModelType type) const;  // 获取模型文件路径

private:
    std::string model_dir_;  // 模型根目录：存放所有AI模型文件的根目录路径
    pipeline::InferenceService* inference_;  // 推理服务指针（不拥有）：指向全局推理服务实例，用于热加载/卸载模型
    std::map<ModelType, ModelInfo> models_;  // 模型信息缓存：按类型索引的所有已注册模型的元数据
    std::map<ModelType, std::string> backup_paths_;  // 备份路径：各模型备份文件的存储路径映射
    mutable std::mutex mutex_;  // 保护内部状态的互斥锁：确保多线程并发访问模型数据时的线程安全
};

} // namespace remote  // 结束远程管理命名空间
