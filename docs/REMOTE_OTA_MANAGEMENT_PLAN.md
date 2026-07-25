# RK3568 边缘 AI 终端远程 OTA 与管理功能方案手册

版本：v1.0  
日期：2026-07-13  
项目路径：`/home/saturday/RK3568_workspace`

---

## 一、方案概述

### 1.1 目标

为 RK3568 双路视频 AI 巡检终端实现完整的远程 OTA（Over-The-Air）升级与设备管理功能，支持：

- 远程更改模型（.rknn 文件）
- 远程更改标签配置（label 文件）
- 远程更改采集配置（视频源、帧率、分辨率）
- 远程更改传输配置（MQTT、RTSP）
- 远程更改推理参数（阈值、ROI、规则）
- 远程固件/应用升级
- 远程配置下发与回滚

### 1.2 架构概览

```
┌─────────────────────────────────────────────────────────────────────┐
│                        云端管理平台                                  │
│  ┌──────────┐  ┌──────────┐  ┌──────────┐  ┌──────────┐            │
│  │ 设备管理  │  │ 固件仓库  │  │ 模型仓库  │  │ 配置管理  │            │
│  └────┬─────┘  └────┬─────┘  └────┬─────┘  └────┬─────┘            │
│       │             │             │             │                   │
│       └─────────────┴──────┬──────┴─────────────┘                   │
│                            │                                        │
│                     ┌──────┴──────┐                                │
│                     │   OTA API   │                                │
│                     │  (REST/gRPC) │                                │
│                     └──────┬──────┘                                │
└────────────────────────────┼────────────────────────────────────────┘
                             │
                    ┌────────┴────────┐
                    │     网络层      │
                    │ MQTT / HTTPS    │
                    └────────┬────────┘
                             │
┌────────────────────────────┼────────────────────────────────────────┐
│                     RK3568 终端                                   │
│  ┌──────────────┐  ┌──────┴──────┐  ┌──────────────┐             │
│  │  OTA Client  │◄─►│ Config Mgr │◄─►│  MQTT Agent  │             │
│  └──────┬───────┘  └──────┬──────┘  └──────────────┘             │
│         │                 │                                        │
│  ┌──────┴───────┐  ┌──────┴──────┐  ┌──────────────┐             │
│  │ Update Engine│  │  sensors.ini│  │ Model Manager│             │
│  │  (应用/模型)  │  │   动态配置   │  │  (.rknn)    │             │
│  └──────────────┘  └─────────────┘  └──────────────┘             │
└─────────────────────────────────────────────────────────────────────┘
```

### 1.3 功能清单

| 功能模块 | 优先级 | 说明 |
|----------|--------|------|
| MQTT 命令通道 | P0 | 接收云端指令 |
| 配置 OTA | P0 | 远程更改 sensors.ini |
| 模型 OTA | P0 | 远程更新 .rknn 模型文件 |
| 标签 OTA | P0 | 远程更新 label 文件 |
| 应用 OTA | P1 | 远程升级主程序 |
| 设备状态上报 | P1 | 定期上报健康状态 |
| 配置回滚 | P2 | 支持配置版本回退 |
| 灰度发布 | P2 | 支持按批次升级 |

---

## 二、网络通信设计

### 2.1 MQTT 命令通道

利用现有的 MQTT 上报通道，增加**云端下发命令**功能。

#### 2.1.1 MQTT Topic 结构

```
# 设备 -> 云端（发布）
devices/{device_id}/status        # 设备状态上报
devices/{device_id}/telemetry     # 指标数据
devices/{device_id}/events        # 事件上报
devices/{device_id}/ota/result    # OTA 结果上报

# 云端 -> 设备（订阅）
devices/{device_id}/command       # 下发命令
devices/{device_id}/config       # 配置下发
devices/{device_id}/ota/package   # OTA 包下载链接
```

#### 2.1.2 命令消息格式

```json
{
  "cmd_id": "uuid-命令唯一ID",
  "cmd_type": "config_update | model_update | label_update | app_upgrade | restart | reboot",
  "timestamp": 1720886400000,
  "payload": {
    // 根据 cmd_type 不同，内容不同
  },
  "checksum": "sha256:...",
  "priority": "high | normal | low"
}
```

#### 2.1.3 设备状态上报格式

