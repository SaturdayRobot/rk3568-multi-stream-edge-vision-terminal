# RK3568 边缘终端 - 云端一体化管理平台方案

**版本**: v1.0  
**日期**: 2026-07-14  
**项目路径**: `/home/saturday/RK3568_workspace`

---

## 一、现状分析

### 1.1 板端连接机制

**板端随程序启动后自动连接服务端**，流程如下：

```
┌─────────────────────────────────────────────────────────────────────┐
│                        RK3568 板端启动                               │
│                                                                     │
│  1. 读取 sensors.ini 中的 MQTT 配置                                 │
│     - mqtt.enable = true/false                                      │
│     - mqtt.host = 服务端地址                                        │
│     - mqtt.port = 1883 (默认)                                       │
│     - mqtt.topic = edge/robot/data                                  │
│                                                                     │
│  2. MqttUploader::initialize() 创建 MQTT 客户端                     │
│     - 注册连接/断连回调                                              │
│     - 设置遗嘱消息 (Will Message)                                    │
│                                                                     │
│  3. MqttUploader::connectBroker() 尝试连接                          │
│     - 如果连接失败，后台线程自动重连 (指数退避)                       │
│                                                                     │
│  4. 连接成功后自动订阅命令主题                                        │
│     - devices/{device_id}/command  ← 接收云端命令                    │
│     - devices/{device_id}/config    ← 接收配置下发                   │
└─────────────────────────────────────────────────────────────────────┘
```

**连接后板端能向服务端发送的数据类型**：

| 数据类型 | Topic | 内容说明 | 上报频率 |
|----------|-------|----------|----------|
| 事件上报 | `edge/robot/data` | 检测到的目标事件 (火焰、烟雾、人员等) | 事件触发时 |
| 流信息 | `edge/robot/streams` | 视频源配置、连接状态 | 每 60s |
| 健康心跳 | `edge/robot/health` | CPU/NPU温度、内存、运行状态 | 每 30s |
| 设备状态 | `edge/robot/status` | 在线/离线、版本信息 | 连接/断连时 |
| OTA结果 | `edge/robot/ota/result` | 配置/模型/应用升级结果 | 命令执行后 |

### 1.2 现有服务端能力

当前 `cloud_server/server.py` 已实现：

| 功能模块 | 状态 | 说明 |
|----------|------|------|
| MQTT Broker 连接 | ✅ | 接收设备状态、遥测、OTA结果 |
| 命令下发 | ✅ | POST /api/devices/{id}/commands |
| OTA 包管理 | ✅ | 模型/配置/应用/标签的上传下载 |
| 设备注册 | ✅ | POST /api/devices |
| Web 管理界面 | ✅ | 基础设备列表页 |

### 1.3 当前欠缺的功能

| 欠缺功能 | 优先级 | 说明 |
|----------|--------|------|
| 实时视频流监看 | P0 | 无法在 Web 界面查看设备实时画面 |
| 识别结果叠加展示 | P0 | 无法看到 AI 检测框和标签 |
| RTSP 流转发 | P1 | 服务端需要拉取并转发 RTSP 流 |
| 识别统计看板 | P1 | 识别数量、误报率等统计 |
| 录像回放 | P2 | 查看历史事件录像 |
| 文件上传界面 | P2 | 手动上传模型/配置 |

---

## 二、板端 Remote 模块完成度分析

### 2.1 已完成的模块 ✅

板端 `src/remote/` 目录已实现以下模块（共约 3500 行代码）：

