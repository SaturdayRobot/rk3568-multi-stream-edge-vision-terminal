# RK3568 六路视频 AI 巡检终端

运行于 Rockchip RK3568 的边缘 AI 视频分析终端，支持六路视频采集、推理、合成与远程运维。

## 核心能力

| 能力 | 说明 |
|------|------|
| 六路视频采集 | 5 路 RTSP（Windows 模拟工业相机）+ 1 路 IMX415（板载） |
| 六路独立推理 | 每路独立执行 Person + PPE 检测，中央 EDF+DRR 调度 NPU |
| 2×3 画面合成 | RGA 硬件批量合成，1920×1080@30 FPS 输出 |
| 端到端延迟 | ~100ms（源编码+网络+解码+合成+输出） |
| 事件录像 | 预录/后录、60秒分片、容量与数量保留 |
| 远程运维 | MQTT 命令通道、配置/模型/标签 OTA、诊断与回滚 |

## 系统架构

```
┌─────────────────────────────────────────────────────────────────────────────┐
│                              Windows 主机                                    │
│  DirectShow 采集 ── FFmpeg x264 ── MediaMTX :8555 ── /camera1~5 (RTSP)     │
└─────────────────────────────────────────────────────────────────────────────┘
                                    │ 5× RTSP/TCP
                                    ▼
┌─────────────────────────────────────────────────────────────────────────────┐
│                              RK3568 板端                                     │
│                                                                             │
│  5× RTSP ─ StreamLoader ─ MPP H.264 硬解码 ──────────────────────────────┐  │
│                                                                     │       │
│  IMX415 ─ V4L2/DMA-BUF ─ RKAIQ 3A ──────────────────────────────── ─┤       │
│                                                                     ▼       │
│  ┌──────────────────────────────── FrameHub ──────────────────────────────┐ │ │
│  │ 六路独立 Slot · DMA 帧租约 · 25ms 时间窗同步 · takeSynchronizedGroup() │ │ │
│  └────────────────────────────────────┬───────────────────────────────────┘ │ │
│                                       ▼                                       │ │
│  MosaicStreamPipeline: RGA 2×3 合成 → OSD → MPP H.264 编码                 │ │
│                                       │                                       │ │
│  ┌──────────────┬─────────────────────┼──────────────────────────────────┐ │ │
│  ▼              ▼                     ▼                                   │ │ │
│ RTSP 推流   事件录像            SQLite + MQTT 上报                        │ │ │
│ (EncodedMedia) (EventRecorder)   (SqliteStore + MQTTUploader)             │ │ │
└─────────────────────────────────────────────────────────────────────────────┘
                                    │
                                    ▼
┌─────────────────────────────────────────────────────────────────────────────┐
│                              WSL/服务器                                      │
│  MediaMTX :8554 ── RTSP 拉流 / WebRTC :8889 ── 浏览器预览                   │
│  Mosquitto :1883 ── MQTT Broker ── Flask/Nginx Web API                     │
└─────────────────────────────────────────────────────────────────────────────┘
```

## 2×3 画面布局

```
+----------------+----------------+----------------+
| camera1        | camera2        | camera3        |
+----------------+----------------+----------------+
| camera4        | camera5        | IMX415         |
+----------------+----------------+----------------+
```

## 快速开始

### 1. 环境要求

| 组件 | 要求 |
|------|------|
| RK3568 板卡 | 正点原子 ATK-DLRK3568，Debian 11 |
| 开发主机 | Windows 10/11 + WSL2 Ubuntu 22.04 |
| 网络 | 主机 `192.168.137.1`，板端 `192.168.137.2` |
| 工具链 | GCC 10.3 aarch64、RKNN 2.3.2、MPP、RGA、FFmpeg |

### 2. 编译构建

