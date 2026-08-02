/**
 * @file app_initializer.h
 * @brief 应用初始化器模块头文件
 *
 * 本模块定义了：
 * - AppContext：应用运行期上下文结构体，作为所有子系统的"聚合根"
 * - AppInitializer：静态工具类，负责按依赖顺序初始化和关闭所有子系统
 *
 * ## 设计理念
 *
 * ### 聚合根模式
 * AppContext 采用聚合根设计，将所有子系统的实例和配置集中管理，
 * 避免了全局变量，便于单元测试和多实例场景。
 *
 * ### 依赖顺序管理
 * 子系统初始化必须严格按依赖顺序进行，否则会导致：
 * - 空指针访问（依赖未初始化）
 * - 资源竞争（多个线程同时初始化同一资源）
 * - 配置文件未加载（使用默认配置）
 *
 * ### 优雅退出
 * 关闭顺序与初始化顺序相反，确保：
 * - 上游组件先关闭（不再产生数据）
 * - 下游组件后关闭（处理完剩余数据）
 * - 资源按申请顺序的逆序释放
 *
 * @author RK3568 Robot Team
 * @version 1.0
 * @date 2024
 */

#ifndef APP_APP_INITIALIZER_H_
#define APP_APP_INITIALIZER_H_

// =============================================================================
// C++ 标准库头文件
// =============================================================================
#include <array>      // std::array — 固定大小的 RTSP 管线数组
#include <memory>     // std::shared_ptr, std::unique_ptr — 智能指针管理资源生命周期
#include <string>     // std::string — 配置文件路径

// =============================================================================
// 项目内部头文件（子系统接口）
// =============================================================================
#include "network/telemetry/mqtt_uploader.h"           // MQTT 遥测数据上报
#include "monitoring/board_status_collector.h"         // 板端硬件状态采集
#include "monitoring/health_supervisor.h"              // 统一健康监控
#include "video/core/frame_hub.h"                      // 多路帧中转站
#include "inference/scheduling/inference_scheduler.h"  // 推理任务调度器
#include "inference/runtime/inference_service.h"       // NPU 推理引擎服务
#include "video/composition/mosaic_stream_pipeline.h"  // 拼接推流管线
#include "inference/scheduling/npu_inference_worker.h" // NPU 推理工作线程
#include "inference/results/result_store.h"            // 中央结果存储
#include "video/input/v4l2_camera_pipeline.h"          // V4L2 摄像头采集
#include "video/input/visible_rtsp_pipeline.h"         // RTSP 流接收管线
#include "platform/rockchip/npu_thermal_manager.h"     // NPU 温控管理
#include "storage/recording_uploader.h"                // 录像上传服务

// =============================================================================
// AppContext —— 应用运行期上下文（聚合根）
// =============================================================================

/**
 * @struct AppContext
 * @brief 应用运行期上下文结构体
 *
 * 作为所有子系统的"聚合根"，AppContext 将分散的模块实例集中管理，
 * 实现了：
 * - 消除全局变量，提升可测试性
 * - 明确的依赖关系，便于追踪数据流
 * - 统一生命周期管理，简化资源释放
 *
 * ## 字段分组
 *
 * | 分组 | 字段 | 说明 |
 * |------|------|------|
 * | MQTT 上报 | mqtt_uploader, mqtt_cfg, mqtt_enabled | 遥测数据上报通道 |
 * | 录像上传 | recording_uploader | 完成的录像文件上传服务 |
 * | 板端监控 | board_status_collector | CPU/内存/磁盘/网络状态采集 |
 * | 能力门控 | model_ota_gate_open | 模型 OTA 热切换开关（实验性） |
 * | 帧汇聚与推理 | frame_hub, inference_service | 多路帧中转和 NPU 推理引擎 |
 * | 调度器与 Worker | inference_scheduler, inference_worker, result_store | 推理调度和结果存储 |
 * | 视频管线 | external_rtsp_pipelines, imx415_pipeline, mosaic_pipeline | 6 路视频输入 + 拼接输出 |
 * | NPU 温控 | thermal_manager | 温度监控和动态降频 |
 * | 健康监控 | health_supervisor | 统一健康检查和告警 |
 *
 * @note 所有智能指针初始为空，需由 AppInitializer 负责创建和注入
 * @see AppInitializer::initialize() 初始化函数
 * @see AppInitializer::shutdown() 关闭函数
 */
