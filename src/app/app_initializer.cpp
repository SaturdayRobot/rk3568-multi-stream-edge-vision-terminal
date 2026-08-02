// =============================================================================
// app_initializer.cpp —— 应用初始化器实现
// 按依赖关系串联所有子系统：MQTT -> 推理服务 -> FrameHub -> 视频管线
// 初始化顺序绝对不能错乱：线程RT配置必须在创建线程之前，推理服务必须在管线之前
// =============================================================================

#include "app/app_initializer.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#include "config/ini_config.h"
#include "platform/runtime/thread_runtime.h"

namespace {

#ifndef RK_FEATURE_MODEL_OTA
#define RK_FEATURE_MODEL_OTA 0
#endif

bool configureModelOtaGate(
    AppContext& context,
    const std::string& cfg_path) {
    IniConfig cfg;
    if (!cfg.load(cfg_path)) {
        std::cerr << "[ModelOTA] cannot load feature configuration: "
                  << cfg_path << '\n';
        return false;
    }

    const bool requested = cfg.getBool("model_ota", "enable", false);
    constexpr bool compiled = RK_FEATURE_MODEL_OTA != 0;
    context.model_ota_gate_open = requested && compiled;

    if (requested && !compiled) {
        std::cerr
            << "[ModelOTA] configuration requested model OTA, but this binary "
               "was built without ENABLE_MODEL_OTA; refusing to start\n";
        return false;
    }

    std::cout << "[ModelOTA] compiled=" << (compiled ? "yes" : "no")
              << " configured=" << (requested ? "yes" : "no")
              << " gate=" << (context.model_ota_gate_open ? "open" : "closed")
              << '\n';
    if (context.model_ota_gate_open) {
        std::cout
            << "[ModelOTA] gate open; model replacement remains unavailable "
               "until signed staging, fixed-sample warm-up, health gating and "
               "atomic rollback are connected to InferenceService\n";
    }
    return true;
}

// =============================================================================
// 单次启动管线。重试策略与具体启动动作分离，调用处可以直接看到启动入口。
// =============================================================================
template<typename Pipeline>
bool pipeline_start(Pipeline& pipeline) {
    return pipeline->start();
}

// 首次启动失败后按指数退避重试：1s, 2s, 4s。
template<typename Pipeline>
bool retry(Pipeline& pipeline, const char* name,
           int max_retries = 3, int base_delay_ms = 1000) {
    for (int attempt = 1; attempt <= max_retries; ++attempt) {
        const int delay = base_delay_ms * (1 << (attempt - 1));
        std::cerr << "[" << name << "] retry " << attempt << '/' << max_retries
                  << " after " << delay << "ms\n";
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));

        if (pipeline_start(pipeline)) {
            std::cout << "[" << name << "] started successfully on retry "
                      << attempt << '\n';
            return true;
        }
    }
    std::cerr << "[" << name << "] failed to start after " << max_retries
              << " retries\n";
    return false;
}

// =============================================================================
// 外部 RTSP 配置节名称（INI 文件中每个 section 对应一路外部 RTSP 流，最多 5 路）
// =============================================================================
constexpr std::array<const char*, 5> EXTERNAL_RTSP_CONFIG_SECTIONS = {
    "video_source_external",    // Camera1 配置节
    "video_source_external_2",  // Camera2 配置节
    "video_source_external_3",  // Camera3 配置节
    "video_source_external_4",  // Camera4 配置节
    "video_source_external_5",  // Camera5 配置节
};


// =============================================================================
// publishDmaFrameToHub —— DMA帧发布至FrameHub（多路汇聚链路的核心粘合函数）
// =============================================================================
void publishDmaFrameToHub(AppContext& context,
                          pipeline::FrameSource source,
                          const pipeline::FrameHub::DmaFrame& frame,
                          std::chrono::system_clock::time_point ts,
                          int64_t capture_mono_ns,
                          const pipeline::FrameHub::FrameOverlay& overlay) {
    context.frame_hub->updateDma(source, frame, ts, capture_mono_ns, overlay);
}

