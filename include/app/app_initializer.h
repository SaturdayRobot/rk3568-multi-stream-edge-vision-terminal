/**
 * @file app_initializer.h
 * @brief 应用初始化器
 *
 * AppContext：应用运行期上下文，聚合所有模块实例和配置的"聚合根"结构体。
 *   避免全局变量，便于测试和多实例场景。
 *
 * AppInitializer：静态工具类，按依赖关系初始化/关闭所有子系统。
 *
 * 初始化顺序（严格不可乱）:
 *   线程RT配置 -> 温控 -> 配置摘要 -> MQTT -> 推理服务 -> FrameHub -> 视频管线 -> 拓扑校验 -> 温控启动
 * 关闭顺序（逆序）:
 *   视频管线 -> 推理服务 -> 温控 -> MQTT
 */

#pragma once

#include <array>
#include <memory>
#include <string>

#include "network/telemetry/mqtt_uploader.h"
#include "monitoring/board_status_collector.h"
#include "monitoring/health_supervisor.h"
#include "video/core/frame_hub.h"
#include "inference/scheduling/inference_scheduler.h"
#include "inference/runtime/inference_service.h"
#include "video/composition/mosaic_stream_pipeline.h"
#include "inference/scheduling/npu_inference_worker.h"
#include "inference/results/result_store.h"
#include "video/input/v4l2_camera_pipeline.h"
#include "video/input/visible_rtsp_pipeline.h"
#include "platform/rockchip/npu_thermal_manager.h"
#include "storage/recording_uploader.h"

// =============================================================================
// AppContext —— 应用运行期上下文（聚合根）
// =============================================================================
struct AppContext {
    // ---- MQTT 上报 ----
    network::MqttUploader mqtt_uploader;
    network::MqttConfig mqtt_cfg;
    bool mqtt_enabled = false;

    // ---- Completed recording upload ----
    std::shared_ptr<recording::RecordingUploader> recording_uploader;

    // ---- 板端监控 ----
    monitoring::BoardStatusCollector board_status_collector;

    // ---- 可选能力门控 ----
    // 仅表示编译宏与外部配置同时允许；不代表模型热切换闭环已经实现。
    bool model_ota_gate_open = false;

    // ---- 帧汇聚与推理 ----
    std::shared_ptr<pipeline::FrameHub> frame_hub;                // 多路帧中转站
    std::shared_ptr<pipeline::InferenceService> inference_service; // 全局共享 NPU 推理引擎
    // ---- 调度器与 Worker ----
    std::unique_ptr<pipeline::InferenceScheduler> inference_scheduler;  // 集中调度器
    std::unique_ptr<pipeline::NpuInferenceWorker> inference_worker;    // NPU Worker
    std::shared_ptr<pipeline::ResultStore> result_store;               // 中央结果存储

    // ---- 视频管线 ----
    std::array<pipeline::VisibleRtspPipelineConfig,
               pipeline::kExternalRtspSourceCount> external_rtsp_cfgs;
    std::array<std::unique_ptr<pipeline::VisibleRtspPipeline>,
               pipeline::kExternalRtspSourceCount> external_rtsp_pipelines; // 5路 Windows RTSP

    pipeline::V4l2CameraConfig imx415_cfg;
    std::unique_ptr<pipeline::V4l2CameraPipeline> imx415_pipeline;          // B路：IMX415采集+推理

    pipeline::MosaicStreamConfig mosaic_cfg;
    std::unique_ptr<pipeline::MosaicStreamPipeline> mosaic_pipeline;        // 拼接推流

    // ---- NPU 温控 ----
    // 通过 sysfs 读取 thermal_zone 温度，分级触发降频策略，注入 InferenceService 形成热保护闭环
    utils::NpuThermalManager thermal_manager;

    // ---- 统一健康监控 ----
    monitoring::HealthSupervisor health_supervisor;
};

// =============================================================================
// AppInitializer —— 应用初始化与收尾管理
// =============================================================================
class AppInitializer {
public:
    // 串联初始化所有子系统（按依赖顺序）；返回 false 表示关键组件失败
    static bool initialize(AppContext& context);

    // 按逆序释放所有资源
    static void shutdown(AppContext& context);

private:
    // ---- 基础服务（无前置依赖） ----
    static void initMqtt(AppContext& context, const std::string& cfg_path);
    static void initRecordingUploader(AppContext& context, const std::string& cfg_path);

    // ---- 推理服务 ----
    static void initInferenceService(AppContext& context, const std::string& cfg_path);

    // ---- 调度器与 Worker ----
    static bool initInferenceSchedulerAndWorker(AppContext& context);

    // ---- 视频管线 ----
    static void initVideoPipelines(AppContext& context, const std::string& cfg_path);

    static void initExternalRtspPipeline(AppContext& context, const std::string& cfg_path);

    static void initImx415Pipeline(AppContext& context, const std::string& cfg_path);

    static void initMosaicPipeline(AppContext& context, const std::string& cfg_path);

    // ---- 运维辅助 ----
    // N12优化：启动时格式化输出生效配置，便于快速排查问题
    static void printConfigSummary(const std::string& cfg_path);
};