```bash
# 配置（视频基线）
cmake -S . -B build-aarch64 \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/rk3568-debian11.cmake \
  -DRK3568_SDK_ROOT=/path/to/rk3568_linux_sdk \
  -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_SQLITE=ON -DENABLE_MQTT=ON -DENABLE_REMOTE_MANAGEMENT=OFF

cmake --build build-aarch64 -j$(nproc)

# 完整运维版本
cmake -S . -B build-aarch64-remote \
  -DENABLE_REMOTE_MANAGEMENT=ON ...
```

### 3. 部署到板端

```bash
# 生成部署包
DESTDIR=/tmp/stage cmake --install build-aarch64 --prefix /userdata/rk3568_inspection_terminal
tar -C /tmp/stage/userdata -czf deploy/rk3568_inspection_terminal-debian11.tar.gz rk3568_inspection_terminal

# 上传到板端
scp deploy/rk3568_inspection_terminal-debian11.tar.gz root@192.168.137.2:/userdata/

# 板端安装
ssh root@192.168.137.2
tar -xzf /userdata/rk3568_inspection_terminal-debian11.tar.gz -C /userdata
cd /userdata/rk3568_inspection_terminal
./scripts/install_board_services.sh
./scripts/start_board_services.sh
```

### 4. 启动流程

```powershell
# Windows：启动 MediaMTX 和五路相机
.\windows\start_mediamtx.cmd
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\windows\start_all_cameras.ps1
```

```bash
# WSL：启动 MediaMTX
systemctl --user start rk_mediamtx.service

# RK3568：启动服务
systemctl start rk_video_ai.service
```

### 5. 验收检查

```bash
# 板端服务状态
systemctl status rk_video_ai.service --no-pager

# 实时日志
journalctl -u rk_video_ai.service -f | grep -E 'RuntimeStats|FrameSync'

# 最终流验证
ffprobe -v error -rtsp_transport tcp \
  -read_intervals %+10 -count_frames \
  rtsp://192.168.137.1:8554/result
# 预期：codec_name=h264, width=1920, height=1080, avg_frame_rate=30/1
```

## 关键配置

配置文件：`/userdata/rk3568_inspection_terminal/config/sensors.ini`

| 参数 | 默认值 | 说明 |
|------|--------|------|
| `video_source_external*.url` | `:8555/cameraN` | 五路 RTSP 输入 |
| `sync.threshold_ms` | `25` | 帧同步时间窗口 |
| `mosaic_stream.fps` | `30` | 输出帧率 |
| `mosaic_stream.bitrate` | `12000000` | H.264 码率 |
| `record.max_storage_mb` | `4096` | 录像最大容量 |
| `watchdog.enable` | `false` | 硬件看门狗 |

## 核心组件

| 组件 | 文件 | 职责 |
|------|------|------|
| StreamLoader | [stream_loader.cpp](src/data_collection/stream_loader.cpp) | RTSP 拉流、FFmpeg 解复用、MPP 解码 |
| V4L2CameraPipeline | [v4l2_camera_pipeline.cpp](src/pipeline/v4l2_camera_pipeline.cpp) | IMX415 采集、DMA-BUF 导出、RKAIQ 3A |
| FrameHub | [frame_hub.cpp](src/pipeline/frame_hub.cpp) | 六路帧同步中枢、Slot 管理、时间窗匹配 |
| MosaicStreamPipeline | [mosaic_stream_pipeline.cpp](src/pipeline/mosaic_stream_pipeline.cpp) | RGA 2×3 合成、OSD、MPP H.264 编码 |
| InferenceService | [inference_service.cpp](src/pipeline/inference_service.cpp) | RKNN 模型管理、推理调度、执行 |
| InferenceScheduler | [inference_scheduler.cpp](src/pipeline/inference_scheduler.cpp) | 中央 EDF+DRR 调度、NPU 容量管理 |
| EncodedMediaService | [encoded_media_service.cpp](src/pipeline/encoded_media_service.cpp) | RTSP 封包、推流 |
| EventRecorder | [event_recorder.cpp](src/storage/event_recorder.cpp) | 预录/后录、环形缓冲、容量管理 |
| MetricsCollector | [metrics_collector.cpp](src/monitoring/metrics_collector.cpp) | T0~T4 延迟、应用指标收集 |
| HealthSupervisor | [health_supervisor.cpp](src/monitoring/health_supervisor.cpp) | NPU 温控、内存、队列深度监控 |