// =============================================================================
// loadConfigPath —— 配置路径解析：环境变量 EDGE_SENSOR_CONFIG 优先，回退默认路径
// =============================================================================
std::string loadConfigPath() {
    const char* cfg_env = std::getenv("EDGE_SENSOR_CONFIG");
    if (cfg_env && *cfg_env) return cfg_env;

    for (const char* candidate : {"./config/sensors.ini", "../config/sensors.ini"}) {
        std::ifstream file(candidate);
        if (file.good()) return candidate;
    }
    return "./config/sensors.ini";
}

// =============================================================================
// readOneLine —— 读取文本文件第一行（用于读取 sysfs/procfs 单行值）
// =============================================================================
std::string readOneLine(const std::string& path) {
    std::ifstream file(path);
    if (!file.is_open()) return "";
    std::string line;
    std::getline(file, line);
    return line;
}

// =============================================================================
// parseCpuList —— 解析 CPU 列表字符串（如 "0-3,6,8-11"），去重排序后返回
// =============================================================================
std::vector<int> parseCpuList(const std::string& cpus) {
    std::vector<int> out;
    std::stringstream ss(cpus);
    std::string token;
    while (std::getline(ss, token, ',')) {
        token.erase(std::remove_if(token.begin(), token.end(), [](unsigned char c) {
            return std::isspace(c) != 0;
        }), token.end());
        if (token.empty()) continue;

        const auto dash = token.find('-');
        if (dash == std::string::npos) {
            try { out.push_back(std::stoi(token)); } catch (...) {}
            continue;
        }

        try {
            int begin = std::stoi(token.substr(0, dash));
            int end = std::stoi(token.substr(dash + 1));
            if (begin > end) std::swap(begin, end);
            for (int cpu = begin; cpu <= end; ++cpu) out.push_back(cpu);
        } catch (...) {}
    }

    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// =============================================================================
// isSubset —— 判断 child 是否为 parent 的子集（前提：两者已排序）
// =============================================================================
bool isSubset(const std::vector<int>& child, const std::vector<int>& parent) {
    return std::includes(parent.begin(), parent.end(), child.begin(), child.end());
}

// =============================================================================
// detectIsolatedCpus —— 探测内核隔离 CPU 列表
// =============================================================================
std::string detectIsolatedCpus() {
    std::string isolated = readOneLine("/sys/devices/system/cpu/isolated");
    if (!isolated.empty()) return isolated;

    const std::string cmdline = readOneLine("/proc/cmdline");
    const std::string key = "isolcpus=";
    const auto pos = cmdline.find(key);
    if (pos == std::string::npos) return "";

    const auto begin = pos + key.size();
    const auto end = cmdline.find(' ', begin);
    if (end == std::string::npos) return cmdline.substr(begin);
    return cmdline.substr(begin, end - begin);
}

// =============================================================================
// validateThreadRtEnvironment —— 校验 PREEMPT_RT 环境与 CPU 隔离配置
// =============================================================================
void validateThreadRtEnvironment(const std::string& cfg_path) {
    IniConfig cfg;
    if (!cfg.load(cfg_path)) return;

    if (!cfg.getBool("thread_rt", "enable", false)) return;

    const bool require_preempt_rt = cfg.getBool("thread_rt", "require_preempt_rt", false);
    const std::string process_cpus = cfg.getString(
        "thread_rt", "process_cpus", cfg.getString("thread_rt", "cpus", ""));

    const std::string realtime_flag = readOneLine("/sys/kernel/realtime");
    const bool preempt_rt = (!realtime_flag.empty() && realtime_flag[0] == '1');
    const std::string isolated_cpus = detectIsolatedCpus();

    bool pass = true;
    if (require_preempt_rt && !preempt_rt) {
        pass = false;
        std::cerr << "[RtCheck] WARN require_preempt_rt=true but /sys/kernel/realtime!=1" << std::endl;
    }

    if (isolated_cpus.empty()) {
        pass = false;
        std::cerr << "[RtCheck] WARN isolated cpu list not detected (isolcpus/nohz_full not set)" << std::endl;
    } else if (!process_cpus.empty()) {
        const auto process_set = parseCpuList(process_cpus);
        const auto isolated_set = parseCpuList(isolated_cpus);
        if (!process_set.empty() && !isolated_set.empty() && !isSubset(process_set, isolated_set)) {
            pass = false;
            std::cerr << "[RtCheck] WARN process_cpus=" << process_cpus
                      << " not fully in isolated cpus=" << isolated_cpus << std::endl;
        }
    }

    std::cout << "[RtCheck] status=" << (pass ? "PASS" : "WARN")
              << " preempt_rt=" << preempt_rt
              << " require_preempt_rt=" << require_preempt_rt
              << " process_cpus=" << process_cpus
              << " isolated_cpus=" << (isolated_cpus.empty() ? "<none>" : isolated_cpus)
              << std::endl;
}

// =============================================================================
// validateDefaultMosaicTopology —— 确认 Mosaic 所需的所有视频源管线均已启动
// =============================================================================
void validateDefaultMosaicTopology(const AppContext& context) {
    if (!context.mosaic_pipeline) {
        std::cerr << "[TopologyCheck] mosaic pipeline is not running" << std::endl;
        return;
    }

    std::vector<std::string> missing_sources;
    for (size_t i = 0; i < context.external_rtsp_pipelines.size(); ++i) {
        if (context.external_rtsp_cfgs[i].enable &&
            !context.external_rtsp_pipelines[i]) {
            missing_sources.push_back("camera" + std::to_string(i + 1));
        }
    }
    if (context.imx415_cfg.enable && !context.imx415_pipeline) missing_sources.push_back("imx415");

    if (missing_sources.empty()) {
        size_t expected_sources = context.imx415_cfg.enable ? 1 : 0;
        for (const auto& cfg : context.external_rtsp_cfgs) {
            if (cfg.enable) ++expected_sources;
        }
        std::cout << "[TopologyCheck] 2x3 mosaic topology ready: "
                  << expected_sources << "/6 source pipeline(s) are running" << std::endl;
        return;
    }

    std::cerr << "[TopologyCheck] upstream video pipelines are missing:";
    for (const auto& name : missing_sources) std::cerr << ' ' << name;
    std::cerr << std::endl;
}

// =============================================================================
// InferenceWriter —— 推理结果写入器
// 负责事件联动：通知 Mosaic 管线触发 OSD 叠加和事件录制
// =============================================================================
class InferenceWriter {
public:
    InferenceWriter(AppContext& context, int stream_id)
        : context_(context), stream_id_(stream_id) {}

    void operator()(const data_lifecycle::InferenceStats& stats) const {
        // ---- 事件联动：通知 Mosaic 管线 ----
        if (context_.mosaic_pipeline) {
            const int64_t mono_ns = stats.capture_mono_ns > 0
                ? stats.capture_mono_ns
                : std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch()).count();

            context_.mosaic_pipeline->updateDetection(
                recording::EventType::Person, stats.person_count > 0, mono_ns, stats.ts_ms, stream_id_);
            context_.mosaic_pipeline->updateDetection(
                recording::EventType::Cat, stats.cat_count > 0, mono_ns, stats.ts_ms, stream_id_);
            context_.mosaic_pipeline->updateDetection(
                recording::EventType::Dog, stats.dog_count > 0, mono_ns, stats.ts_ms, stream_id_);
            context_.mosaic_pipeline->updateDetection(
                recording::EventType::Fire, stats.fire_count > 0, mono_ns, stats.ts_ms, stream_id_);
            context_.mosaic_pipeline->updateDetection(
                recording::EventType::Smoke, stats.smoke_count > 0, mono_ns, stats.ts_ms, stream_id_);
            context_.mosaic_pipeline->updateDetection(
                recording::EventType::Ppe, stats.ppe_count > 0, mono_ns, stats.ts_ms, stream_id_);
        }

        // ---- MQTT 上报 ----
        if (context_.mqtt_enabled) {
            // 构建推理统计 JSON
            std::ostringstream oss;
            oss << "{";
            oss << "\"stream_id\":" << stats.stream_id << ",";
            oss << "\"person_count\":" << stats.person_count << ",";
            oss << "\"cat_count\":" << stats.cat_count << ",";
            oss << "\"dog_count\":" << stats.dog_count << ",";
            oss << "\"fire_count\":" << stats.fire_count << ",";
            oss << "\"smoke_count\":" << stats.smoke_count << ",";
            oss << "\"ppe_count\":" << stats.ppe_count << ",";
            oss << "\"infer_executed\":" << (stats.infer_executed ? 1 : 0) << ",";
            oss << "\"infer_skipped\":" << (stats.infer_skipped ? 1 : 0) << ",";
            oss << "\"infer_skip_reason\":\"" << stats.infer_skip_reason << "\",";
            oss << "\"ts_ms\":" << stats.ts_ms;
            oss << "}";

            // 发布到 MQTT
            context_.mqtt_uploader.publishInferenceStats(oss.str());
        }
    }

private:
    AppContext& context_;
    int stream_id_;
};

} // namespace