```json
{
  "device_id": "rk3568_node_001",
  "timestamp": 1720886400000,
  "uptime_sec": 123456,
  "version": {
    "app": "1.0.0",
    "firmware": "1.0.0",
    "models": {
      "coco": "2026.07.01",
      "fire": "2026.06.15",
      "ppe": "2026.06.20"
    }
  },
  "health": {
    "overall": "OK",
    "imx415": "online",
    "rtsp_input": "connected",
    "npu": "normal",
    "temperature": 58.5,
    "disk_space_mb": 2048,
    "memory_mb": 512
  },
  "config": {
    "hash": "sha256:当前配置的hash"
  },
  "network": {
    "mqtt_connected": true,
    "signal_strength": -65
  }
}
```

### 2.2 HTTPS 备份通道（可选）

对于大文件传输（固件、模型），建议使用 HTTPS 下载：

```
# 云端先通过 MQTT 发送下载链接
{
  "cmd_type": "model_update",
  "payload": {
    "url": "https://cdn.example.com/models/fire_v2.rknn",
    "sha256": "abc123...",
    "version": "2026.07.13"
  }
}

# 设备下载完成后通过 MQTT 上报结果
{
  "cmd_id": "...",
  "result": "success | failed",
  "error": "错误信息（失败时）"
}
```

---

## 三、配置 OTA 方案

### 3.1 配置管理架构

```
┌─────────────────────────────────────────────────────────────────┐
│                      云端配置管理中心                             │
│                                                                 │
│   配置模板 A  │  配置模板 B  │  设备专属配置                      │
│        │           │              │                              │
│        └───────────┴──────┬────────┘                              │
│                           │                                       │
│                    配置版本管理                                   │
│                    (1.0 → 1.1 → 1.2)                              │
│                           │                                       │
│                    SHA256 校验                                   │
└───────────────────────────┼─────────────────────────────────────┘
                            │
                    MQTT / HTTPS 下发
                            │
┌───────────────────────────┼─────────────────────────────────────┐
│                    RK3568 终端                                   │
│                           │                                       │
│  ┌────────────────────────┴────────────────────────┐            │
│  │              ConfigManager 类                    │            │
│  │                                                │            │
│  │  - 下载新配置                                  │            │
│  │  - SHA256 校验                                │            │
│  │  - 语法校验 (sensors.ini)                      │            │
│  │  - 备份当前配置                                │            │
│  │  - 应用新配置                                  │            │
│  │  - 失败回滚                                    │            │
│  │  - 结果上报                                    │            │
│  └────────────────────────────────────────────────┘            │
└─────────────────────────────────────────────────────────────────┘
```

### 3.2 配置命令格式

```json
{
  "cmd_type": "config_update",
  "payload": {
    "config": {
      "sensors.ini": "[base64编码的内容]",
      // 或
      "url": "https://cdn.example.com/configs/sensors_v2.ini",
      "sha256": "..."
    },
    "backup": true,
    "validate_only": false,
    "apply_mode": "immediate | restart"
  }
}
```

### 3.3 ConfigManager 实现

```cpp
// include/remote/config_manager.h
#pragma once

#include <string>
#include <functional>
#include <nlohmann/json.hpp>

class ConfigManager {
public:
    using ProgressCallback = std::function<void(int percent, const std::string& status)>;
    using ResultCallback = std::function<void(bool success, const std::string& message)>;

    struct ConfigResult {
        bool success;
        std::string message;
        std::string backup_path;
        std::string applied_version;
    };

    // 初始化
    bool initialize(const std::string& config_dir);

    // 应用新配置
    void applyConfig(const nlohmann::json& cmd, ProgressCallback on_progress, ResultCallback on_result);

    // 回滚到上一个版本
    bool rollback();

    // 获取当前配置哈希
    std::string getCurrentConfigHash() const;

    // 校验配置语法
    bool validateConfig(const std::string& config_path) const;

    // 获取配置版本历史
    std::vector<std::string> getConfigVersions() const;

private:
    bool downloadConfig(const std::string& url, std::string& output_path);
    bool verifyChecksum(const std::string& file_path, const std::string& expected_hash);
    bool backupCurrentConfig();
    bool applyConfigToFile(const std::string& new_config_path);
    void notifyResult(bool success, const std::string& message);

    std::string config_dir_;
    std::string current_config_path_;
    std::vector<std::string> backup_paths_;
    std::mutex mutex_;
};
```

### 3.4 sensors.ini 分区设计

建议将 sensors.ini 按功能分区，便于远程更新部分配置：

