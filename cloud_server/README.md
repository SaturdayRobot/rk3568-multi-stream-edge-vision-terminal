# RK3568 OTA Cloud Server

统一的边缘终端远程 OTA 管理平台，整合 MQTT Broker + OTA 云端服务 + Web 管理界面。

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
- SHA256 校验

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
  -d '{"model_type": "fire", "filename": "fire_v2.rknn", "apply_mode": "hot_swap"}'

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
enabled = true
mqtt_broker = <服务器IP>
mqtt_port = 1883
device_id = rk3568_001

[device]
device_id = rk3568_001
```

## 服务管理

```bash
./start.sh start     # 启动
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

v1.0.0 - 2026-07-13