// =============================================================================
// AppInitializer::initialize —— 按依赖顺序串联所有模块
// 初始化顺序：
//   0. 线程RT配置 + NPU温控配置（必须在任何线程创建前完成）
//   1. MQTT 初始化
//   2. 全局共享推理服务（NPU模型加载，耗时最长）
//   3. FrameHub 帧汇聚中心
//   4. 各视频管线（依赖推理服务和FrameHub）
//   5. 拓扑完整性校验
//   6. 启动NPU温控监控线程
// =============================================================================
bool AppInitializer::initialize(AppContext& context) {
    const std::string cfg_path = loadConfigPath();

    // ---- 步骤 0：线程实时调度（必须在创建任何线程之前） ----
    utils::configureThreadRuntimeFromIni(cfg_path);
    utils::applyProcessRuntime("rk3568-main");
    validateThreadRtEnvironment(cfg_path);

    // ---- 步骤 0.1：NPU 温控初始化 ----
    utils::ThermalConfig thermal_cfg = context.thermal_manager.config();
    utils::NpuThermalManager::loadFromIni(cfg_path, thermal_cfg);
    context.thermal_manager.configure(thermal_cfg);

    // ---- 步骤 0.2：N12优化——启动时输出配置摘要便于运维排查 ----
    printConfigSummary(cfg_path);
    if (!configureModelOtaGate(context, cfg_path)) {
        return false;
    }

    // ---- 步骤 1：MQTT 上报服务 ----
    initMqtt(context, cfg_path);
    initRecordingUploader(context, cfg_path);

    // ---- 步骤 2：全局共享推理服务（加载三模型 RKNN 到 NPU） ----
    initInferenceService(context, cfg_path);

    // ---- 步骤 3：帧汇聚中心（多管线帧的中转站） ----
    context.frame_hub = std::make_shared<pipeline::FrameHub>();

    // ---- 步骤 3.1：调度器与 Worker ----
    initInferenceSchedulerAndWorker(context);

    // ---- 步骤 4：初始化各视频管线 ----
    initVideoPipelines(context, cfg_path);

    // ---- 步骤 5：拓扑完整性自检 ----
    validateDefaultMosaicTopology(context);

    // ---- 步骤 6：启动 NPU 温控监控（从 sysfs 读取温度） ----
    if (!context.thermal_manager.start()) {
        std::cerr << "[Thermal] monitor not started, fallback to non-thermal-aware runtime" << std::endl;
    }

    return true;
}