struct AppContext {
    // -------------------------------------------------------------------------
    // MQTT 上报
    // -------------------------------------------------------------------------
    /** @brief MQTT 消息上传器，负责将遥测数据发布到 MQTT broker */
    network::MqttUploader mqtt_uploader;
    /** @brief MQTT 连接配置（broker 地址、端口、主题等） */
    network::MqttConfig mqtt_cfg;
    /** @brief MQTT 功能是否启用（配置项 + 编译宏双重控制） */
    bool mqtt_enabled = false;

    // -------------------------------------------------------------------------
    // 录像上传
    // -------------------------------------------------------------------------
    /** @brief 录像文件上传服务智能指针，支持空指针（未启用时） */
    std::shared_ptr<recording::RecordingUploader> recording_uploader;

    // -------------------------------------------------------------------------
    // 板端监控
    // -------------------------------------------------------------------------
    /** @brief 板端硬件状态采集器，定时采样 CPU/内存/磁盘/网络/dmabuf 等指标 */
    monitoring::BoardStatusCollector board_status_collector;

    // -------------------------------------------------------------------------
    // 可选能力门控
    // -------------------------------------------------------------------------
    /**
     * @brief 模型 OTA 热切换门控
     *
     * 仅表示编译宏与外部配置同时允许；
     * 不代表模型热切换闭环已经实现（实验性功能）。
     */
    bool model_ota_gate_open = false;

    // -------------------------------------------------------------------------
    // 帧汇聚与推理
    // -------------------------------------------------------------------------
    /** @brief 多路帧中转站，负责从各视频管线汇聚帧并分发到推理调度器 */
    std::shared_ptr<pipeline::FrameHub> frame_hub;
    /** @brief 全局共享 NPU 推理引擎，提供模型加载和推理执行接口 */
    std::shared_ptr<pipeline::InferenceService> inference_service;

    // -------------------------------------------------------------------------
    // 调度器与 Worker
    // -------------------------------------------------------------------------
    /** @brief 集中推理任务调度器，管理任务队列和调度策略 */
    std::unique_ptr<pipeline::InferenceScheduler> inference_scheduler;
    /** @brief NPU 推理工作线程，执行实际的神经网络推理计算 */
    std::unique_ptr<pipeline::NpuInferenceWorker> inference_worker;
    /** @brief 中央推理结果存储，维护最新推理结果供查询和上报 */
    std::shared_ptr<pipeline::ResultStore> result_store;

    // -------------------------------------------------------------------------
    // 视频管线
    // -------------------------------------------------------------------------
    /**
     * @brief 5 路外部 RTSP 流配置数组
     *
     * 通常连接到 Windows 主机的 5 个 RTSP 服务器，
     * 用于接收 Camera1 ~ Camera5 的视频流。
     */
    std::array<pipeline::VisibleRtspPipelineConfig,
               pipeline::kExternalRtspSourceCount> external_rtsp_cfgs;
    /**
     * @brief 5 路外部 RTSP 流管线智能指针数组
     *
     * 每路管线负责：
     * - RTSP 流接收（librtsp 库）
     * - H.264/H.265 解码（Rockchip MPP）
     * - 帧预处理和分发
     */
    std::array<std::unique_ptr<pipeline::VisibleRtspPipeline>,
               pipeline::kExternalRtspSourceCount> external_rtsp_pipelines;

