#pragma once

#include "error_codes.h"
#include "command_types.h"
#include <string>
#include <vector>
#include <functional>
#include <mutex>

namespace remote {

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
    using ResultCallback = std::function<void(bool success, const std::string& message)>;

    // 标签信息
    struct LabelInfo {
        std::string model_type;     // coco/fire/ppe
        std::string file_path;
        std::string content;
        int label_count = 0;
        int64_t updated_at = 0;
    };

    // 标签项
    struct LabelItem {
        int id;
        std::string name;
        std::string chinese;        // 中文名称 (可选)
    };

    // 构造/析构
    LabelManager(const std::string& model_dir);
    ~LabelManager();

    // 初始化
    bool initialize();

    // 更新标签
    // @param model_type 模型类型 (coco/fire/ppe)
    // @param labels 标签列表
    // @param on_result 结果回调
    void updateLabels(
        const std::string& model_type,
        const std::vector<LabelItem>& labels,
        ResultCallback on_result = nullptr
    );

    // 更新标签 (文本格式)
    void updateLabelsFromText(
        const std::string& model_type,
        const std::string& labels_text,
        ResultCallback on_result = nullptr
    );

    // 获取标签信息
    LabelInfo getLabelInfo(const std::string& model_type) const;

    // 获取所有标签
    std::map<std::string, LabelInfo> getAllLabels() const;

    // 回滚标签
    void rollbackLabels(const std::string& model_type, ResultCallback on_result = nullptr);

    // 解析标签文本
    static std::vector<LabelItem> parseLabelText(const std::string& text);

    // 生成标签文本
    static std::string generateLabelText(const std::vector<LabelItem>& labels);

private:
    // 写入标签文件
    bool writeLabelFile(const std::string& model_type, const std::string& content);

    // 读取标签文件
    std::string readLabelFile(const std::string& model_type) const;

    // 备份标签文件
    bool backupLabelFile(const std::string& model_type);

    // 验证标签内容
    bool validateLabels(const std::vector<LabelItem>& labels) const;

    // 通知推理服务重载标签 (回调)
    void notifyInferenceReload(const std::string& model_type);

private:
    std::string model_dir_;
    std::map<std::string, LabelInfo> labels_;
    std::map<std::string, std::string> backup_paths_;
    mutable std::mutex mutex_;
    std::function<void(const std::string&)> reload_callback_;
};

} // namespace remote