## 文档索引

| 文档 | 内容 |
|------|------|
| [ARCHITECTURE.md](docs/ARCHITECTURE.md) | 系统架构详解（数据流、管线设计、时间戳机制） |
| [DEPLOYMENT.md](docs/DEPLOYMENT.md) | 完整部署手册（网络、编译、配置、启动） |
| [OPERATION.md](docs/OPERATION.md) | 运维与监控（验收、指标、故障处理） |
| [REMOTE_MANAGEMENT.md](docs/REMOTE_MANAGEMENT.md) | 远程 OTA 与运维（MQTT、命令、配置/模型 OTA） |
| [six_stream_inference/SIX_STREAM_INFERENCE_LATENCY_REMOTE_OPS_PLAN.md](docs/six_stream_inference/SIX_STREAM_INFERENCE_LATENCY_REMOTE_OPS_PLAN.md) | 六路独立推理实施方案 |
| [LOW_LATENCY_SYNC_PLAN.md](docs/LOW_LATENCY_SYNC_PLAN.md) | 低延迟同步方案 |
| [REMOTE_OTA_MANAGEMENT_PLAN.md](docs/REMOTE_OTA_MANAGEMENT_PLAN.md) | 远程 OTA 管理计划 |
| [AGENTS.md](AGENTS.md) | Agent 执行与监督规范 |
| [lib/README.md](lib/README.md) | 第三方依赖说明 |

## 运行指标

主程序每 5 秒输出 `[RuntimeStats]` 日志：

| 字段 | 含义 | 健康参考 |
|------|------|----------|
| `cameraN.fps` | RTSP 处理帧率 | ~30 |
| `decode_queue_depth` | 解码就绪队列 | 0-1 |
| `mosaic.output_fps` | 合成输出帧率 | ~30 |
| `mosaic.frame_age_ms` | 当前帧龄 | <100ms |
| `capture_to_select` | 采集→选帧延迟 | <100ms |
| `total_e2e` | 端到端延迟 | <200ms |

## 当前验收状态

| 项目 | 状态 | 说明 |
|------|------|------|
| 六路视频采集 | ✓ 已完成 | 5路 RTSP + IMX415 |
| 六路独立推理 | ✓ 已完成 | Person + PPE，EDF+DRR 调度 |
| 2×3 画面合成 | ✓ 已完成 | 1920×1080@30 FPS |
| 事件录像 | ✓ 已完成 | 预录/后录、容量管理 |
| 本地监控 | ✓ 已完成 | MetricsCollector + HealthSupervisor |
| Qt 本地监控 | ✓ 已完成 | `rk3568_monitor` |
| 远程 OTA | △ 部分完成 | 命令通道已实现，ModelManager 热重绑定待接入 |

## 目录结构

```
RK3568_workspace/
├── include/                    # 头文件
│   ├── pipeline/               # 管线组件
│   ├── monitoring/             # 监控组件
│   └── remote/                 # 远程管理组件
├── src/                        # 实现文件
│   ├── pipeline/               # 管线实现
│   ├── monitoring/             # 监控实现
│   └── remote/                 # 远程管理实现
├── config/
│   └── sensors.ini             # 核心配置
├── model/                      # RKNN 模型与标签
├── lib/                        # 第三方库
├── cmake/toolchains/           # 交叉编译工具链
├── scripts/                    # 板端脚本
├── systemd/                    # systemd unit
├── windows/                    # Windows MediaMTX 配置
├── wsl/                        # WSL MediaMTX 配置
├── cloud_server/               # 云端运维服务
└── docs/                       # 详细文档
    └── six_stream_inference/   # 六路推理专项文档
```

## 许可证

私有项目，保留所有权利。
