# RK3568 OTA Cloud Server

统一的边缘终端远程 OTA 管理平台，整合 MQTT Broker + OTA 云端服务 + Web 管理界面。

完整的生产部署、签名包、板端代理、回滚和远程指标说明见
[`docs/remote_ops/OTA_AND_REMOTE_MONITORING_USER_GUIDE.md`](../docs/remote_ops/OTA_AND_REMOTE_MONITORING_USER_GUIDE.md)。
本页仅保留开发入口；未通过 `/api/healthz` 生产门禁时不得用于量产。

## 目录结构

```
cloud_server/
├── server.py           # 主服务器程序
├── start.sh           # 启动脚本
├── config/
│   └── mosquitto.conf # Mosquitto 配置
├── www/
│   └── index.html     # Web 管理界面
├── data/
│   ├── devices.json   # 设备数据库
│   ├── commands.json  # 命令历史
│   └── packages/      # OTA 包存储
│       ├── models/    # 模型文件
│       ├── configs/   # 配置文件
│       ├── apps/      # 应用包
│       └── labels/    # 标签文件
└── logs/
    └── server.log     # 服务器日志
```

## 快速启动

```bash
cd cloud_server
./start.sh start
```

## 访问

- **Web 管理界面**: http://localhost:5000
- **API 端点**: http://localhost:5000/api

## Web 管理界面使用

登录后先在“设备态势”确认目标设备在线。只有远程代理在线的设备才能执行配置、模型、标签和应用
下发；仅遥测接入的设备只能查看状态和录像。

“版本通道”用于文件入库，入库不会自动下发。云端会保存文件、计算 SHA256、生成 manifest，
并在配置了 `RK3568_OTA_SIGNING_PRIVATE_KEY` 时显示 `signed`。应用和模型下发必须选择
已签名包。

| 通道 | 上传文件 | 用途 |
|------|----------|------|
| 模型 | `.rknn` | 单个 RKNN 模型文件。下发时选择 `coco`、`ppe` 或 `fire`。 |
| 配置 | `.ini` / `.json` | 通常为 `sensors.ini`；当前配置下发主要通过“配置下发”文本框提交完整内容。 |
| 应用 | `.tar.gz` | `scripts/wsl/build_ota_package.sh` 生成的 OTA 应用包。 |
| 标签 | `.txt` / `.json` | 一行一个标签的文本文件或 JSON 标签文件。 |

应用包不要使用普通部署包。先准备发布根目录，再打包：

```bash
scripts/wsl/build_ota_package.sh \
  --root staging-rk3568/userdata/rk3568_inspection_terminal \
  --version 1.1.0 \
  --output deploy/rk3568-app-1.1.0.tar.gz
```

版本号和文件名只使用字母、数字、点、下划线和短横线。高风险下发需要填写不少于 8 个字符的原因，
可填写工单号，结果在命令历史和审计中查看。

## 功能

### 1. 设备管理
- 设备列表与状态监控
- 设备详情查看
- 在线/离线状态

### 2. 远程命令
- 配置更新 (config_update)
- 模型更新 (model_update)
- 标签更新 (label_update)
- 服务重启 (restart_service)
- 设备重启 (reboot_device)
- 诊断包收集 (collect_diagnostics)

### 3. OTA 包管理
- 上传模型文件 (.rknn)
- 上传配置文件 (.ini, .json)
- 上传应用包 (.tar.gz, .bin)
- SHA256、RSA-SHA256 分离签名、健康门控和自动回滚
- 未签名应用/模型包禁止下发

### 4. REST API

#### 设备操作
```bash
# 获取设备列表
curl http://localhost:5000/api/devices

# 发送配置更新
curl -X POST http://localhost:5000/api/devices/rk3568_001/config-update \
  -H "Content-Type: application/json" \
  -d '{"content": "[device]\nconfig_version=1.1", "version": "1.1"}'

# 发送模型更新
curl -X POST http://localhost:5000/api/devices/rk3568_001/model-update \
  -H "Content-Type: application/json" \
  -d '{"model_type": "fire", "filename": "fire_v2.rknn", "apply_mode": "restart"}'

# 重启服务
curl -X POST http://localhost:5000/api/devices/rk3568_001/restart

# 重启设备
curl -X POST http://localhost:5000/api/devices/rk3568_001/reboot
```

#### OTA 包操作
```bash
# 列出包
curl http://localhost:5000/api/packages

# 上传模型
curl -X POST http://localhost:5000/api/packages/models/fire_v2.rknn \
  --data-binary @fire_v2.rknn

# 下载包
curl -O http://localhost:5000/api/packages/models/fire_v2.rknn
```

## MQTT Topic 结构

```
# 设备 -> 云端
devices/{device_id}/status        # 设备状态
devices/{device_id}/telemetry     # 遥测数据
devices/{device_id}/ota/result    # OTA 结果
devices/{device_id}/command/response  # 命令响应

# 云端 -> 设备
devices/{device_id}/command       # 下发命令
devices/{device_id}/config       # 配置下发
```

## 板端配置

板端 `sensors.ini` 配置：

```ini
[remote]
enable = true
security_mode = production
host = ops.example.internal
port = 8883
username = rk3568_001
password_file = /userdata/rk3568_edge_agent/credentials/mqtt_password
tls_enable = true
ca_file = /userdata/rk3568_edge_agent/credentials/ca.crt
allow_anonymous = false

[device]
device_id = rk3568_001
```

## 服务管理

```bash
./start.sh start     # 启动 WSL 实验室服务（自动读取已配置凭据）
./start.sh production # 生产模式（Nginx + Gunicorn）
./start.sh stop      # 停止
./start.sh restart   # 重启
./start.sh status    # 状态
```

## 获取 WSL IP

```bash
hostname -I | awk '{print $1}'
```

用于配置板端 MQTT 连接地址。

## 版本

v1.1.0 - 2026-07-31
