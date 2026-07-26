# 远程 OTA 与运维手册

本文档说明 RK3568 六路视频 AI 巡检终端的远程运维能力，包括 MQTT 命令通道、配置/模型/标签 OTA、诊断收集和回滚机制。

## 1. 系统组成

### 1.1 组件与职责

| 组件 | 位置 | 职责 |
|------|------|------|
| Web 控制台 | `cloud_server/www/` | 设备、状态、命令和包管理界面 |
| REST API | `cloud_server/server.py` | 设备注册、命令编排、包 CRUD 和批量操作 |
| MQTT Broker | Mosquitto | 设备命令、状态、遥测、事件和 OTA 结果总线 |
| 包仓库 | `cloud_server/data/packages/` | `models/configs/apps/labels` 文件与 SHA256 |
| 远程代理 | `MQTTCommandListener` | 板端订阅、重连、状态上报和消息分发 |
| 命令路由 | `CommandHandler` | 解析命令、调度管理器、响应进度与结果 |
| OTA 管理器 | `ConfigManager`、`ModelManager`、`LabelManager` | 校验、备份、安装、版本信息和回滚 |
| 诊断收集 | `DiagnosticsCollector` | 系统、日志、配置、指标打包和数量保留 |

### 1.2 网络拓扑

```
┌─────────────────────────────────────────────────────────────────────────────┐
│                              运维客户端                                      │
│  浏览器 / 自动化脚本                                                         │
└─────────────────────────────────────────────────────────────────────────────┘
                                    │ HTTP REST / Web
                                    ▼
┌─────────────────────────────────────────────────────────────────────────────┐
│                            云端运维服务                                      │
│  Nginx :80 → Gunicorn/Flask API                                             │
│    ├─ 设备、在线状态、遥测和命令历史                                         │
│    ├─ 配置、模型、标签、应用包仓库及 SHA256                                  │
│    └─ 单设备/批量命令                                                        │
│                                                                             │
│  Mosquitto :1883                                                             │
│    ├─ 下行：devices/{device_id}/command、config                             │
│    └─ 上行：status、telemetry、events、command/response、ota/*              │
└─────────────────────────────────────────────────────────────────────────────┘
                                    │ MQTT 命令/状态 + HTTP(S) 大文件下载
                                    ▼
┌─────────────────────────────────────────────────────────────────────────────┐
│                           RK3568 板端                                        │
│                                                                             │
│  MQTTCommandListener → CommandHandler                                       │
│    ├─ ConfigManager：校验、备份、更新、版本记录和回滚                       │
│    ├─ ModelManager：下载、SHA256、备份、切换和回滚                          │
│    ├─ LabelManager：标签解析、更新、备份和回滚                              │
│    ├─ DiagnosticsCollector：日志、配置、指标和系统信息打包                  │
│    └─ 服务重启、设备重启、状态与设备信息查询                                │
│                                                                             │
│  视频流与运维消息使用不同协议和端口：                                        │
│  - RTSP/WebRTC：媒体传输                                                    │
│  - MQTT/HTTP：控制、遥测和 OTA                                              │
└─────────────────────────────────────────────────────────────────────────────┘
```

## 2. MQTT Topic 设计

### 2.1 Topic 列表

| 方向 | Topic | 用途 |
|------|-------|------|
| 云端 → 板端 | `devices/{device_id}/command` | 通用远程命令 |
| 云端 → 板端 | `devices/{device_id}/config` | 配置下发入口 |
| 板端 → 云端 | `devices/{device_id}/status` | 在线状态、版本和配置哈希；retain |
| 板端 → 云端 | `devices/{device_id}/telemetry` | 运行遥测 |
| 板端 → 云端 | `devices/{device_id}/events` | 告警/业务事件 |
| 板端 → 云端 | `devices/{device_id}/command/response` | 命令接收或执行响应 |
| 板端 → 云端 | `devices/{device_id}/ota/progress/{cmd_id}` | OTA 执行进度 |
| 板端 → 云端 | `devices/{device_id}/ota/result/{cmd_id}` | OTA 最终结果 |

### 2.2 命令消息格式