| 模块 | 文件 | 完成度 | 说明 |
|------|------|--------|------|
| RemoteManager | [remote_manager.cpp](src/remote/remote_manager.cpp) | 100% | 统一管理器，初始化/启动/停止 |
| MQTTCommandListener | [mqtt_command_listener.cpp](src/remote/mqtt_command_listener.cpp) | 100% | MQTT 命令接收与状态上报 |
| CommandHandler | [command_handler.cpp](src/remote/command_handler.cpp) | 100% | 命令分发与处理 |
| ConfigManager | [config_manager.cpp](src/remote/config_manager.cpp) | 100% | 远程配置更新/回滚 |
| ModelManager | [model_manager.cpp](src/remote/model_manager.cpp) | 100% | 模型 OTA 管理 |
| LabelManager | [label_manager.cpp](src/remote/label_manager.cpp) | 100% | 标签文件远程更新 |
| DiagnosticsCollector | [diagnostics_collector.cpp](src/remote/diagnostics_collector.cpp) | 100% | 诊断包收集 |

### 2.2 未集成到主程序 ❌

**关键问题**：RemoteManager 模块虽然已实现，但**尚未集成到主程序**！

检查结果：
```bash
$ grep -r "RemoteManager\|remote_manager" src/*.cpp
# 无输出 → RemoteManager 未被引用

$ grep -r "RemoteManager\|remote_manager" *.cpp  
# 无输出 → RemoteManager 未被引用
```

**需要修改的文件**：
- [src/main.cpp](src/main.cpp) — 主程序入口，需要集成 RemoteManager
- [src/app/app_initializer.cpp](src/app/app_initializer.cpp) — 应用初始化器

### 2.3 板端待完成任务清单

| 任务 | 优先级 | 说明 | 涉及文件 |
|------|--------|------|----------|
| **P0-1** | P0 | 将 RemoteManager 集成到主程序 | main.cpp, app_initializer.cpp |
| **P0-2** | P0 | 扩展 MQTT 上报识别结果元数据 | mqtt_uploader.cpp, mosaic_stream_pipeline.cpp |
| **P0-3** | P0 | RTSP 流输出配置（云端需要拉取） | sensors.ini, mosaic_stream_pipeline.cpp |
| P1-1 | P1 | 扩展现有事件上报增加 frame_id | event_recorder.cpp |
| P1-2 | P1 | InferenceService 与 ModelManager 对接 | inference_service.cpp |
| P2-1 | P2 | 配置 sensors.ini 扩展 MQTT 命令配置 | sensors.ini |

### 2.4 板端 Remote 模块集成指南

#### 2.4.1 AppContext 扩展

在 `include/app/app_context.h` 中添加 RemoteManager：

```cpp
// 在 AppContext 结构体中添加
#include "remote/remote_manager.h"

struct AppContext {
    // ... 现有成员 ...
    
    // 新增：远程管理模块
    std::unique_ptr<remote::RemoteManager> remote_manager;
    bool remote_enabled = false;
};
```

#### 2.4.2 AppInitializer 集成

在 `src/app/app_initializer.cpp` 中初始化 RemoteManager：

```cpp
bool AppInitializer::initialize(AppContext& context) {
    // ... 现有初始化代码 ...
    
    // 新增：初始化 RemoteManager
    remote::MQTTCommandListener::Config mqtt_cfg;
    mqtt_cfg.broker_url = cfg.getString("remote", "mqtt_broker", "mqtt://127.0.0.1:1883");
    mqtt_cfg.device_id = cfg.getString("device", "device_id", "rk3568_node_001");
    mqtt_cfg.enable_tls = cfg.getBool("remote", "tls_enable", false);
    
    context.remote_manager = std::make_unique<remote::RemoteManager>();
    if (!context.remote_manager->initialize(
            mqtt_cfg.device_id,
            APP_VERSION,
            FW_VERSION,
            config_path,
            model_dir,
            mqtt_cfg)) {
        std::cerr << "[Remote] initialization failed" << std::endl;
        // 不阻塞启动，远程管理可选
    } else {
        context.remote_manager->start();
        context.remote_enabled = true;
        std::cout << "[Remote] started" << std::endl;
    }
    
    // 设置重启回调
    context.remote_manager->setRestartServiceCallback([&]() {
        g_stop.store(true);  // 触发主循环优雅退出
    });
    
    return true;
}

void AppInitializer::shutdown(AppContext& context) {
    // ... 现有清理代码 ...
    
    if (context.remote_manager) {
        context.remote_manager->stop();
        context.remote_manager.reset();
    }
}
```

