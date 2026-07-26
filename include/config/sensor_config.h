/**
 * @file sensor_config.h
 * @brief 传感器与特定任务配置解析与校验类定义 (SPC-001 / SPC-002 / SPC-005)
 */

#pragma once

#include <string>
#include <vector>
#include <unordered_map>
#include "config/ini_config.h"

/**
 * @struct SpecificTaskConfig
 * @brief 单路 Specific 扩展任务配置项
 */
struct SpecificTaskConfig {
    bool enable{false};                  ///< 是否使能该特定任务
    std::string section_name;            ///< 配置段名称 (如 specific_task_camera1)
    std::string stream_name;             ///< 对应视频源名称 (如 camera1, imx415)
    std::string task_id;                 ///< 任务 ID (如 camera1_specific)
    std::string task_type{"detection"};  ///< 任务类型 (默认 detection)
    std::string model_path;              ///< RKNN 模型路径
    std::string label_path;              ///< 标签文件路径
    std::string model_version;           ///< 模型版本号
    int class_count{0};                  ///< 类别数量
    int target_fps{1};                   ///< 目标 FPS
    double confidence{0.50};             ///< 置信度阈值
    double nms_iou{0.45};                ///< NMS IoU 阈值
    int deadline_ms{500};                ///< 推理 Deadline (ms)
    int result_ttl_ms{1000};             ///< 结果缓存 TTL (ms)
    std::string priority{"normal"};      ///< 调度优先级
    std::string failure_policy{"keep_person_ppe"}; ///< 失败处理策略 (默认 keep_person_ppe)

    /**
     * @brief 校验配置合法性 (SPC-002)
     * @param err_msg 输出错误信息
     * @return 若 enable=true，必填字段齐全且数值合法返回 true；enable=false 始终返回 true
     */
    bool validate(std::string& err_msg) const;

    /**
     * @brief 检查特定任务失败时是否保持 Person/PPE 固定任务 (SPC-005)
     * @return 如果 failure_policy 为 "keep_person_ppe" 或空则返回 true
     */
    bool shouldKeepPersonPpeOnFailure() const;
};

/**
 * @class SensorConfig
 * @brief 传感器全局与 Specific 任务配置解析器 (SPC-001)
 */
class SensorConfig {
public:
    SensorConfig() = default;
    ~SensorConfig() = default;

    /**
     * @brief 从 INI 文件加载配置
     * @param ini_path INI 配置文件路径
     * @return 加载是否成功
     */
    bool load(const std::string& ini_path);

    /**
     * @brief 从已实例化的 IniConfig 加载配置
     * @param ini IniConfig 对象
     * @return 加载是否成功
     */
    bool loadFromIni(const IniConfig& ini);

    /**
     * @brief 获取指定视频源/配置段的 SpecificTaskConfig
     * @param stream_or_section 视频源标识 (camera1~camera5, imx415) 或配置段名 (specific_task_*)
     * @param out_config 输出配置
     * @return 是否找到对应的 SpecificTaskConfig
     */
    bool getSpecificTaskConfig(const std::string& stream_or_section, SpecificTaskConfig& out_config) const;

    /**
     * @brief 获取所有 6 路 Specific 任务配置
     */
    const std::vector<SpecificTaskConfig>& getAllSpecificTaskConfigs() const {
        return specific_tasks_;
    }

    /**
     * @brief 校验所有 6 路 Specific 配置 (SPC-002)
     * @param err_msg 输出错误摘要
     * @return 全部合法返回 true
     */
    bool validateAll(std::string& err_msg) const;

    /**
     * @brief 检查指定视频源在 Specific 任务失败时是否维持 Person/PPE 隔离 (SPC-005)
     * @param stream_or_section 视频源标识或配置段名
     * @return 返回是否维持 Person/PPE 运行
     */
    bool isPersonPpeProtectedOnFailure(const std::string& stream_or_section) const;

    /**
     * @brief 预定义的 6 路特定任务 Section 列表
     */
    static const std::vector<std::pair<std::string, std::string>>& getSupportedTaskDefinitions();

private:
    std::vector<SpecificTaskConfig> specific_tasks_;
    std::unordered_map<std::string, size_t> name_to_index_;

    void parseSpecificTask(const IniConfig& ini, const std::string& section, const std::string& stream);
};
