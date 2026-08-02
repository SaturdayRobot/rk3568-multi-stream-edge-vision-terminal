/**
 * @file label_manager.h
 * @brief 标签文件远程管理
 *
 * 功能：
 *   - 远程更新标签文件
 *   - 标签内容验证
 *   - 标签回滚
 *   - 动态重载标签到推理引擎
 */

#pragma once

#include "remote/command/error_codes.h"  // 错误码定义
#include "remote/command/command_types.h"  // 命令类型定义
#include <string>  // 标准字符串
#include <vector>  // 动态数组
#include <functional>  // 函数对象
#include <mutex>  // 互斥锁

namespace remote {  // 远程管理模块命名空间

// ============================================================================
// LabelManager: 标签文件远程管理
//
// 功能：
//   - 远程更新标签文件
//   - 标签内容验证
//   - 标签回滚
//   - 动态重载标签到推理引擎
// ============================================================================
class LabelManager {
public:
    using ResultCallback = std::function<void(bool success, const std::string& message)>;  // 结果回调函数类型：用于异步通知标签更新操作的最终结果

    // 标签信息
    struct LabelInfo {  // 标签文件元数据：存储某个模型类型的标签文件详细信息
        std::string model_type;  // 模型类型：如coco（通用目标检测）、fire（火焰烟雾检测）、ppe（安全装备检测）
        std::string file_path;  // 标签文件路径：标签文件在磁盘上的完整路径
        std::string content;  // 标签文件内容：缓存的标签文件文本内容，避免重复读取
        int label_count = 0;  // 标签数量：该模型类型包含的检测类别总数
        int64_t updated_at = 0;  // 最后更新时间戳（毫秒）：记录标签文件最后修改的Unix时间戳
    };

    // 标签项
    struct LabelItem {  // 单个标签项：表示一个检测类别，包含ID、英文名和中文名
        int id;  // 标签ID（从0开始）：对应模型输出的类别索引
        std::string name;  // 标签名称（英文）：如"person"、"fire"、"helmet"等
        std::string chinese;  // 中文名称（可选）：用于界面显示的用户友好名称
    };

    // 构造/析构
    LabelManager(const std::string& model_dir);  // 构造函数，传入模型目录
    ~LabelManager();  // 析构函数

    // 初始化
    bool initialize();  // 初始化标签管理器

    // 更新标签
    // @param model_type 模型类型 (coco/fire/ppe)
    // @param labels 标签列表
    // @param on_result 结果回调
    void updateLabels(  // 更新标签列表
        const std::string& model_type,  // 模型类型
        const std::vector<LabelItem>& labels,  // 标签列表
        ResultCallback on_result = nullptr  // 结果回调
    );

    // 更新标签 (文本格式)
    void updateLabelsFromText(  // 从文本更新标签
        const std::string& model_type,  // 模型类型
        const std::string& labels_text,  // 标签文本内容
        ResultCallback on_result = nullptr  // 结果回调
    );

    // 获取标签信息
    LabelInfo getLabelInfo(const std::string& model_type) const;  // 获取指定模型的标签信息

    // 获取所有标签
    std::map<std::string, LabelInfo> getAllLabels() const;  // 获取所有模型的标签信息

    // 回滚标签
    void rollbackLabels(const std::string& model_type, ResultCallback on_result = nullptr);  // 回滚到备份版本

    // 解析标签文本
    static std::vector<LabelItem> parseLabelText(const std::string& text);  // 解析标签文本为结构列表

    // 生成标签文本
    static std::string generateLabelText(const std::vector<LabelItem>& labels);  // 将标签列表转为文本

private:
    // 写入标签文件
    bool writeLabelFile(const std::string& model_type, const std::string& content);  // 写入标签到文件

    // 读取标签文件
    std::string readLabelFile(const std::string& model_type) const;  // 从文件读取标签

    // 备份标签文件
    bool backupLabelFile(const std::string& model_type);  // 备份当前标签文件

    // 验证标签内容
    bool validateLabels(const std::vector<LabelItem>& labels) const;  // 验证标签有效性

    // 通知推理服务重载标签 (回调)
    void notifyInferenceReload(const std::string& model_type);  // 触发重载回调

private:
    std::string model_dir_;  // 模型目录路径：存放所有模型相关文件的根目录
    std::map<std::string, LabelInfo> labels_;  // 标签信息缓存：按模型类型索引的标签信息映射表
    std::map<std::string, std::string> backup_paths_;  // 备份文件路径：存储各模型类型标签文件的备份路径
    mutable std::mutex mutex_;  // 保护内部状态的互斥锁：确保多线程访问标签数据时的线程安全
    std::function<void(const std::string&)> reload_callback_;  // 重载回调函数：当标签更新时通知推理引擎重新加载
};

} // namespace remote  // 结束远程管理命名空间