```ini
# ============ 基础配置（不建议远程修改）============
[system]
device_name = RK3568_Node_001
log_level = INFO
log_dir = /userdata/logs

# ============ 视频源配置（可远程更新）============
[video_source_external]
enabled = true
uri = rtsp://192.168.1.100:8554/stream
pull_interval_ms = 10
loader_max_ready_depth = 8
loader_max_delay_us = 100000

[video_source_imx415]
enabled = true
v4l2_device = /dev/video0
width = 1920
height = 1080
fps = 25

# ============ 推理配置（可远程更新）============
[inference]
enabled = true
skip_frames = 1

[inference_thresholds]
fire_confidence = 0.55
smoke_confidence = 0.50
ppe_helmet_confidence = 0.60
person_confidence = 0.70

[inference_roi]
fire_roi = 0,0,1920,1080
ppe_roi = 200,100,1720,980

# ============ 视频流配置（可远程更新）============
[mosaic_stream]
enabled = true
fps = 25
rtsp_packet_queue_size = 6

# ============ MQTT 配置（可远程更新）============
[remote]
mqtt_broker = mqtt://cloud.example.com:1883
mqtt_topic_prefix = devices/rk3568_node_001
mqtt_heartbeat_interval_sec = 30
ota_enabled = true

# ============ 事件配置（可远程更新）============
[events]
enabled = true
min_confidence = 0.55
cooldown_sec = 30
record_duration_sec = 30
```

### 3.5 配置更新流程

```
┌──────────┐     ┌──────────┐     ┌──────────┐     ┌──────────┐
│  云端    │     │ 设备接收  │     │ 校验备份  │     │ 应用配置  │
│ 下发配置  │────►│ 命令      │────►│          │────►│          │
└──────────┘     └──────────┘     └──────────┘     └──────────┘
                                            │              │
                                            │              ▼
┌──────────┐     ┌──────────┐     ┌──────────┐     ┌──────────┐
│ 成功/失败 │     │ 状态上报  │     │ 验证语法  │     │ 重启生效  │
│ 结果      │◄────│          │◄────│          │◄────│(如需)     │
└──────────┘     └──────────┘     └──────────┘     └──────────┘
```

---

## 四、模型 OTA 方案

### 4.1 模型管理架构

```
┌─────────────────────────────────────────────────────────────────┐
│                       模型仓库（云端）                           │
│                                                                 │
│   yolov8n_coco_v1.rknn  │  yolov8n_coco_v2.rknn  │  ...        │
│   manifest.json          │  manifest.json          │            │
│   sha256.txt             │  sha256.txt             │            │
└─────────────────────────────────────────────────────────────────┘
                              │
                              ▼
                    ┌──────────────────┐
                    │  下载模型文件     │
                    │  校验 SHA256     │
                    │  校验目标平台    │
                    └────────┬─────────┘
                             │
                    ┌────────┴────────┐
                    │   RK3568 终端    │
                    │                 │
                    │  /userdata/models│
                    │  ├── coco.rknn   │
                    │  ├── fire.rknn   │
                    │  └── ppe.rknn    │
                    │                 │
                    │  ModelManager   │
                    └─────────────────┘
```

### 4.2 模型 Manifest 格式

```json
{
  "name": "fire_smoke",
  "display_name": "火焰烟雾检测模型",
  "version": "2026.07.13",
  "file": "yolov8n_fire_smoke_20260713.rknn",
  "sha256": "a1b2c3d4e5f6...",
  "target_platform": "rk3568",
  "rknn_runtime_version": ">=2.3.0",
  "input": {
    "size": [640, 640],
    "format": "RGB",
    "normalize": {
      "mean": [0.0, 0.0, 0.0],
      "std": [255.0, 255.0, 255.0]
    }
  },
  "output": {
    "classes": ["smoke", "fire"],
    "labels_file": "fire_labels.txt"
  },
  "labels": [
    {"id": 0, "name": "smoke", "chinese": "烟雾"},
    {"id": 1, "name": "fire", "chinese": "火焰"}
  ],
  "min_confidence": 0.55,
  "changelog": "优化烟雾检测灵敏度",
  "release_date": "2026-07-13",
  "deprecated": false
}
```

### 4.3 模型更新命令格式

```json
{
  "cmd_type": "model_update",
  "payload": {
    "model_type": "fire | coco | ppe",
    "version": "2026.07.13",
    "url": "https://cdn.example.com/models/fire_v20260713.rknn",
    "sha256": "a1b2c3d4e5f6...",
    "manifest": { ... },
    "backup": true,
    "apply_mode": "hot_swap | restart"
  }
}
```

### 4.4 ModelManager 实现