#### 2.4.3 识别结果上报扩展

在 `src/pipeline/mosaic_stream_pipeline.cpp` 中添加识别结果上报：

```cpp
// 在 MosaicStreamPipeline 类中添加成员
#include "remote/remote_manager.h"
remote::RemoteManager* remote_manager_ = nullptr;

// 设置远程管理器指针
void MosaicStreamPipeline::setRemoteManager(remote::RemoteManager* rm) {
    remote_manager_ = rm;
}

// 在 composeFrame 或检测完成后上报识别结果
void MosaicStreamPipeline::reportDetections(const InferenceResult& result) {
    if (!remote_manager_ || !result.has_detections) return;
    
    nlohmann::json payload = {
        {"type", "inference_result"},
        {"frame_id", result.frame_id},
        {"timestamp", result.timestamp_ms},
        {"inference_time_ms", result.inference_time_us / 1000},
        {"detections", nlohmann::json::array()}
    };
    
    for (const auto& det : result.detections) {
        payload["detections"].push_back({
            {"class", det.class_name},
            {"confidence", det.confidence},
            {"bbox", {det.x1, det.y1, det.x2, det.y2}},
            {"label", det.label}
        });
    }
    
    remote_manager_->publishEvent(payload);
}
```

#### 2.4.4 sensors.ini 扩展配置

```ini
# config/sensors.ini 新增配置项

[remote]
enabled = true
mqtt_broker = mqtt://云端IP:1883
device_id = rk3568_node_001
tls_enable = false

# 识别结果上报
inference_report_enable = true
inference_report_topic = edge/robot/inference

# RTSP 流输出
[rtsp_output]
enabled = true
port = 8554
path = /stream
username =
password =
```

---

## 三、目标架构

### 2.1 一体化服务端架构

```
┌─────────────────────────────────────────────────────────────────────────────┐
│                           云端一体化管理平台                                  │
│                                                                            │
│  ┌─────────────────┐  ┌─────────────────┐  ┌─────────────────┐            │
│  │   设备管理      │  │   视频监控      │  │   运维管理      │            │
│  │  设备列表       │  │  实时视频流     │  │  OTA管理        │            │
│  │  设备状态       │  │  云端录像       │  │  配置管理       │            │
│  │  分组管理       │  │  识别结果叠加   │  │  诊断工具       │            │
│  └─────────────────┘  └─────────────────┘  └─────────────────┘            │
│                              │                                              │
│                      ┌───────┴───────┐                                      │
│                      │   Web 界面    │                                      │
│                      │   (Flask)     │                                      │
│                      └───────┬───────┘                                      │
│                              │                                              │
│  ┌─────────────────┐  ┌──────┴──────┐  ┌─────────────────┐                │
│  │  HTTP API       │  │  MQTT Broker│  │  RTSP Proxy     │                │
│  │  (Flask REST)   │◄─┤  (Eclipse   │  │  (FFmpeg)       │                │
│  │                 │  │   Mosquitto)│  │                 │                │
│  └─────────────────┘  └──────┬──────┘  └─────────────────┘                │
│                              │                                              │
└──────────────────────────────┼──────────────────────────────────────────────┘
                               │
              ┌────────────────┼────────────────┐
              │                │                │
              ▼                ▼                ▼
┌──────────────────┐  ┌──────────────────┐  ┌──────────────────┐
│   RK3568 设备 A  │  │   RK3568 设备 B  │  │   RK3568 设备 N  │
│                  │  │                  │  │                  │
│  ┌────────────┐  │  │  ┌────────────┐  │  │  ┌────────────┐  │
│  │ RTSP:8554  │  │  │  │ RTSP:8554  │  │  │  │ RTSP:8554  │  │
│  │ (马赛克流) │  │  │  │ (马赛克流) │  │  │  │ (马赛克流) │  │
│  └────────────┘  │  │  └────────────┘  │  │  └────────────┘  │
│         │        │  │         │        │  │         │        │
│         └────────┼──┴─────────┼────────┴──┴─────────┼────────┘
│                  │           │                      │
│  ┌───────────────┴───────────┴──────────────────────┘
│  │ MQTT: 状态上报 / 命令下发                          │
│  └─────────────────────────────────────────────────────┘
```