```json
{
  "cmd_id": "cmd_0123456789ab",
  "cmd_type": "config_update",
  "timestamp": 1784800000000,
  "priority": "normal",
  "timeout_ms": 300000,
  "payload": {
    "version": "1.1.0",
    "content": "[device]\ndevice_id=rk3568_node_001\n",
    "sha256": "<64位SHA256>"
  }
}
```

### 2.3 已实现的命令

| 命令 | 说明 | 状态 |
|------|------|------|
| `config_update` | 配置更新 | ✓ 已实现 |
| `config_get` | 获取当前配置 | ✓ 已实现 |
| `config_rollback` | 配置回滚 | ✓ 已实现 |
| `model_update` | 模型更新 | ✓ 已实现 |
| `model_rollback` | 模型回滚 | ✓ 已实现 |
| `model_get_info` | 获取模型信息 | ✓ 已实现 |
| `label_update` | 标签更新 | ✓ 已实现 |
| `restart_service` | 重启主服务 | ✓ 已实现 |
| `reboot_device` | 重启设备 | ✓ 已实现 |
| `get_status` | 获取状态 | ✓ 已实现 |
| `get_device_info` | 获取设备信息 | ✓ 已实现 |
| `collect_diagnostics` | 收集诊断包 | ✓ 已实现 |
| `config_validate` | 验证配置 | △ 部分实现 |
| `app_upgrade` | 应用升级 | △ 接口预留 |
| `app_check_update` | 检查应用更新 | △ 接口预留 |
| `app_get_version` | 获取应用版本 | △ 接口预留 |
| `factory_reset` | 恢复出厂 | △ 接口预留 |

## 3. REST API

### 3.1 API 端点

| 方法 | 路径 | 用途 |
|------|------|------|
| `GET` | `/api/status` | 云端服务与 MQTT 状态 |
| `GET/POST` | `/api/devices` | 设备列表/注册 |
| `GET` | `/api/devices/{device_id}` | 设备详情 |
| `POST/GET` | `/api/devices/{device_id}/commands` | 通用命令下发/历史 |
| `GET` | `/api/commands/{cmd_id}/wait` | 等待 OTA 结果 |
| `GET` | `/api/packages?type=model` | 包列表 |
| `POST/GET/DELETE` | `/api/packages/{type}/{filename}` | 包上传、下载和删除 |
| `POST` | `/api/devices/{device_id}/config-update` | 配置更新 |
| `POST` | `/api/devices/{device_id}/model-update` | 模型更新 |
| `POST` | `/api/devices/{device_id}/label-update` | 标签更新 |
| `POST` | `/api/devices/{device_id}/restart` | 重启主服务 |
| `POST` | `/api/devices/{device_id}/reboot` | 重启设备 |
| `POST` | `/api/devices/{device_id}/diagnostics` | 收集诊断包 |
| `POST` | `/api/batch/commands` | 多设备批量命令 |

### 3.2 设备注册

```bash
curl -X POST http://192.168.137.1/api/devices \
  -H 'Content-Type: application/json' \
  -d '{"device_id":"rk3568_node_001","info":{"site_id":"site_001","fw_version":"1.0.0"}}'
```

### 3.3 上传模型包

```bash
curl -X POST \
  http://192.168.137.1/api/packages/model/yolov8n_fire_smoke_v2.rknn \
  --data-binary @model/yolov8n_fire_smoke_int8.rknn
```

服务器返回文件大小和 SHA256。

### 3.4 下发模型更新

```bash
curl -X POST \
  http://192.168.137.1/api/devices/rk3568_node_001/model-update \
  -H 'Content-Type: application/json' \
  -d '{
    "model_type":"fire",
    "url":"http://192.168.137.1/api/packages/model/yolov8n_fire_smoke_v2.rknn",
    "sha256":"<上传接口返回的SHA256>",
    "apply_mode":"restart",
    "manifest":{"name":"fire","version":"2.0.0","target_platform":"rk3568"}
  }'
```

### 3.5 配置更新

```bash
curl -X POST \
  http://192.168.137.1/api/devices/rk3568_node_001/config-update \
  -H 'Content-Type: application/json' \
  -d '{
    "version":"1.1.0",
    "apply_mode":"restart",
    "content":"[device]\ndevice_id = rk3568_node_001\nsite_id = site_001\n"
  }'
```