```cpp
// include/remote/model_manager.h
#pragma once

#include <string>
#include <memory>
#include <functional>
#include <nlohmann/json.hpp>

class InferenceService; // 前向声明

class ModelManager {
public:
    using ProgressCallback = std::function<void(int percent, const std::string& status)>;
    using ResultCallback = std::function<void(bool success, const std::string& message)>;

    struct ModelInfo {
        std::string name;
        std::string version;
        std::string file_path;
        std::string sha256;
        std::string labels_file;
        bool is_loaded;
        int64_t loaded_time;
    };

    ModelManager(const std::string& model_dir, InferenceService* inference);
    ~ModelManager();

    // 初始化，加载现有模型信息
    bool initialize();

    // 下载并更新模型
    void updateModel(const nlohmann::json& cmd, ProgressCallback on_progress, ResultCallback on_result);

    // 热切换模型（不重启服务）
    bool hotSwapModel(const std::string& model_type, const std::string& new_model_path);

    // 获取所有模型信息
    std::vector<ModelInfo> getAllModels() const;

    // 获取指定模型信息
    ModelInfo getModelInfo(const std::string& model_type) const;

    // 回滚模型
    bool rollbackModel(const std::string& model_type);

    // 验证模型文件
    bool validateModel(const std::string& model_path, const std::string& expected_sha256);

private:
    bool downloadModel(const std::string& url, const std::string& output_path);
    bool verifyChecksum(const std::string& file_path, const std::string& expected_sha256);
    bool backupModel(const std::string& model_type);
    bool loadModelToInference(const std::string& model_path);
    bool unloadModel(const std::string& model_type);

    std::string model_dir_;
    InferenceService* inference_;
    std::map<std::string, ModelInfo> models_;
    std::map<std::string, std::string> backup_paths_;
    mutable std::mutex mutex_;
};
```

### 4.5 模型目录结构

```
/userdata/rk3568_inspection_terminal/
├── models/
│   ├── coco/
│   │   ├── yolov8n_coco.rknn          # 当前使用
│   │   ├── yolov8n_coco_v1.rknn       # 历史版本
│   │   ├── labels.txt
│   │   └── manifest.json
│   ├── fire/
│   │   ├── yolov8n_fire_smoke.rknn
│   │   ├── yolov8n_fire_smoke_v1.rknn
│   │   ├── labels.txt
│   │   └── manifest.json
│   └── ppe/
│       ├── yolov8n_sh17_ppe.rknn
│       ├── labels.txt
│       └── manifest.json
└── config/
    └── sensors.ini
```

---

## 五、标签 OTA 方案

### 5.1 标签文件格式

```txt
# fire_labels.txt
smoke
fire

# ppe_labels.txt
helmet
vest
gloves
boots
```

### 5.2 标签更新命令格式

```json
{
  "cmd_type": "label_update",
  "payload": {
    "model_type": "fire",
    "labels": [
      {"id": 0, "name": "smoke", "chinese": "烟雾"},
      {"id": 1, "name": "fire", "chinese": "火焰"}
    ],
    "labels_text": "smoke\nfire"
  }
}
```

### 5.3 标签更新流程

```
1. 云端下发标签配置
2. 设备更新 labels.txt 文件
3. 如果推理服务需要重新加载标签，更新 InferenceService
4. 结果上报云端
```

---

## 六、应用 OTA 方案

### 6.1 应用包结构

```
rk3568_app_v1.2.0/
├── app.tar.gz                      # 主程序包
├── app.tar.gz.sha256              # 校验文件
├── manifest.json                  # 包清单
├── pre_install.sh                 # 安装前脚本（可选）
├── post_install.sh                # 安装后脚本（可选）
└── rollback.sh                    # 回滚脚本（自动生成）
```

### 6.2 Manifest 格式

```json
{
  "version": "1.2.0",
  "previous_version": "1.1.0",
  "package_size": 15728640,
  "sha256": "abc123...",
  "target_platform": "rk3568",
  "os_version": ">=5.10",
  "min_free_space_mb": 500,
  "pre_install_check": [
    "check_disk_space",
    "check_dependencies"
  ],
  "pre_install_script": "pre_install.sh",
  "post_install_script": "post_install.sh",
  "rollback_script": "rollback.sh",
  "changelog": [
    "1. 新增配置 OTA 功能",
    "2. 优化低延迟性能",
    "3. 修复内存泄漏问题"
  ],
  "release_date": "2026-07-13",
  "mandatory": false
}
```

### 6.3 应用更新命令格式