### 2.2 核心功能模块

```
┌─────────────────────────────────────────────────────────────────────────┐
│                         一体化服务端功能矩阵                              │
├─────────────────┬───────────────────────────────────────────────────────┤
│ 模块            │ 功能清单                                               │
├─────────────────┼───────────────────────────────────────────────────────┤
│ 视频监控        │ • 多设备实时视频流预览 (WebRTC/HLS)                     │
│                 │ • 识别结果框叠加显示                                    │
│                 │ • 云端录像存储与回放                                    │
│                 │ • 视频截图保存                                          │
├─────────────────┼───────────────────────────────────────────────────────┤
│ 设备管理        │ • 设备注册与状态监控                                    │
│                 │ • 设备分组管理                                          │
│                 │ • 设备配置查看                                          │
│                 │ • 批量命令下发                                          │
├─────────────────┼───────────────────────────────────────────────────────┤
│ OTA 管理        │ • 模型文件上传与管理                                    │
│                 │ • 配置文件远程下发                                      │
│                 │ • 标签文件远程更新                                      │
│                 │ • 应用固件升级                                          │
│                 │ • 升级历史与回滚                                        │
├─────────────────┼───────────────────────────────────────────────────────┤
│ 运维工具        │ • 设备诊断包收集                                        │
│                 │ • 远程日志查看                                          │
│                 │ • 设备重启/恢复出厂                                     │
│                 │ • 告警规则配置                                          │
├─────────────────┼───────────────────────────────────────────────────────┤
│ 统计分析        │ • 识别事件统计                                          │
│                 │ • 设备在线率                                            │
│                 │ • OTA 升级成功率                                        │
└─────────────────┴───────────────────────────────────────────────────────┘
```

---

## 三、详细实现方案

### 3.1 视频流监看方案

#### 方案 A: RTSP Proxy 转 WebRTC (推荐)

```
┌─────────────┐     RTSP      ┌─────────────┐    WebRTC    ┌─────────────┐
│  RK3568     │ ────────────► │  服务端     │ ───────────► │  浏览器     │
│  RTSP:8554  │               │  FFmpeg     │              │  WebRTC     │
│             │               │  + WebRTC   │              │  Player     │
└─────────────┘               └─────────────┘              └─────────────┘
```

**实现步骤**：

1. **服务端安装 FFmpeg**：
```bash
# Ubuntu/Debian
apt install ffmpeg

# 或编译支持更多格式的版本
```

2. **RTSP Proxy 服务** (`cloud_server/rtsp_proxy.py`)：
```python
#!/usr/bin/env python3
"""RTSP 代理服务 - 将 RTSP 流转换为 WebRTC"""

import asyncio
import logging
import subprocess
from aiortc import RTCPeerConnection, VideoStreamTrack
from av import VideoFrame
import threading

logger = logging.getLogger(__name__)

class RTSPToWebRTC:
    """RTSP 流转 WebRTC"""
    
    def __init__(self, rtsp_url):
        self.rtsp_url = rtsp_url
        self.ffmpeg_process = None
        self.frame_queue = queue.Queue(maxsize=2)
        
    def start_capture(self):
        """启动 FFmpeg 捕获 RTSP 流"""
        cmd = [
            'ffmpeg',
            '-rtsp_transport', 'tcp',
            '-i', self.rtsp_url,
            '-f', 'rawvideo',
            '-pix_fmt', 'bgr24',
            '-r', '25',
            '-'
        ]
        self.ffmpeg_process = subprocess.Popen(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL
        )
        
    def read_frame(self):
        """读取一帧"""
        if not self.ffmpeg_process:
            return None
        frame_size = 1920 * 1080 * 3  # 假设 1080p BGR24
        raw_frame = self.ffmpeg_process.stdout.read(frame_size)
        if len(raw_frame) == frame_size:
            return raw_frame
        return None

class WebRTCOffer:
    """处理 WebRTC 连接"""
    
    async def handle_offer(self, offer_sdp, rtsp_url):
        pc = RTCPeerConnection()
        
        # 添加视频轨道
        rtsp_converter = RTSPToWebRTC(rtsp_url)
        video_track = RTSPVideoTrack(rtsp_converter)
        pc.addTrack(video_track)
        
        # 处理 SDP
        await pc.setRemoteDescription(offer_sdp)
        answer = await pc.createAnswer()
        await pc.setLocalDescription(answer)
        
        return pc.localDescription
```