// =============================================================================
// AppInitializer::shutdown —— 按逆序优雅释放所有资源
// 关闭顺序与初始化严格相反：
//   先停下游（管线） -> 推理服务（管线依赖） -> 温控 -> MQTT
// =============================================================================
void AppInitializer::shutdown(AppContext& context) {
    // 先停最下游，确保不再有RGA任务读取采集DMA缓冲。
    if (context.mosaic_pipeline) context.mosaic_pipeline->stop();
    if (context.recording_uploader) {
        context.recording_uploader->stop();
        context.recording_uploader.reset();
    }
    // 再停生产者
    for (auto& pipeline : context.external_rtsp_pipelines) {
        if (pipeline) pipeline->stop();
    }
    if (context.imx415_pipeline) context.imx415_pipeline->stop();
    if (context.frame_hub) context.frame_hub->clear();

    // 停止调度器和 Worker
    if (context.inference_worker) {
        context.inference_worker->stop();
        context.inference_worker.reset();
    }
    if (context.inference_scheduler) {
        context.inference_scheduler->stop();
        context.inference_scheduler.reset();
    }

    // 共享推理服务必须在所有管线 stop 之后释放
    if (context.inference_service) {
        context.inference_service->shutdown();
        context.inference_service.reset();
    }

    context.thermal_manager.stop();

    // MQTT 关闭
    if (context.mqtt_enabled) context.mqtt_uploader.stop();
}