    /** @brief IMX415 摄像头配置（B 路：本地采集 + 推理） */
    pipeline::V4l2CameraConfig imx415_cfg;
    /** @brief IMX415 摄像头管线智能指针，负责 V4L2 采集和帧分发 */
    std::unique_ptr<pipeline::V4l2CameraPipeline> imx415_pipeline;

    /** @brief 拼接推流配置（6 路输入合并为 1 路输出） */
    pipeline::MosaicStreamConfig mosaic_cfg;
    /** @brief 拼接推流管线智能指针，负责视频拼接和 RTSP 推流 */
    std::unique_ptr<pipeline::MosaicStreamPipeline> mosaic_pipeline;

    // -------------------------------------------------------------------------
    // NPU 温控
    // -------------------------------------------------------------------------
    /**
     * @brief NPU 温控管理器
     *
     * 通过 sysfs 读取 thermal_zone 温度，分级触发降频策略，
     * 注入 InferenceService 形成热保护闭环。
     *
     * 温度阈值（典型值）：
     * - < 80°C：正常频率
     * - 80~85°C：轻微降频
     * - 85~90°C：中度降频
     * - > 90°C：严重降频或暂停推理
     */
    utils::NpuThermalManager thermal_manager;

    // -------------------------------------------------------------------------
    // 统一健康监控
    // -------------------------------------------------------------------------
    /** @brief 健康监控器，汇总各子系统健康状态并生成告警 */
    monitoring::HealthSupervisor health_supervisor;
};

// =============================================================================
// AppInitializer —— 应用初始化与收尾管理
// =============================================================================

/**
 * @class AppInitializer
 * @brief 应用初始化器静态工具类
 *
 * 负责按严格依赖顺序初始化和关闭所有子系统，确保：
 * - 依赖项在被依赖项之前初始化
 * - 资源按申请顺序的逆序释放
 * - 任何初始化失败都能安全回滚
 *
 * ## 初始化顺序（严格不可乱）
 *
 * @code
 * 1. 线程 RT 配置     — 设置实时线程优先级
 * 2. 温控初始化       — 读取温度阈值配置
 * 3. 配置摘要打印     — 输出生效配置便于排查
 * 4. MQTT 初始化      — 连接 MQTT broker
 * 5. 推理服务初始化   — 加载 NPU 模型
 * 6. FrameHub 初始化  — 创建帧中转通道
 * 7. 视频管线初始化   — 启动 6 路视频流
 * 8. 拓扑校验         — 验证管线连接正确性
 * 9. 温控启动         — 开始温度监控循环
 * @endcode
 *
 * ## 关闭顺序（逆序）
 *
 * @code
 * 1. 视频管线关闭     — 停止接收视频流
 * 2. 推理服务关闭     — 停止推理并释放模型
 * 3. 温控关闭         — 停止温度监控
 * 4. MQTT 关闭        — 断开 broker 连接
 * @endcode
 *
 * @note 所有成员函数均为静态，不保存实例状态
 * @see AppContext 应用上下文结构体
 */
class AppInitializer {
public:
    /**
     * @brief 初始化所有子系统
     *
     * 按依赖顺序依次初始化各子系统，任何关键组件失败返回 false。
     * 已成功初始化的组件会继续初始化，即使后续失败也会留在已初始化状态。
     *
     * @param context 应用上下文引用，用于存储各子系统的实例
     * @return bool 关键组件是否全部初始化成功
     * - true：所有关键组件初始化成功
     * - false：关键组件初始化失败（见错误日志）
     *
     * @note 非关键组件（如录像上传）失败不会导致返回 false
     * @see shutdown() 关闭函数
     */
    static bool initialize(AppContext& context);

    /**
     * @brief 关闭所有子系统
     *
     * 按逆序关闭所有子系统，确保：
     * - 停止接收新数据（上旅游管线）
     * - 处理完剩余数据
     * - 释放所有资源
     *
     * @param context 应用上下文引用，包含所有子系统的实例
     *
     * @note 无论初始化是否完整，shutdown 都会尝试关闭所有已初始化的组件
     * @see initialize() 初始化函数
     */
    static void shutdown(AppContext& context);

private:
    // -------------------------------------------------------------------------
    // MQTT 相关
    // -------------------------------------------------------------------------