3. **Web 前端播放器** (`cloud_server/www/js/webrtc-player.js`)：
```javascript
class WebRTCPlayer {
    constructor(videoElement, wsUrl) {
        this.video = videoElement;
        this.wsUrl = wsUrl;
        this.pc = null;
    }
    
    async play(rtspUrl) {
        // 1. 获取 WebRTC offer
        const response = await fetch('/api/stream/offer', {
            method: 'POST',
            body: JSON.stringify({ rtsp_url: rtspUrl }),
            headers: { 'Content-Type': 'application/json' }
        });
        const { sdp, session_id } = await response.json();
        
        // 2. 建立 WebRTC 连接
        this.pc = new RTCPeerConnection({
            iceServers: [{ urls: 'stun:stun.l.google.com:19302' }]
        });
        
        this.pc.ontrack = (event) => {
            this.video.srcObject = event.streams[0];
        };
        
        await this.pc.setRemoteDescription(sdp);
        const answer = await this.pc.createAnswer();
        await this.pc.setLocalDescription(answer);
        
        // 3. 发送 answer 给服务端
        await fetch(`/api/stream/answer/${session_id}`, {
            method: 'POST',
            body: JSON.stringify({ sdp: answer.sdp }),
            headers: { 'Content-Type': 'application/json' }
        });
    }
    
    stop() {
        if (this.pc) {
            this.pc.close();
            this.pc = null;
        }
    }
}
```

#### 方案 B: HLS 流方案 (备选)

```
┌─────────────┐     RTSP      ┌─────────────┐    HLS       ┌─────────────┐
│  RK3568     │ ────────────► │  服务端     │ ───────────► │  浏览器     │
│  RTSP:8554  │               │  FFmpeg     │              │  HLS.js     │
└─────────────┘               │  + segment  │              └─────────────┘
                              └─────────────┘
```

**优点**：兼容性好，支持移动端  
**缺点**：延迟较高 (~5-10s)

### 3.2 识别结果叠加方案

#### 板端发送识别结果元数据

板端通过 MQTT 上报识别结果：

```json
{
  "type": "inference_result",
  "device_id": "rk3568_node_001",
  "timestamp": 1720960000000,
  "frame_id": 12345,
  "inference_time_ms": 35,
  "detections": [
    {
      "class": "person",
      "confidence": 0.87,
      "bbox": [120, 80, 280, 450],  // [x1, y1, x2, y2]
      "label": "人员"
    },
    {
      "class": "fire",
      "confidence": 0.72,
      "bbox": [800, 300, 950, 600],
      "label": "火焰"
    }
  ],
  "stream": "mosaic"  // mosaic | external | imx415
}
```

#### 服务端处理流程

```
┌─────────────┐     MQTT      ┌─────────────┐    WebSocket  ┌─────────────┐
│  板端       │ ────────────► │  服务端     │ ───────────► │  浏览器     │
│             │  识别结果     │  缓存队列   │   实时推送    │  Canvas叠加 │
└─────────────┘               └─────────────┘              └─────────────┘
```