// =============================================================================
// AppInitializer::printConfigSummary —— N12优化：启动时输出配置摘要
// =============================================================================
void AppInitializer::printConfigSummary(const std::string& cfg_path) {
    IniConfig cfg;
    if (!cfg.load(cfg_path)) {
        std::cerr << "[ConfigSummary] Failed to load config: " << cfg_path << std::endl;
        return;
    }

    std::cout << "\n========== Config Summary (effective) ==========" << std::endl;
    std::cout << "  Config file : " << cfg_path << std::endl;

    for (size_t i = 0; i < EXTERNAL_RTSP_CONFIG_SECTIONS.size(); ++i) {
        const char* section = EXTERNAL_RTSP_CONFIG_SECTIONS[i];
        std::cout << "  [camera" << (i + 1) << "]       enable="
                  << cfg.getBool(section, "enable", false)
                  << "  url=" << cfg.getString(section, "url", "-") << std::endl;
    }
    std::cout << "  [imx415]        enable=" << cfg.getBool("video_source_imx415", "enable", false)
              << "  device=" << cfg.getString("video_source_imx415", "device", "-") << std::endl;

    std::cout << "  [inference]     visible=" << cfg.getBool("visible_inference", "enable", false)
              << "  external_models=" << cfg.getString("visible_inference", "external_models", "person")
              << "  imx415_models=" << cfg.getString("visible_inference", "imx415_models", "cat,dog")
              << std::endl;

    std::cout << "  [thermal]       enable=" << cfg.getBool("thermal", "enable", true)
              << "  light=" << cfg.getInt("thermal", "threshold_light", 65)
              << "  medium=" << cfg.getInt("thermal", "threshold_medium", 75)
              << "  heavy=" << cfg.getInt("thermal", "threshold_heavy", 85)
              << "  poll_ms=" << cfg.getInt("thermal", "poll_interval_ms", 2000)
              << std::endl;

    bool tls_insecure = cfg.getBool("mqtt", "tls_insecure", false);
    std::cout << "  [mqtt]          enable=" << cfg.getBool("mqtt", "enable", false)
              << "  tls=" << cfg.getBool("mqtt", "tls_enable", false)
              << "  tls_insecure=" << tls_insecure
              << "  local_missing_guard="
              << cfg.getBool("mqtt", "disable_when_local_broker_missing", true)
              << std::endl;
    if (tls_insecure) {
        std::cerr << "  ⚠ WARNING: mqtt.tls_insecure=true, vulnerable to MITM attacks!" << std::endl;
    }

    std::cout << "  [mosaic]        enable=" << cfg.getBool("mosaic_stream", "enable", false)
              << "  layout=" << cfg.getString("mosaic_stream", "input_mode", "grid_2x3")
              << "  output_url=" << cfg.getString("stream_output", "url", "") << std::endl;
    std::cout << "=================================================\n" << std::endl;
}

// =============================================================================
// initVideoPipelines —— 按依赖顺序初始化所有视频管线
// =============================================================================
void AppInitializer::initVideoPipelines(AppContext& context, const std::string& cfg_path) {
    initExternalRtspPipeline(context, cfg_path);
    initImx415Pipeline(context, cfg_path);
    initMosaicPipeline(context, cfg_path);
}