```json
{
  "cmd_type": "app_upgrade",
  "payload": {
    "version": "1.2.0",
    "url": "https://cdn.example.com/releases/v1.2.0/app.tar.gz",
    "sha256": "abc123...",
    "manifest": { ... },
    "mandatory": false,
    "maintenance_window": {
      "start_hour": 2,
      "end_hour": 5
    }
  }
}
```

### 6.4 AppUpdater 实现

```cpp
// include/remote/app_updater.h
#pragma once

#include <string>
#include <functional>
#include <nlohmann/json.hpp>

class AppUpdater {
public:
    using ProgressCallback = std::function<void(int percent, const std::string& status)>;
    using ResultCallback = std::function<void(bool success, const std::string& message)>;

    AppUpdater(const std::string& app_dir);
    ~AppUpdater();

    // 检查更新
    nlohmann::json checkForUpdate(const std::string& update_server_url);

    // 执行更新
    void performUpdate(const nlohmann::json& cmd, ProgressCallback on_progress, ResultCallback on_result);

    // 获取当前版本
    std::string getCurrentVersion() const;

    // 获取更新历史
    std::vector<std::string> getUpdateHistory() const;

private:
    bool downloadPackage(const std::string& url, ProgressCallback on_progress);
    bool verifyPackage(const std::string& package_path, const std::string& expected_sha256);
    bool backupCurrentApp();
    bool extractPackage(const std::string& package_path);
    bool runPreInstallScript();
    bool runPostInstallScript();
    void scheduleRollback();

    std::string app_dir_;
    std::string update_staging_dir_;
    std::string rollback_script_path_;
    mutable std::mutex mutex_;
};
```

---

## 七、命令处理器设计

### 7.1 命令类型枚举

```cpp
// include/remote/command_types.h
#pragma once

#include <string>

enum class RemoteCommandType {
    // 配置管理
    CONFIG_UPDATE,           // 配置更新
    CONFIG_GET,              // 获取当前配置
    CONFIG_ROLLBACK,         // 配置回滚

    // 模型管理
    MODEL_UPDATE,            // 模型更新
    MODEL_ROLLBACK,          // 模型回滚

    // 标签管理
    LABEL_UPDATE,            // 标签更新

    // 应用管理
    APP_UPGRADE,             // 应用升级
    APP_CHECK_UPDATE,        // 检查更新

    // 系统管理
    RESTART_SERVICE,         // 重启服务
    REBOOT_DEVICE,           // 重启设备
    FACTORY_RESET,           // 恢复出厂设置

    // 诊断
    COLLECT_DIAGNOSTICS,     // 收集诊断包
    GET_DEVICE_INFO,         // 获取设备信息

    UNKNOWN
};
```

### 7.2 CommandHandler 实现

```cpp
// include/remote/command_handler.h
#pragma once

#include "command_types.h"
#include "config_manager.h"
#include "model_manager.h"
#include "app_updater.h"
#include <nlohmann/json.hpp>
#include <functional>

class CommandHandler {
public:
    using ResponseCallback = std::function<void(const nlohmann::json& response)>;

    CommandHandler(ConfigManager* config_mgr, ModelManager* model_mgr, AppUpdater* app_updater);
    ~CommandHandler();

    // 处理命令
    void handleCommand(const nlohmann::json& command, ResponseCallback on_response);

    // 设置 MQTT 上报回调
    void setMqttPublishCallback(std::function<void(const std::string& topic, const std::string& payload)> callback);

private:
    void handleConfigUpdate(const nlohmann::json& payload, ResponseCallback on_response);
    void handleModelUpdate(const nlohmann::json& payload, ResponseCallback on_response);
    void handleLabelUpdate(const nlohmann::json& payload, ResponseCallback on_response);
    void handleAppUpgrade(const nlohmann::json& payload, ResponseCallback on_response);
    void handleRestartService(const nlohmann::json& payload, ResponseCallback on_response);
    void handleRebootDevice(const nlohmann::json& payload, ResponseCallback on_response);
    void handleCollectDiagnostics(const nlohmann::json& payload, ResponseCallback on_response);

    void sendProgress(const std::string& cmd_id, int percent, const std::string& status);
    void sendResult(const std::string& cmd_id, bool success, const std::string& message);

    RemoteCommandType parseCommandType(const std::string& cmd_type);

    ConfigManager* config_mgr_;
    ModelManager* model_mgr_;
    AppUpdater* app_updater_;
    std::function<void(const std::string& topic, const std::string& payload)> mqtt_publish_;
};
```