### 3.6 标签更新

```bash
curl -X POST \
  http://192.168.137.1/api/devices/rk3568_node_001/label-update \
  -H 'Content-Type: application/json' \
  -d '{
    "model_type":"fire",
    "labels":[
      {"id":0,"name":"fire","chinese":"火焰"},
      {"id":1,"name":"smoke","chinese":"烟雾"}
    ]
  }'
```

### 3.7 状态与诊断

```bash
# 获取状态
curl -X POST http://192.168.137.1/api/devices/rk3568_node_001/commands \
  -H 'Content-Type: application/json' \
  -d '{"cmd_type":"get_status","payload":{}}'

# 收集诊断包
curl -X POST \
  http://192.168.137.1/api/devices/rk3568_node_001/diagnostics
```

## 4. OTA 更新流程

### 4.1 完整流程

```
┌─────────────────────────────────────────────────────────────────────────────┐
│                           OTA 更新流程                                       │
├─────────────────────────────────────────────────────────────────────────────┤
│                                                                             │
│  1. 上传包 → 服务器计算 SHA256                                              │
│            ↓                                                                │
│  2. 下发 cmd_id/URL/SHA256 → 板端 MQTTCommandListener                       │
│            ↓                                                                │
│  3. 下载到 staging 目录 → 校验 SHA256                                       │
│            ↓                                                                │
│  4. 备份当前版本                                                            │
│            ↓                                                                │
│  5. 安装（替换/重启）                                                       │
│            ↓                                                                │
│  6. MQTT 上报 progress/result → 云端记录命令结果                            │
│            ↓                                                                │
│  7. 成功：完成                                                              │
│     失败：执行 rollback                                                     │
│                                                                             │
└─────────────────────────────────────────────────────────────────────────────┘
```

### 4.2 OTA 类型说明

| 类型 | 说明 | 备份 | 回滚 |
|------|------|------|------|
| 配置 OTA | 更新 sensors.ini | 保留最近 5 份 | 按版本恢复 |
| 模型 OTA | 更新 .rknn 文件 | `.backup` 备份 | 按模型类型恢复 |
| 标签 OTA | 更新 label 文件 | 备份现有标签 | 恢复备份 |
| 应用 OTA | 固件整包升级 | 版本目录切换 | 恢复上一版本 |

### 4.3 apply_mode 选项

| 模式 | 说明 | 适用场景 |
|------|------|----------|
| `restart` | 更新后重启服务生效 | 配置、大部分模型 |
| `hot_swap` | 热加载，无需重启 | 需要 RKNN 热重绑定 |

**注意**：`hot_swap` 需要完成 ModelManager 与 InferenceService 的热重绑定接入。

## 5. 配置边界

### 5.1 远程模块依赖

远程模块使用 `openssl/sha.h`、`libcrypto` 和 `nlohmann/json.hpp`。
这些必须是 Debian 11/aarch64 目标依赖，不能误用 WSL 的 amd64 头文件和库。

### 5.2 配置示例

```ini
[remote]
enable = true
host = 192.168.137.1
port = 1883
device_id = rk3568_node_001
client_id = rk3568_remote_rk3568_node_001
qos = 1
keepalive = 60
status_report_interval_sec = 30
telemetry_report_interval_sec = 60
tls_enable = false
ca_file =
cert_file =
key_file =
tls_insecure = false
```

### 5.3 业务数据与远程命令分离

| 客户端 | 用途 | Topic |
|--------|------|-------|
| 现有 MQTT 上传器 | 业务数据上报 | 使用 `[mqtt]` 配置 |
| MQTTCommandListener | 远程命令通道 | `devices/{device_id}/...` |

两者可以共用 Broker，也可以按安全域拆分。

## 6. 完整远程版本接入清单

### 6.1 必要步骤

远程模块已有独立实现，但当前默认视频入口未实例化。把控制面正式接入主服务时需要完成：