**服务端识别结果缓存** (`cloud_server/stream_manager.py`)：
```python
class StreamManager:
    """流管理与识别结果缓存"""
    
    def __init__(self):
        self.devices = {}  # device_id -> DeviceContext
        self.detection_cache = {}  # (device_id, frame_id) -> detections
        self.ws_clients = {}  # device_id -> [WebSocket]
        
    def on_mqtt_message(self, topic, payload):
        """处理 MQTT 消息"""
        if '/inference' in topic:
            self.handle_inference_result(topic, payload)
    
    def handle_inference_result(self, topic, payload):
        """处理识别结果"""
        data = json.loads(payload)
        device_id = data['device_id']
        frame_id = data['frame_id']
        
        # 缓存最近 10 秒的识别结果
        self.detection_cache[f"{device_id}_{frame_id}"] = {
            'data': data,
            'timestamp': time.time()
        }
        
        # 推送给 WebSocket 客户端
        if device_id in self.ws_clients:
            for ws in self.ws_clients[device_id]:
                asyncio.run(ws.send_json({
                    'type': 'detections',
                    'device_id': device_id,
                    'detections': data['detections']
                }))
```

**前端 Canvas 叠加绘制** (`cloud_server/www/js/overlay.js`)：
```javascript
class DetectionOverlay {
    constructor(canvas, videoElement) {
        this.canvas = canvas;
        this.ctx = canvas.getContext('2d');
        this.video = videoElement;
        this.detections = [];
        
        // 同步 canvas 尺寸
        this.resize();
        window.addEventListener('resize', () => this.resize());
    }
    
    setDetections(detections) {
        this.detections = detections;
    }
    
    draw() {
        this.ctx.clearRect(0, 0, this.canvas.width, this.canvas.height);
        
        const scaleX = this.canvas.width / this.video.videoWidth;
        const scaleY = this.canvas.height / this.video.videoHeight;
        
        for (const det of this.detections) {
            const [x1, y1, x2, y2] = det.bbox;
            const sx1 = x1 * scaleX, sy1 = y1 * scaleY;
            const sx2 = x2 * scaleX, sy2 = y2 * scaleY;
            
            // 绘制边框
            this.ctx.strokeStyle = this.getColor(det.class);
            this.ctx.lineWidth = 2;
            this.ctx.strokeRect(sx1, sy1, sx2 - sx1, sy2 - sy1);
            
            // 绘制标签
            this.ctx.fillStyle = this.getColor(det.class);
            const label = `${det.label} ${(det.confidence * 100).toFixed(0)}%`;
            this.ctx.font = '16px Arial';
            this.ctx.fillText(label, sx1, sy1 - 5);
        }
        
        requestAnimationFrame(() => this.draw());
    }
    
    getColor(className) {
        const colors = {
            'person': '#00FF00',
            'fire': '#FF0000',
            'smoke': '#888888',
            'helmet': '#00BFFF',
            'vest': '#FFD700'
        };
        return colors[className] || '#FFFFFF';
    }
}
```

### 3.3 WebSocket 实时通信

```python
# cloud_server/websocket_handler.py
from flask_socketio import SocketIO, emit

socketio = SocketIO(app, cors_allowed_origins="*")

@socketio.on('connect')
def on_connect():
    print(f"Client connected: {request.sid}")

@socketio.on('subscribe_device')
def on_subscribe(data):
    device_id = data.get('device_id')
    rooms.setdefault(device_id, []).append(request.sid)
    join_room(device_id)
    print(f"Client {request.sid} subscribed to {device_id}")

@socketio.on('unsubscribe_device')
def on_unsubscribe(data):
    device_id = data.get('device_id')
    if device_id in rooms:
        rooms[device_id].remove(request.sid)
        leave_room(device_id)

def broadcast_detections(device_id, detections):
    """广播识别结果到订阅的客户端"""
    socketio.emit('detections', {
        'device_id': device_id,
        'detections': detections
    }, room=device_id)
```

### 3.4 云端录像方案

