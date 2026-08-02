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

## 三端职责

| 端 | 职责 | 关键路径 |
|----|------|----------|
| Windows 主机 | 采集 5 路可见光相机，通过 FFmpeg 推到本机 MediaMTX | `windows/` |
| WSL/服务器 | 接收板端结果流，提供 WebRTC 预览、MQTT Broker 和 OTA 云端控制台 | `wsl/`、`cloud_server/` |
| RK3568 板端 | 拉取 5 路 RTSP，采集 IMX415，执行推理、合成、编码、录像和遥测 | `src/`、`scripts/board/` |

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
│ RTSP 推流   事件录像            MQTT 上报 + 云端录像上传                  │ │ │
│ (EncodedMedia) (EventRecorder)   (MQTTUploader + RecordingUploader)       │ │ │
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

每个 tile、推理任务和检测结果都必须保留独立 `stream_id`。`camera2` 到 `camera5` 不能复用
`camera1` 的检测结果，IMX415 也不是第六个 RTSP，而是独立 V4L2/DMA-BUF 摄像头链路。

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
cmake -S . -B build-aarch64-rk3568 \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/rk3568-debian11.cmake \
  -DRK3568_SDK_ROOT=/path/to/rk3568_linux_sdk \
  -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_MQTT=ON -DENABLE_REMOTE_MANAGEMENT=OFF

cmake --build build-aarch64-rk3568 -j$(nproc)

# 完整运维版本需要额外依赖，默认不作为生产基线开启
cmake -S . -B build-aarch64-remote \
  -DENABLE_REMOTE_MANAGEMENT=ON ...
```

### 3. 部署到板端

```bash
# 生成部署包
DESTDIR=/tmp/stage cmake --install build-aarch64-rk3568 --prefix /userdata/rk3568_inspection_terminal
tar -C /tmp/stage/userdata -czf deploy/rk3568_inspection_terminal-debian11.tar.gz rk3568_inspection_terminal

# 校验部署包
sha256sum -c deploy/SHA256SUMS

# 上传到板端
scp deploy/rk3568_inspection_terminal-debian11.tar.gz root@192.168.137.2:/userdata/

# 板端安装
ssh root@192.168.137.2
tar -xzf /userdata/rk3568_inspection_terminal-debian11.tar.gz -C /userdata
cd /userdata/rk3568_inspection_terminal
./scripts/board/install_board_services.sh
./start_all.sh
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

# RK3568：一键启动视频主程序、IMX415 3A 和本地 Qt 面板
cd /userdata/rk3568_inspection_terminal
./start_all.sh
```

### 5. Web 管理界面使用

```bash
# WSL/服务器：启动云端控制台
cd cloud_server
./start.sh start
```

浏览器打开 `http://localhost:5000` 或 `http://192.168.137.1:5000`。登录后先看
“设备态势”，确认目标设备在线且不是“仅遥测接入”；只有远程代理在线的设备才能执行配置、
模型、标签和应用下发。

“版本通道”用于把文件入库，入库不等于下发。云端会保存文件、计算 SHA256、生成 manifest，
并在配置了 `RK3568_OTA_SIGNING_PRIVATE_KEY` 时显示 `signed`。应用和模型下发必须选择
已签名包。

| 通道 | 上传文件 | 说明 |
|------|----------|------|
| 模型 | `.rknn` | 单个 RKNN 模型文件，如 `yolov8n_coco_int8.rknn`、`yolov8n_sh17_ppe_int8.rknn`。下发时还要选择 `coco`、`ppe` 或 `fire` 模型类型。 |
| 配置 | `.ini` / `.json` | 通常是 `sensors.ini`。当前配置下发主要使用“配置下发”文本框，把完整 `sensors.ini` 内容粘贴进去并填写版本号。 |
| 应用 | `.tar.gz` | 使用 `scripts/wsl/build_ota_package.sh` 生成的 OTA 应用包；不要上传 `build_and_deploy.sh` 生成的普通部署包。 |
| 标签 | `.txt` / `.json` | 标签文件，常用一行一个标签的 `.txt`，如 `coco_trimmed.txt`、`sh17_ppe_trimmed.txt`。 |

应用 OTA 包的发布根目录必须包含：

```text
bin/rk3568_inspection_terminal
config/sensors.ini
scripts/board/start_all.sh
scripts/board/health_probe.sh
lib/
model/
data/                    # 必须为空，运行数据不进入版本包
```

生成并入库应用包：

```bash
scripts/wsl/build_ota_package.sh \
  --root <ota_app_root>/userdata/rk3568_inspection_terminal \
  --version 1.1.0 \
  --output deploy/rk3568-app-1.1.0.tar.gz
```

版本号和文件名只使用字母、数字、点、下划线和短横线，例如 `2026.08.01-r1`。
同类型同文件名不能覆盖，发布新内容要使用新版本文件名。高风险操作需要填写不少于 8 个字符
的原因，可填写工单号，执行结果在“命令历史”和审计中查看。

### 6. 验收检查