    /**
     * @brief 初始化 MQTT 上报模块
     *
     * 从配置文件加载 MQTT 连接参数，建立与 broker 的连接。
     *
     * @param context 应用上下文
     * @param cfg_path 配置文件路径
     */
    static void initMqtt(AppContext& context, const std::string& cfg_path);

    // -------------------------------------------------------------------------
    // 录像上传相关
    // -------------------------------------------------------------------------

    /**
     * @brief 初始化录像上传模块
     *
     * 创建录像文件上传服务，负责将完成的录像上传到远程服务器。
     *
     * @param context 应用上下文
     * @param cfg_path 配置文件路径
     */
    static void initRecordingUploader(AppContext& context, const std::string& cfg_path);

    // -------------------------------------------------------------------------
    // 推理服务相关
    // -------------------------------------------------------------------------

    /**
     * @brief 初始化 NPU 推理服务
     *
     * 加载 Person/PPE/Fire 检测模型到 NPU，准备推理执行环境。
     *
     * @param context 应用上下文
     * @param cfg_path 配置文件路径
     */
    static void initInferenceService(AppContext& context, const std::string& cfg_path);

    // -------------------------------------------------------------------------
    // 调度器与 Worker 相关
    // -------------------------------------------------------------------------

    /**
     * @brief 初始化推理调度器和 NPU Worker
     *
     * 创建调度器和 Worker 实例，建立任务队列连接。
     *
     * @param context 应用上下文
     * @return bool 初始化是否成功
     */
    static bool initInferenceSchedulerAndWorker(AppContext& context);

    // -------------------------------------------------------------------------
    // 视频管线相关
    // -------------------------------------------------------------------------

    /**
     * @brief 初始化所有视频管线
     *
     * 按顺序初始化：
     * 1. 外部 RTSP 管线（5 路）
     * 2. IMX415 摄像头管线（1 路）
     * 3. 拼接推流管线（1 路）
     *
     * @param context 应用上下文
     * @param cfg_path 配置文件路径
     */
    static void initVideoPipelines(AppContext& context, const std::string& cfg_path);

    /**
     * @brief 初始化外部 RTSP 管线
     *
     * 创建 5 路 RTSP 流接收管线，连接到 Windows 主机的 RTSP 服务器。
     *
     * @param context 应用上下文
     * @param cfg_path 配置文件路径
     */
    static void initExternalRtspPipeline(AppContext& context, const std::string& cfg_path);

    /**
     * @brief 初始化 IMX415 摄像头管线
     *
     * 创建本地 V4L2 摄像头采集管线，从 IMX415 传感器获取视频。
     *
     * @param context 应用上下文
     * @param cfg_path 配置文件路径
     */
    static void initImx415Pipeline(AppContext& context, const std::string& cfg_path);

    /**
     * @brief 初始化拼接推流管线
     *
     * 创建 6 分屏拼接管线，将 6 路输入合并为 1 路 RTSP 流输出。
     *
     * @param context 应用上下文
     * @param cfg_path 配置文件路径
     */
    static void initMosaicPipeline(AppContext& context, const std::string& cfg_path);

    // -------------------------------------------------------------------------
    // 运维辅助
    // -------------------------------------------------------------------------

    /**
     * @brief 打印配置摘要
     *
     * 启动时格式化输出生效配置，便于快速排查配置问题。
     * 输出内容包括：
     * - MQTT 连接配置
     * - 视频源配置
     * - 推理参数
     * - NPU 温控阈值
     *
     * @param cfg_path 配置文件路径
     */
    static void printConfigSummary(const std::string& cfg_path);
};

#endif  // APP_APP_INITIALIZER_H_