```
┌─────────────┐     RTSP      ┌─────────────┐    HLS       ┌─────────────┐
│  板端       │ ────────────► │  服务端     │ ───────────► │  存储       │
│  事件录像   │   按需拉流    │  FFmpeg     │   录像切片   │  /data/videos│
└─────────────┘               └─────────────┘              └─────────────┘
```

**录像触发流程**：

1. 板端检测到事件，通过 MQTT 上报
2. 服务端收到事件，拉取对应时间段的 RTSP 流
3. FFmpeg 录制为 HLS 片段
4. 存储到 `/data/videos/{device_id}/{date}/{time}.m3u8`

---

## 四、目录结构规划

```
cloud_server/
├── server.py                    # Flask 主服务
├── config/
│   └── server.ini              # 服务端配置
├── data/
│   ├── devices.json            # 设备数据库
│   ├── commands.json           # 命令历史
│   ├── packages/               # OTA 包存储
│   │   ├── models/
│   │   ├── configs/
│   │   ├── apps/
│   │   └── labels/
│   └── videos/                 # 云端录像存储
│       └── {device_id}/
│           └── {date}/
│               └── {timestamp}.m3u8
├── logs/
│   └── server.log
├── www/                        # Web 前端
│   ├── index.html
│   ├── devices.html           # 设备列表
│   ├── monitor.html           # 视频监控
│   ├── ota.html               # OTA 管理
│   ├── videos.html            # 录像回放
│   └── js/
│       ├── app.js
│       ├── webrtc-player.js
│       └── overlay.js
├── rtsp_proxy.py               # RTSP 转 WebRTC
├── stream_manager.py           # 流管理与识别结果
├── websocket_handler.py        # WebSocket 处理
└── video_recorder.py           # 云端录像录制
```

---

## 五、实施计划

### 阶段零：板端 Remote 模块集成 (1-2天)

**前提条件**：RemoteManager 虽然已实现，但尚未集成到主程序。

| 任务 | 说明 | 涉及文件 | 优先级 |
|------|------|----------|--------|
| **0.1** | 将 RemoteManager 集成到 AppContext 和 AppInitializer | main.cpp, app_initializer.cpp | P0 |
| **0.2** | 扩展 MQTT 配置支持命令通道订阅 | sensors.ini, mqtt_uploader.cpp | P0 |
| **0.3** | RTSP 流输出配置（板端需要开启 RTSP 服务供云端拉流） | sensors.ini, mosaic_stream_pipeline.cpp | P0 |
| **0.4** | 扩展识别结果上报（带 frame_id 和 bbox） | mosaic_stream_pipeline.cpp | P1 |
| **0.5** | InferenceService 与 ModelManager 对接（热切换模型） | inference_service.cpp | P1 |

### 阶段一：基础通信 (1-2天)

| 任务 | 说明 | 涉及文件 | 优先级 |
|------|------|----------|--------|
| 1.1 | 服务端 MQTT 命令下发 | server.py | P0 |
| 1.2 | 板端 MQTT 命令接收与处理 | mqtt_command_listener.cpp | P0 |
| 1.3 | 命令响应回传（结果上报） | command_handler.cpp | P0 |

### 阶段二：视频流监看 (2-3天)

| 任务 | 说明 | 涉及文件 | 优先级 |
|------|------|----------|--------|
| 2.1 | RTSP Proxy 服务 (FFmpeg 转 WebRTC) | cloud_server/rtsp_proxy.py | P0 |
| 2.2 | Web 前端播放器 | cloud_server/www/js/webrtc-player.js | P0 |
| 2.3 | 监控页面多设备切换 | cloud_server/www/monitor.html | P1 |

### 阶段三：识别结果叠加 (1-2天)

| 任务 | 说明 | 涉及文件 | 优先级 |
|------|------|----------|--------|
| 3.1 | 识别结果 MQTT 上报 | mqtt_uploader.cpp | P0 |
| 3.2 | WebSocket 实时推送 | cloud_server/stream_manager.py | P0 |
| 3.3 | Canvas 检测框叠加 | cloud_server/www/js/overlay.js | P0 |