---

## 八、MQTT 集成

### 8.1 MQTTCommandListener 实现

```cpp
// include/remote/mqtt_command_listener.h
#pragma once

#include "command_handler.h"
#include <mqtt_client_cpp.h>
#include <memory>

class MQTTCommandListener {
public:
    MQTTCommandListener(
        const std::string& broker_url,
        const std::string& device_id,
        CommandHandler* cmd_handler
    );
    ~MQTTCommandListener();

    // 启动监听
    bool start();

    // 停止监听
    void stop();

    // 发送状态上报
    void publishStatus(const nlohmann::json& status);
    void publishTelemetry(const nlohmann::json& telemetry);
    void publishEvent(const nlohmann::json& event);
    void publishOTAResult(const nlohmann::json& result);

private:
    void onMessage(const std::string& topic, const std::string& payload);
    void setupSubscriptions();

    std::string broker_url_;
    std::string device_id_;
    std::string command_topic_;
    std::string config_topic_;
    CommandHandler* cmd_handler_;
    std::shared_ptr<mqtt::async_client> mqtt_client_;
    std::atomic<bool> running_;
};
```

### 8.2 MQTT 配置扩展

```ini
# config/sensors.ini 扩展
[remote]
enabled = true
mqtt_broker = mqtt://cloud.example.com:1883
mqtt_username = device_token
mqtt_password = your_password
mqtt_client_id = rk3568_node_001
mqtt_keep_alive_sec = 60
mqtt_qos = 1

# OTA 配置
ota_enabled = true
ota_check_interval_min = 60
ota_auto_download = true
ota_update_server = https://ota.example.com/api

# 命令通道
command_topic = devices/{device_id}/command
config_topic = devices/{device_id}/config
status_topic = devices/{device_id}/status
```

---

## 九、安全设计

### 9.1 传输安全

| 层级 | 方案 | 说明 |
|------|------|------|
| MQTT | TLS/SSL | 使用 mqtts:// |
| HTTPS | TLS 1.3 | 下载固件/模型 |
| API | OAuth 2.0 / JWT | 云端 API 认证 |

### 9.2 校验机制

```cpp
// 所有 OTA 包必须通过以下校验
struct OTAPackageValidation {
    bool checkSHA256(const std::string& file, const std::string& expected_hash);
    bool checkSignature(const std::string& file, const std::string& signature, const std::string& public_key);
    bool checkPlatform(const std::string& manifest, const std::string& target_platform);
    bool checkVersion(const std::string& manifest, const std::string& current_version);
    bool checkDiskSpace(const std::string& manifest);
};
```

### 9.3 设备认证

每台设备使用唯一的设备证书或 Token：

```cpp
// 设备凭证存储
struct DeviceCredentials {
    std::string device_id;          // 设备唯一ID
    std::string device_token;       // 设备Token
    std::string ca_cert;            // CA证书
    std::string client_cert;         // 客户端证书
    std::string private_key;         // 私钥（加密存储）
};

// 存储位置：/userdata/.credentials/device_creds.enc
```

### 9.4 敏感数据保护

```cpp
// 需要加密存储的配置项
const std::vector<std::string> kSensitiveFields = {
    "mqtt_password",
    "api_key",
    "device_token",
    "cloud_credentials"
};

// 加密方式：AES-256-GCM
// 密钥由设备唯一ID和硬件指纹派生
```

---

## 十、回滚机制

### 10.1 配置回滚

```
配置更新流程:
1. 备份当前配置 → /userdata/config/backup/v1.0_config_timestamp
2. 应用新配置 → /userdata/config/sensors.ini
3. 验证配置有效性
4. 失败时: 还原备份配置

回滚命令:
{
  "cmd_type": "config_rollback",
  "payload": {
    "target_version": "v1.0"
  }
}
```

### 10.2 模型回滚

```
模型更新流程:
1. 备份当前模型 → /userdata/models/fire/backup/
2. 下载并校验新模型
3. 热切换或重启应用
4. 失败时: 还原备份模型

每个模型保留最近 2 个历史版本
```

### 10.3 应用回滚

```
应用更新流程:
1. 执行 pre_install.sh 检查
2. 备份当前应用 → /userdata/app/backup/v1.1.0/
3. 下载新版本 → /userdata/app/staging/
4. 执行安装脚本
5. 验证安装
6. 失败时: 执行 rollback.sh

自动回滚触发条件:
- 安装后 5 分钟内服务崩溃超过 3 次
- 关键依赖缺失
- 启动超时（30秒内未就绪）
```