```bash
# 板端一键健康探测
cd /userdata/rk3568_inspection_terminal
./scripts/board/health_probe.sh

# 实时日志
tail -f /tmp/rk3568_app_live.log | grep -E 'RuntimeStats|FrameSync'

# 结果流验证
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
| `mqtt.disable_when_local_broker_missing` | `true` | 本地 Broker 缺失时禁用上传线程 |

## 核心组件

| 组件 | 文件 | 职责 |
|------|------|------|
| StreamLoader | [stream_loader.cpp](src/video/input/stream_loader.cpp) | RTSP 拉流、FFmpeg 解复用、MPP 解码 |
| V4L2CameraPipeline | [v4l2_camera_pipeline.cpp](src/video/input/v4l2_camera_pipeline.cpp) | IMX415 采集、DMA-BUF 导出、RKAIQ 3A |
| FrameHub | [frame_hub.cpp](src/video/core/frame_hub.cpp) | 六路帧同步中枢、Slot 管理、时间窗匹配 |
| MosaicStreamPipeline | [mosaic_stream_pipeline.cpp](src/video/composition/mosaic_stream_pipeline.cpp) | RGA 2×3 合成、OSD、MPP H.264 编码 |
| InferenceService | [inference_service.cpp](src/inference/runtime/inference_service.cpp) | RKNN 模型管理、推理调度、执行 |
| InferenceScheduler | [inference_scheduler.cpp](src/inference/scheduling/inference_scheduler.cpp) | 中央 EDF+DRR 调度、NPU 容量管理 |
| EncodedMediaService | [encoded_media_service.cpp](src/video/output/encoded_media_service.cpp) | RTSP 封包、推流 |
| EventRecorder | [event_recorder.cpp](src/storage/recording/event_recorder.cpp) | 预录/后录、环形缓冲、容量管理 |
| MetricsCollector | [metrics_collector.cpp](src/monitoring/metrics_collector.cpp) | T0~T4 延迟、应用指标收集 |
| HealthSupervisor | [health_supervisor.cpp](src/monitoring/health_supervisor.cpp) | NPU 温控、内存、队列深度监控 |

## 文档索引

| 文档 | 内容 |
|------|------|
| [ARCHITECTURE.md](docs/ARCHITECTURE.md) | 系统架构详解（数据流、管线设计、时间戳机制） |
| [DEPLOYMENT.md](docs/DEPLOYMENT.md) | 完整部署手册（网络、编译、配置、启动） |
| [OPERATION.md](docs/OPERATION.md) | 运维与监控（验收、指标、故障处理） |
| [REMOTE_MANAGEMENT.md](docs/REMOTE_MANAGEMENT.md) | 远程 OTA 与运维（MQTT、命令、配置/模型 OTA） |
| [src/edge_agent/README.md](src/edge_agent/README.md) | 板端远程运维代理源码、部署路径与验证方法 |
| [learning/04_inference_scheduler_result_store.md](docs/learning/04_inference_scheduler_result_store.md) | 六路推理调度与结果隔离现状 |
| [learning/07_remote_ops_ota.md](docs/learning/07_remote_ops_ota.md) | 远程运维与 OTA 现状 |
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

## 运维入口

| 命令 | 作用 |
|------|------|
| `./start_all.sh` | 幂等启动 rkaiq_3A、视频主程序和 Qt 面板 |
| `./start_all.sh restart` | 重启视频主程序和 Qt 面板，保留已运行的 3A |
| `./scripts/board/health_probe.sh` | 检查进程、IMX415 IQ/3A、指标文件、输出 RTSP 和 MQTT Broker |
| `./scripts/board/stability_watch.sh 86400 300` | 24 小时稳定性采样，每 5 分钟留证据 |

部署包会携带 `iqfiles/imx415_CMK-OT1522-FG3_CS-P1150-IRC-8M-FAU.json`，
安装脚本和一键启动脚本都会确保它落到 `/etc/iqfiles/`，避免重新烧系统后 IMX415 3A 失效。

当前 RK3568 单 NPU 的生产默认是低延迟轮转推理，不承诺每路每帧都跑 Person+PPE。
调高检测频率应优先通过 `*_inference_interval_ms` 和模型/Batch 实验做 A/B，不能降低分辨率、
码率、模型输入尺寸或跨路复用结果。

## 目录结构

```
RK3568_workspace/
├── include/                    # 头文件
│   ├── core/                   # 有界队列、环形缓冲、流身份等基础设施
│   ├── video/                  # 视频采集、编解码、同步、合成与输出
│   ├── inference/              # 模型、调度、推理运行时、结果与后处理
│   ├── platform/               # Rockchip RGA/RKNN/线程运行时适配
│   ├── monitoring/             # 监控组件
│   ├── network/                # MQTT 遥测与协议
│   ├── storage/                # 事件录像与上传
│   └── remote/                 # 远程管理组件
├── src/                        # 实现文件
│   ├── video/                  # 视频链路实现
│   ├── inference/              # 推理链路实现
│   ├── edge_agent/             # 板端远程运维代理 Python 源码
│   ├── platform/               # 平台适配实现
│   ├── monitoring/             # 监控实现
│   ├── network/                # 遥测上传实现
│   ├── storage/                # 录像与上传实现
│   └── remote/                 # 远程管理实现
├── config/
│   └── sensors.ini             # 核心配置
├── model/                      # RKNN 模型与标签
├── iqfiles/                    # IMX415 IQ/3A 参数，不是 lib
├── lib/                        # 第三方库
├── deploy/                     # 部署包和 SHA256 校验文件
├── cmake/toolchains/           # 交叉编译工具链
├── scripts/
│   ├── board/                  # RK3568 板端运行脚本
│   └── wsl/                    # WSL 开发、构建、打包和验证脚本
├── systemd/                    # systemd unit
├── windows/                    # Windows MediaMTX 配置
├── wsl/                        # WSL MediaMTX 配置
├── cloud_server/               # 云端运维服务
└── docs/                       # 详细文档
    ├── learning/               # 现有管线与运维学习记录
    └── remote_ops/             # 远程运维与 OTA 专项记录
```

## 许可证

私有项目，保留所有权利。
