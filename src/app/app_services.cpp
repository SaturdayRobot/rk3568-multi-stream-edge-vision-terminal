/**
 * @file app_services.cpp
 * @brief 应用程序服务初始化实现
 *
 * 负责各子系统的初始化配置：
 * - MQTT 上传服务
 * - 推理服务（Coco/PPE/Fire 模型）
 * - 推理调度器和 NPU Worker
 *
 * 配置加载：
 * - 从 sensors.ini 读取各子系统配置
 * - 支持相对路径解析（相对于配置文件目录）
 * - 模型路由配置（每帧运行哪些模型）
 */

#include "app/app_initializer.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <utility>

#include "config/ini_config.h"

namespace {

uint8_t parseModelMask(const std::string& value) {
    uint8_t mask = 0;
    std::stringstream stream(value);
    std::string token;
    while (std::getline(stream, token, ',')) {
        token.erase(std::remove_if(
            token.begin(), token.end(),
            [](unsigned char ch) { return std::isspace(ch) != 0; }),
            token.end());
        std::transform(
            token.begin(), token.end(), token.begin(),
            [](unsigned char ch) {
                return static_cast<char>(std::tolower(ch));
            });

        if (token == "coco" || token == "person" ||
            token == "cat" || token == "dog") {
            mask |= 1u << 0;
        } else if (token == "fire") {
            mask |= 1u << 1;
        } else if (token == "ppe") {
            mask |= 1u << 2;
        } else if (!token.empty()) {
            std::cerr << "[InferenceRoute] unknown model: " << token << '\n';
        }
    }
    return mask;
}

std::string resolveConfigAssetPath(
    const std::string& cfg_path,
    const std::string& configured_path) {
    if (configured_path.empty() ||
        std::filesystem::path(configured_path).is_absolute()) {
        return configured_path;
    }

    const std::filesystem::path configured(configured_path);
    const std::filesystem::path config_dir =
        std::filesystem::path(cfg_path).parent_path();
    const std::filesystem::path deploy_root = config_dir.parent_path();
    const std::array<std::filesystem::path, 3> candidates{{
        configured,
        config_dir / configured,
        deploy_root / configured,
    }};
    for (const auto& candidate : candidates) {
        std::error_code error;
        if (std::filesystem::is_regular_file(candidate, error)) {
            return candidate.lexically_normal().string();
        }
    }
    return configured_path;
}

}  // namespace

void AppInitializer::initMqtt(
    AppContext& context, const std::string& cfg_path) {
    context.mqtt_enabled = false;
    if (!network::MqttUploader::loadFromIni(cfg_path, context.mqtt_cfg) ||
        !context.mqtt_cfg.enable) {
        return;
    }

    if (context.mqtt_uploader.initialize(context.mqtt_cfg)) {
        context.mqtt_enabled = context.mqtt_uploader.enabledForRun();
        if (context.mqtt_enabled) {
            context.mqtt_uploader.start();
        } else {
            std::cerr << "MQTT uploader disabled for this run" << std::endl;
        }
    } else {
        std::cerr << "MQTT uploader init failed" << std::endl;
    }
}

void AppInitializer::initRecordingUploader(
    AppContext& context, const std::string& cfg_path) {
    IniConfig cfg;
    if (!cfg.load(cfg_path) || !cfg.getBool("record_upload", "enable", false)) {
        return;
    }

    recording::UploaderConfig uploader_cfg;
    uploader_cfg.cloud_endpoint = cfg.getString("record_upload", "endpoint", "");
    uploader_cfg.upload_path = cfg.getString(
        "record_upload", "upload_path", uploader_cfg.upload_path);
    uploader_cfg.device_id = cfg.getString("record_upload", "device_id", "");
    uploader_cfg.hmac_secret_file = cfg.getString(
        "record_upload", "hmac_secret_file", "");
    uploader_cfg.max_retries = cfg.getInt(
        "record_upload", "max_retries", uploader_cfg.max_retries);
    uploader_cfg.retry_delay_sec = cfg.getInt(
        "record_upload", "retry_delay_sec", uploader_cfg.retry_delay_sec);
    uploader_cfg.chunk_size_bytes = cfg.getInt(
        "record_upload", "chunk_size_bytes", uploader_cfg.chunk_size_bytes);
    uploader_cfg.connect_timeout_sec = cfg.getInt(
        "record_upload", "connect_timeout_sec", uploader_cfg.connect_timeout_sec);
    uploader_cfg.upload_timeout_sec = cfg.getInt(
        "record_upload", "upload_timeout_sec", uploader_cfg.upload_timeout_sec);
    uploader_cfg.max_pending_uploads = cfg.getInt(
        "record_upload", "max_pending_uploads", uploader_cfg.max_pending_uploads);
    uploader_cfg.max_file_size_mb = cfg.getInt(
        "record_upload", "max_file_size_mb", uploader_cfg.max_file_size_mb);

    auto uploader = std::make_shared<recording::RecordingUploader>(uploader_cfg);
    if (!uploader->configured()) {
        std::cerr << "[RecordingUpload] disabled: endpoint, device id, or credential path is invalid\n";
        return;
    }
    context.recording_uploader = std::move(uploader);
    std::cout << "[RecordingUpload] enabled for completed recordings; queue="
              << std::clamp(uploader_cfg.max_pending_uploads, 1, 64) << '\n';
}