---

## 十一、灰度发布

### 11.1 灰度策略

```json
{
  "cmd_type": "app_upgrade",
  "payload": {
    "version": "1.2.0",
    "rollout": {
      "strategy": "percentage | device_group | region",
      "value": 10,  // 10% 设备先升级
      "device_groups": ["beta_testers", "premium"],
      "regions": ["us-east-1"],
      "batch_size": 5,
      "batch_interval_min": 30,
      "auto_pause_on_failure": true,
      "failure_threshold_percent": 20
    }
  }
}
```

### 11.2 升级状态跟踪

```json
{
  "upgrade_id": "uuid",
  "version": "1.2.0",
  "status": "in_progress | paused | completed | rolled_back",
  "total_devices": 100,
  "progress": {
    "downloaded": 50,
    "installed": 30,
    "failed": 2,
    "skipped": 0
  },
  "failures": [
    {
      "device_id": "node_042",
      "error": "disk_space_insufficient",
      "timestamp": "..."
    }
  ]
}
```

---

## 十二、目录结构规划

```
/userdata/rk3568_inspection_terminal/
├── app/
│   ├── current/                    # 当前运行版本
│   │   ├── rk_video_ai
│   │   ├── lib/*.so
│   │   └── scripts/
│   └── backup/                     # 备份版本
│       └── v1.1.0/
│           ├── rk_video_ai
│           └── scripts/
├── models/
│   ├── coco/
│   │   ├── yolov8n_coco.rknn
│   │   ├── labels.txt
│   │   └── manifest.json
│   ├── fire/
│   │   ├── yolov8n_fire_smoke.rknn
│   │   ├── labels.txt
│   │   └── manifest.json
│   └── ppe/
│       ├── yolov8n_sh17_ppe.rknn
│       ├── labels.txt
│       └── manifest.json
├── config/
│   ├── sensors.ini                 # 当前配置
│   ├── sensors.ini.bak            # 备份配置
│   └── backup/
│       └── sensors_v1.0_20260713.ini
├── staging/                        # OTA 临时目录
│   ├── models/
│   ├── configs/
│   └── apps/
├── logs/
│   ├── app.log
│   ├── ota.log
│   └── events/
├── recordings/                     # 事件录像
│   └── YYYY/MM/DD/
├── diagnostics/                    # 诊断包
├── credentials/                   # 凭证（权限 600）
│   └── device_creds.enc
└── data/
    ├── events.db                  # 事件数据库
    └── telemetry.db               # 遥测数据
```

---

## 十三、实施步骤

### 阶段一：基础框架（1周）

1. **MQTT 命令通道**
   - 扩展 mqtt_uploader.cpp 支持命令订阅
   - 实现 CommandHandler 类
   - 实现命令分发逻辑

2. **配置 OTA**
   - 实现 ConfigManager 类
   - 实现配置备份/回滚
   - 实现配置校验

### 阶段二：模型 OTA（1周）

3. **模型管理**
   - 实现 ModelManager 类
   - 实现模型下载/校验
   - 实现热切换机制

4. **标签管理**
   - 实现标签文件更新
   - 动态重载标签

### 阶段三：应用 OTA（1周）

5. **应用升级**
   - 实现 AppUpdater 类
   - 实现安装脚本机制
   - 实现自动回滚

6. **安全加固**
   - 添加 SHA256 校验
   - 添加证书认证

### 阶段四：高级功能（1周）

7. **灰度发布**
   - 云端支持灰度策略
   - 设备端支持升级状态上报

8. **诊断工具**
   - 实现诊断包收集
   - 实现远程日志获取

---

## 十四、API 接口定义（云端）

### 14.1 设备注册

```
POST /api/v1/devices/register
Body: {
  "device_id": "rk3568_node_001",
  "hardware_id": "...",
  "firmware_version": "1.0.0",
  "capabilities": ["config_ota", "model_ota", "app_upgrade"]
}
Response: {
  "device_token": "...",
  "provisioning_complete": true
}
```

### 14.2 心跳上报

```
POST /api/v1/devices/{device_id}/telemetry
Headers: Authorization: Bearer {device_token}
Body: { ...status json... }
```

### 14.3 命令下发

```
POST /api/v1/devices/{device_id}/commands
Headers: Authorization: Bearer {admin_token}
Body: { ...command json... }
Response: {
  "cmd_id": "uuid",
  "status": "queued"
}
```

### 14.4 OTA 包管理