| 步骤 | 说明 |
|------|------|
| 1 | 为目标 sysroot 补齐 aarch64 OpenSSL、`libcrypto` 和 nlohmann-json 开发文件 |
| 2 | 从配置文件加载独立远程 Broker、设备 ID、QoS、TLS、证书和上报周期 |
| 3 | 在 `InferenceService` 和 FrameHub 初始化完成后创建并启动 `RemoteManager` |
| 4 | 将活动 `InferenceService` 注入 `ModelManager`，实现 RKNN 模型切换 |
| 5 | 绑定 `restart_service` 和 `reboot_device` 回调 |
| 6 | MQTT 发布回调必须保留调用方给出的原 Topic |
| 7 | 统一云端包类型和下载 URL，确保板端收到绝对可达的 HTTP(S) 地址 |
| 8 | 补齐应用 OTA/配置验证处理器，以及命令幂等、超时、重放保护 |
| 9 | 依次验证故障注入场景 |

### 6.2 构建选项

```bash
cmake -S . -B build-aarch64-remote \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/rk3568-debian11.cmake \
  -DRK3568_SDK_ROOT=/home/saturday/rk3568_linux_sdk \
  -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_SQLITE=ON \
  -DENABLE_MQTT=ON \
  -DENABLE_REMOTE_MANAGEMENT=ON
```

## 7. 验收测试

### 7.1 云端健康检查

```bash
curl -s http://192.168.137.1/api/status
mosquitto_sub -h 192.168.137.1 \
  -t 'devices/rk3568_node_001/#' -v
```

### 7.2 验收顺序

1. 板端上线后，`status` retained 消息和 Web 设备状态可见
2. 下发 `get_device_info`、`get_status`，确认 `command/response` 返回相同 `cmd_id`
3. 下发一份无业务影响的配置，确认 SHA256、备份、版本记录和 `requires_restart`
4. 执行配置回滚并比较文件哈希
5. 上传测试模型，故意使用错误 SHA256，确认安装被拒绝且当前模型未变化
6. 生成诊断包，确认日志、配置、指标和设备信息可解压
7. 断开云端 Broker，确认视频、推理、录像和 SQLite 继续运行；恢复后远程代理重新连接
8. 最后在可维护窗口验证服务重启和整机重启命令

## 8. 生产安全要求

### 8.1 必做项

| 要求 | 说明 |
|------|------|
| MQTT 认证 | 禁止匿名访问，按设备设置用户名/证书和 Topic ACL |
| Web/API 认证 | 增加 HTTPS、身份认证、RBAC、审计日志和请求速率限制 |
| MQTT TLS | 启用 TLS 并验证服务端 CA |
| 私钥权限 | 限制私钥为服务账户可读 |
| 命令签名 | OTA manifest/命令必须增加数字签名验证 |
| 命令校验 | 校验 `device_id`、时间戳、随机数和 `cmd_id`，拒绝过期或重复命令 |
| URL 校验 | 大文件只允许来自可信 HTTPS 域名，禁止直接拼接未验证 URL |
| 升级检查 | OTA 前检查磁盘空间、电源状态和当前告警 |

### 8.2 当前限制

示例 `cloud_server/config/mosquitto.conf` 使用 `allow_anonymous true`，只能用于隔离实验网。生产部署必须先配置账户、ACL 和 TLS。

## 9. 日常运维检查

### 9.1 云端检查

```bash
cd "$HOME/RK3568_workspace/cloud_server"
./start.sh status
./start.sh logs
curl -s http://127.0.0.1/api/status
mosquitto_sub -h 127.0.0.1 -t 'devices/+/status' -v
mosquitto_sub -h 127.0.0.1 -t 'devices/+/ota/#' -v
```

### 9.2 板端检查

```bash
systemctl status rk_video_ai mosquitto --no-pager
journalctl -u rk_video_ai.service -b -n 200 --no-pager
find /userdata/rk3568_inspection_terminal/diagnostics \
  -maxdepth 1 -type f -printf '%TY-%Tm-%Td %TH:%TM %s %p\n'
```

## 10. 相关文档

- [README.md](../README.md) - 项目概述与快速开始
- [ARCHITECTURE.md](ARCHITECTURE.md) - 系统架构详解
- [DEPLOYMENT.md](DEPLOYMENT.md) - 完整部署手册
- [OPERATION.md](OPERATION.md) - 运维与监控
- [REMOTE_OTA_MANAGEMENT_PLAN.md](REMOTE_OTA_MANAGEMENT_PLAN.md) - 远程 OTA 管理计划