void AppInitializer::initInferenceService(
    AppContext& context, const std::string& cfg_path) {
    IniConfig cfg;
    if (!cfg.load(cfg_path) ||
        !cfg.getBool("visible_inference", "enable", true)) {
        return;
    }

    pipeline::InferenceServiceConfig svc_cfg;
    svc_cfg.models[0] = {
        "coco",
        resolveConfigAssetPath(
            cfg_path,
            cfg.getString("visible_inference", "model_coco",
                          "../model/yolov8n_coco_int8.rknn")),
        resolveConfigAssetPath(
            cfg_path,
            cfg.getString("visible_inference", "label_coco",
                          "../model/labels/coco_trimmed.txt")),
        80,
        {{std::set<int>{0}, std::set<int>{0}}}
    };
    svc_cfg.models[1] = {
        "fire",
        resolveConfigAssetPath(
            cfg_path,
            cfg.getString("visible_inference", "model_fire",
                          "../model/yolov8n_fire_smoke_int8.rknn")),
        resolveConfigAssetPath(
            cfg_path,
            cfg.getString("visible_inference", "label_fire",
                          "../model/labels/fire_smoke_labels.txt")),
        2,
        {{std::set<int>{}, std::set<int>{}}}
    };
    svc_cfg.models[2] = {
        "ppe",
        resolveConfigAssetPath(
            cfg_path,
            cfg.getString("visible_inference", "model_ppe",
                          "../model/yolov8n_sh17_ppe_int8.rknn")),
        resolveConfigAssetPath(
            cfg_path,
            cfg.getString("visible_inference", "label_ppe",
                          "../model/labels/sh17_ppe_trimmed.txt")),
        17,
        {{std::set<int>{10, 15}, std::set<int>{10, 15}}}
    };

    svc_cfg.models[0].confidence_threshold = static_cast<float>(
        cfg.getDouble("visible_inference", "coco_confidence", 0.45));
    svc_cfg.models[0].nms_threshold = static_cast<float>(
        cfg.getDouble("visible_inference", "coco_nms_iou", 0.45));
    svc_cfg.models[1].confidence_threshold = static_cast<float>(
        cfg.getDouble("visible_inference", "fire_confidence", 0.40));
    svc_cfg.models[1].nms_threshold = static_cast<float>(
        cfg.getDouble("visible_inference", "fire_nms_iou", 0.45));
    svc_cfg.models[2].confidence_threshold = static_cast<float>(
        cfg.getDouble("visible_inference", "ppe_confidence", 0.40));
    svc_cfg.models[2].nms_threshold = static_cast<float>(
        cfg.getDouble("visible_inference", "ppe_nms_iou", 0.45));

    svc_cfg.policy_model_masks[0] = parseModelMask(
        cfg.getString(
            "visible_inference", "external_models", "coco,ppe"));
    svc_cfg.policy_model_masks[1] = parseModelMask(
        cfg.getString(
            "visible_inference", "imx415_models", "coco,ppe"));
    svc_cfg.policy_models_per_frame[0] = std::max(
        1, cfg.getInt(
               "visible_inference", "external_models_per_frame", 1));
    svc_cfg.policy_models_per_frame[1] = std::max(
        1, cfg.getInt(
               "visible_inference", "imx415_models_per_frame", 1));

    context.inference_service =
        std::make_shared<pipeline::InferenceService>();
    if (!context.inference_service->initialize(svc_cfg)) {
        std::cerr << "InferenceService init failed" << std::endl;
        context.inference_service.reset();
        return;
    }
    context.inference_service->setThermalManager(
        &context.thermal_manager);
}

bool AppInitializer::initInferenceSchedulerAndWorker(
    AppContext& context) {
    if (!context.inference_service ||
        !context.inference_service->isReady()) {
        std::cerr
            << "[Scheduler] InferenceService not ready; scheduler disabled\n";
        return false;
    }

    context.inference_scheduler =
        std::make_unique<pipeline::InferenceScheduler>();
    if (!context.inference_scheduler->start({})) {
        std::cerr << "[Scheduler] failed to start\n";
        context.inference_scheduler.reset();
        return false;
    }

    context.result_store = std::make_shared<pipeline::ResultStore>();
    auto rknn_executor =
        [svc = context.inference_service](
            pipeline::InferenceJob& job,
            detect_result_group_t& detections) -> bool {
            return svc && svc->executeJob(job, detections);
        };

    context.inference_worker =
        std::make_unique<pipeline::NpuInferenceWorker>();
    pipeline::NpuInferenceWorkerConfig worker_config;
    worker_config.maximum_idle_wait_ms = 20;
    if (!context.inference_worker->start(
            context.inference_scheduler.get(),
            context.result_store.get(),
            std::move(rknn_executor),
            worker_config)) {
        std::cerr << "[Scheduler] failed to start NPU worker\n";
        context.inference_worker.reset();
        context.inference_scheduler->stop();
        return false;
    }

    std::cout << "[Scheduler] started with capacity="
              << context.inference_scheduler->capacity() << '\n';
    return true;
}