### 阶段四：增强功能 (2-3天)

| 任务 | 说明 | 涉及文件 | 优先级 |
|------|------|----------|--------|
| 4.1 | 云端录像录制 | cloud_server/video_recorder.py | P1 |
| 4.2 | 录像回放界面 | cloud_server/www/videos.html | P2 |
| 4.3 | 统计看板 | cloud_server/www/stats.html | P1 |
| 4.4 | 设备分组管理 | server.py | P2 |

---

## 六、API 接口扩展

### 6.1 视频流相关

```
# 获取 WebRTC offer
POST /api/stream/offer
Body: { "device_id": "xxx", "rtsp_url": "rtsp://..." }
Response: { "session_id": "xxx", "sdp": "..." }

# 发送 WebRTC answer
POST /api/stream/answer/{session_id}
Body: { "sdp": "..." }

# 获取设备 RTSP URL
GET /api/devices/{device_id}/stream
Response: { "rtsp_url": "rtsp://板端IP:8554/stream" }
```

### 6.2 识别结果相关

```
# WebSocket 事件
connect -> subscribe_device { device_id }
receive <- detections { device_id, detections[] }
```

### 6.3 录像相关

```
# 获取录像列表
GET /api/videos/{device_id}
Response: { "videos": [{ "date": "...", "duration": 30, "thumbnail": "..." }] }

# 播放录像
GET /api/videos/{device_id}/{video_id}/playlist.m3u8
```

---

## 七、配置文件

### 7.1 服务端配置 (`cloud_server/config/server.ini`)

```ini
[server]
listen_host = 0.0.0.0
listen_port = 5000
log_level = INFO
log_file = ./logs/server.log

[mqtt]
broker = 127.0.0.1
port = 1883
username =
password =
keepalive = 60

[rtsp_proxy]
enabled = true
port = 8555
max_connections = 50

[video_storage]
enabled = true
storage_dir = ./data/videos
max_size_gb = 100
retention_days = 30

[websocket]
enabled = true
cors_origins = *
```

### 7.2 板端扩展配置 (`config/sensors.ini`)

```ini
[remote]
enabled = true
mqtt_broker = 云端IP:1883
device_id = rk3568_node_001

# 识别结果上报
inference_report_enable = true
inference_report_interval_ms = 100  # 每100ms上报一次有检测的帧

# RTSP 输出
rtsp_output_enable = true
rtsp_output_port = 8554
rtsp_output_path = /stream

# 云端录像触发
cloud_recording_enable = false
cloud_recording_url = 云端IP:8555/record
```

---

## 八、关键技术选型

| 功能 | 技术方案 | 理由 |
|------|----------|------|
| 实时视频 | WebRTC | 低延迟 (<500ms)，点对点 |
| 视频存储 | HLS + FFmpeg | 兼容性好，支持seek |
| 实时通信 | WebSocket + Socket.IO | 双向通信，自动重连 |
| 视频播放器 | hls.js /原生 video | 浏览器原生支持 |
| 检测框叠加 | Canvas 2D | 性能好，跨平台 |
| MQTT Broker | Eclipse Mosquitto | 轻量级，可嵌入 |

---

## 九、注意事项

### 9.1 网络要求

- 板端与服务端之间需要 TCP 端口：1883 (MQTT)、8554 (RTSP)
- 服务端需要公网 IP 或内网穿透
- 建议带宽：每路视频 2-4 Mbps

### 9.2 性能考虑

- RTSP Proxy 占用 CPU，建议按需拉流
- WebSocket 连接数限制建议 100+
- 录像存储定期清理，避免磁盘满

### 9.3 安全建议

- MQTT 使用用户名密码认证
- API 接口增加 Token 验证
- RTSP 流添加认证 (可选)

---

*文档版本：v1.0*  
*创建日期：2026-07-14*  
*更新日期：2026-07-14*