```
GET  /api/v1/ota/packages?type=model&platform=rk3568
POST /api/v1/ota/packages/upload
GET  /api/v1/ota/packages/{package_id}
DELETE /api/v1/ota/packages/{package_id}
```

---

## 十五、测试用例

### 15.1 配置 OTA 测试

| 用例 | 步骤 | 预期结果 |
|------|------|----------|
| 正常配置更新 | 下发新配置 | 配置生效，服务正常 |
| 配置回滚 | 更新后回滚 | 恢复原配置 |
| 无效配置 | 下发语法错误配置 | 拒绝更新，上报错误 |
| 部分更新 | 只更新 [inference] | 其他配置不变 |

### 15.2 模型 OTA 测试

| 用例 | 步骤 | 预期结果 |
|------|------|----------|
| 正常模型更新 | 下发新模型 | 模型切换成功 |
| 热切换 | 推理中更新模型 | 推理不中断 |
| 校验失败 | SHA256 不匹配 | 拒绝安装 |
| 模型回滚 | 更新后回滚 | 恢复原模型 |

### 15.3 应用 OTA 测试

| 用例 | 步骤 | 预期结果 |
|------|------|----------|
| 正常升级 | 下发新版本 | 升级成功，服务重启 |
| 升级失败 | 下载中断 | 自动回滚 |
| 启动失败回滚 | 新版本无法启动 | 自动回滚旧版本 |

---

## 十六、监控与告警

### 16.1 OTA 监控指标

```json
{
  "ota_metrics": {
    "config_updates_total": 15,
    "config_updates_success": 14,
    "config_updates_failed": 1,
    "model_updates_total": 8,
    "model_updates_success": 8,
    "app_upgrades_total": 3,
    "app_upgrades_success": 3,
    "avg_download_time_sec": 45,
    "avg_install_time_sec": 10
  }
}
```

### 16.2 OTA 告警规则

| 告警 | 条件 | 严重级别 |
|------|------|----------|
| 升级失败率过高 | 同一版本失败率 > 20% | HIGH |
| 设备 OTA 超时 | 24h 内未完成升级 | MEDIUM |
| 磁盘空间不足 | 可用空间 < 200MB | HIGH |
| 模型加载失败 | 连续 3 次加载失败 | CRITICAL |

---

## 十七、附录

### 17.1 文件路径常量

```cpp
// include/remote/paths.h
#pragma once

#include <string>

namespace RemotePaths {
    constexpr const char* kAppDir = "/userdata/rk3568_inspection_terminal";
    constexpr const char* kModelsDir = "/userdata/rk3568_inspection_terminal/models";
    constexpr const char* kConfigDir = "/userdata/rk3568_inspection_terminal/config";
    constexpr const char* kStagingDir = "/userdata/rk3568_inspection_terminal/staging";
    constexpr const char* kBackupDir = "/userdata/rk3568_inspection_terminal/backup";
    constexpr const char* kCredentialsDir = "/userdata/rk3568_inspection_terminal/credentials";
    constexpr const char* kDiagnosticsDir = "/userdata/rk3568_inspection_terminal/diagnostics";
    constexpr const char* kConfigFile = "/userdata/rk3568_inspection_terminal/config/sensors.ini";
}
```

### 17.2 错误码定义

```cpp
// include/remote/error_codes.h
#pragma once

enum class OTAErrorCode {
    SUCCESS = 0,
    
    // 下载错误 (1000-1999)
    DOWNLOAD_FAILED = 1001,
    DOWNLOAD_TIMEOUT = 1002,
    NETWORK_UNAVAILABLE = 1003,
    
    // 校验错误 (2000-2999)
    CHECKSUM_MISMATCH = 2001,
    SIGNATURE_INVALID = 2002,
    PLATFORM_MISMATCH = 2003,
    VERSION_INVALID = 2004,
    
    // 安装错误 (3000-3999)
    DISK_SPACE_INSUFFICIENT = 3001,
    INSTALL_SCRIPT_FAILED = 3002,
    BACKUP_FAILED = 3003,
    ROLLBACK_FAILED = 3004,
    
    // 运行错误 (4000-4999)
    SERVICE_RESTART_FAILED = 4001,
    MODEL_LOAD_FAILED = 4002,
    CONFIG_PARSE_FAILED = 4003,
    
    // 权限错误 (5000-5999)
    PERMISSION_DENIED = 5001,
    CREDENTIAL_EXPIRED = 5002
};
```

---

*文档版本：v1.0*  
*创建日期：2026-07-13*  
*维护者：开发团队*