// =============================================================================
// initExternalRtspPipeline —— 初始化 5 路 Windows MediaMTX RTSP 拉流管线
// =============================================================================
void AppInitializer::initExternalRtspPipeline(AppContext& context, const std::string& cfg_path) {
    for (size_t i = 0; i < EXTERNAL_RTSP_CONFIG_SECTIONS.size(); ++i) {
        const auto stream_id = pipeline::streamIdFromExternalIndex(i);
        if (!stream_id) {
            std::cerr << "[Camera" << (i + 1)
                      << "] invalid stream identity; pipeline disabled\n";
            continue;
        }

        pipeline::VisibleRtspPipelineConfig external_cfg;
        if (!pipeline::VisibleRtspPipeline::loadFromIni(
                cfg_path, external_cfg, EXTERNAL_RTSP_CONFIG_SECTIONS[i])) {
            std::cerr << "[Camera" << (i + 1) << "] failed to load configuration\n";
            continue;
        }
        if (!external_cfg.enable) continue;

        context.external_rtsp_cfgs[i] = external_cfg;

        auto& stream_pipeline = context.external_rtsp_pipelines[i];
        stream_pipeline = std::make_unique<pipeline::VisibleRtspPipeline>(external_cfg);
        if (context.inference_service) {
            stream_pipeline->setInferenceService(context.inference_service.get());
        }
        if (context.inference_scheduler && context.result_store) {
            stream_pipeline->setInferenceSchedulerAndResultStore(
                context.inference_scheduler.get(), context.result_store.get());
        }

        const pipeline::FrameSource frame_source =
            pipeline::externalRtspFrameSource(i);
        const int stream_id_value = static_cast<int>(pipeline::stableStreamValue(*stream_id));
        stream_pipeline->setStreamId(*stream_id);
        stream_pipeline->setInferenceCallback(InferenceWriter(context, stream_id_value));
        stream_pipeline->setFrameCallback(
            [&context, frame_source](
                const pipeline::FrameHub::DmaFrame& frame,
                std::chrono::system_clock::time_point ts,
                int64_t mono_ns,
                const pipeline::FrameHub::FrameOverlay& overlay) {
                publishDmaFrameToHub(
                    context, frame_source, frame, ts, mono_ns, overlay);
            });

        const std::string pipeline_name = "Camera" + std::to_string(i + 1);
        const bool started = pipeline_start(stream_pipeline) ||
            retry(stream_pipeline, pipeline_name.c_str());
        if (!started) {
            stream_pipeline.reset();
        }
    }
}

// =============================================================================
// initImx415Pipeline —— 初始化 IMX415 V4L2 摄像头管线
// =============================================================================
void AppInitializer::initImx415Pipeline(AppContext& context, const std::string& cfg_path) {
    pipeline::V4l2CameraConfig config;
    if (!pipeline::V4l2CameraPipeline::loadFromIni(cfg_path, config) || !config.enable) {
        std::cout << "[IMX415] disabled placeholder; set video_source_imx415.enable=true after selecting the V4L2 node\n";
        return;
    }

    context.imx415_cfg = config;
    context.imx415_pipeline = std::make_unique<pipeline::V4l2CameraPipeline>(config);

    context.imx415_pipeline->setInferenceService(context.inference_service.get());
    if (context.inference_scheduler && context.result_store) {
        context.imx415_pipeline->setInferenceSchedulerAndResultStore(
            context.inference_scheduler.get(), context.result_store.get());
    }
    context.imx415_pipeline->setInferenceCallback(
        InferenceWriter(context, static_cast<int>(pipeline::stableStreamValue(pipeline::StreamId::Imx415))));
    context.imx415_pipeline->setFrameCallback(
        [&context](const pipeline::FrameHub::DmaFrame& frame, std::chrono::system_clock::time_point ts,
                   int64_t mono_ns, const pipeline::FrameHub::FrameOverlay& overlay) {
            publishDmaFrameToHub(context, pipeline::FrameSource::Imx415, frame, ts, mono_ns, overlay);
        });

    if (!pipeline_start(context.imx415_pipeline) &&
        !retry(context.imx415_pipeline, "IMX415", 1, 1000)) {
        context.imx415_pipeline.reset();
    }
}

// =============================================================================
// initMosaicPipeline —— 初始化多路拼接推流管线
// =============================================================================
void AppInitializer::initMosaicPipeline(AppContext& context, const std::string& cfg_path) {
    pipeline::MosaicStreamConfig mosaic_cfg;
    if (!pipeline::MosaicStreamPipeline::loadFromIni(cfg_path, mosaic_cfg) || !mosaic_cfg.enable) return;

    context.mosaic_cfg = mosaic_cfg;
    context.mosaic_pipeline = std::make_unique<pipeline::MosaicStreamPipeline>(mosaic_cfg, context.frame_hub);
    if (context.recording_uploader) {
        context.mosaic_pipeline->setRecordingUploader(context.recording_uploader);
    }

    if (!pipeline_start(context.mosaic_pipeline) &&
        !retry(context.mosaic_pipeline, "Mosaic")) {
        context.mosaic_pipeline.reset();
    }
}
