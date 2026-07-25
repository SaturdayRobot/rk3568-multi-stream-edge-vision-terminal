# RK3568 六路视频 AI 巡检与远程运维终端

本项目是一套运行于 Rockchip RK3568 的完整边缘 AI 巡检终端，既包含六路视频采集、推理、
合成和转发，也包含设备状态监控、数据持久化、远程命令、OTA 包管理、故障诊断、恢复和
整机性能优化。系统由三个相互协作的部分组成：

- **视频与 AI 数据面**：Windows 模拟 5 台工业 RTSP 相机，RK3568 同时接入这 5 路网络流
  和板载 IMX415，使用 FFmpeg、MPP、RGA、RKNN 完成低延迟解码、推理、2×3 合成与编码；
- **远程运维控制面**：云端 Web/API、Mosquitto 和板端远程管理模块共同完成设备注册、
  状态/遥测上报、命令下发、配置/模型/标签 OTA、版本备份、回滚、服务控制和诊断包收集；
- **设备可靠性与性能层**：DMA-BUF、硬件编解码、RGA 批处理/模型实例共享、受控丢旧、线程亲和性
  与实时调度、温控降载、SQLite WAL、MQTT 断线退避、录像保留、systemd 和硬件看门狗共同
  保证长期运行时的实时性、资源边界和故障恢复能力。

当前主链路已经达到 1920×1080、30 FPS 输出。项目默认网络、路径和脚本均按
`saturday` 用户、Ubuntu 22.04 WSL、Windows/WSL 主机 `192.168.137.1`、
RK3568 `192.168.137.2` 配置。

## 1. 系统架构

### 1.1 视频与 AI 数据面

```text
Windows
┌──────────────────────────────────────────────────────────────────────┐
│ Integrated Camera                                                   │
│   └─ DirectShow 1280×720@30 YUYV                                    │
│      └─ FFmpeg：采集一次、libx264 编码一次、tee 发布五次             │
│         └─ MediaMTX :8555                                           │
│            ├─ /camera1                                              │
│            ├─ /camera2                                              │
│            ├─ /camera3                                              │
│            ├─ /camera4                                              │
│            └─ /camera5                                              │
└──────────────────────────────────────────────────────────────────────┘
                                │ 5× RTSP/TCP H.264
                                ▼
RK3568
┌──────────────────────────────────────────────────────────────────────┐
│ 5× RTSP ─ FFmpeg demux ─ MPP decode ─ 抽帧 RKNN ───────┐            │
│                                                        │            │
│ IMX415 ─ V4L2 ─ DMA-BUF ─ RKAIQ 3A ─ 抽帧 RKNN ───────┤            │
│                                                        ▼            │
│ ┌──────────────────────── FrameHub ────────────────────────────────┐ │
│ │ 六路独立槽位 · DMA帧租约 · 时间戳/检测元数据 · 同步历史队列     │ │
│ │ takeSynchronizedGroup()：按时间窗集中选择六路同步帧组           │ │
│ └────────────────────────────────┬─────────────────────────────────┘ │
│                                  ▼                                   │
│ MosaicStreamPipeline：RGA 2×3 合成 → OSD → MPP H.264 30 FPS/12 Mbps │
└──────────────────────────────────────────────────────────────────────┘
                                │ RTSP publish
                                ▼
WSL
┌──────────────────────────────────────────────────────────────────────┐
│ MediaMTX :8554/result                                                │
│   ├─ RTSP：rtsp://192.168.137.1:8554/result                         │
│   └─ WebRTC：http://192.168.137.1:8889/result                       │
└──────────────────────────────────────────────────────────────────────┘
```

两个 MediaMTX 的职责必须保持分离：

| 位置 | 端口 | 职责 |
|---|---:|---|
| Windows MediaMTX | `8555/TCP` | 模拟 5 路工业 RTSP 摄像头，只向 RK3568 提供 `/camera1`–`/camera5` |
| WSL MediaMTX | `8554/TCP`、`8889/TCP`、`8189/UDP` | 接收板端 `/result`，向 RTSP/WebRTC 客户端转发最终合成流 |

旧版 TCP/MPEG-TS `5000`–`5004` 链路已停用，不应再启动相关发布器或监听器。

### 1.2 远程运维控制面

```text
运维浏览器 / 自动化客户端
          │ HTTP REST / Web
          ▼
┌────────────────────── 云端运维服务（cloud_server）──────────────────────┐
│ Nginx :80 → Gunicorn/Flask API                                        │
│   ├─ 设备、在线状态、遥测和命令历史                                   │
│   ├─ 配置、模型、标签、应用包仓库及 SHA256                            │
│   └─ 单设备/批量命令                                                   │
│                                                                        │
│ Mosquitto :1883                                                        │
│   ├─ 下行：devices/{device_id}/command、config                         │
│   └─ 上行：status、telemetry、events、command/response、ota/*          │
└──────────────────────────────┬─────────────────────────────────────────┘
                               │ MQTT 命令/状态 + HTTP(S) 大文件下载
                               ▼
┌──────────────────────────── RK3568 远程管理端 ─────────────────────────┐
│ MQTTCommandListener → CommandHandler                                  │
│   ├─ ConfigManager：校验、备份、更新、版本记录和回滚                  │
│   ├─ ModelManager：下载、SHA256、备份、切换和回滚                     │
│   ├─ LabelManager：标签解析、更新、备份和回滚                         │
│   ├─ DiagnosticsCollector：日志、配置、指标和系统信息打包             │
│   └─ 服务重启、设备重启、状态与设备信息查询                           │
└────────────────────────────────────────────────────────────────────────┘
```

视频流与运维消息使用不同协议和端口：RTSP/WebRTC 只承担媒体传输，MQTT/HTTP 只承担控制、
遥测和 OTA。因此 OTA 服务不会进入视频帧的实时关键路径；云端临时不可用时，板端视频推理、
本地录像和 SQLite 持久化仍可继续运行。

### 1.3 2×3 画面布局

```text
+----------------+----------------+----------------+
| camera1        | camera2        | camera3        |
+----------------+----------------+----------------+
| camera4        | camera5        | IMX415         |
+----------------+----------------+----------------+
```

任一路超过 `source_stale_ms` 没有新帧时，对应位置显示 `OFFLINE`，其余通道不会重排，
并继续推理、合成、录像和输出。

## 2. 当前实现状态

### 2.1 视频主链与设备运行能力

| 模块 | 状态 | 当前实现 |
|---|---|---|
| Windows 五路相机模拟 | 已完成 | 一次 DirectShow 采集、一次 x264 编码、tee 到五个独立 RTSP 路径 |
| 五路 RTSP 拉流 | 已完成 | RTSP/TCP、FFmpeg 低缓冲解复用、MPP H.264 硬解码、自动重连 |
| IMX415 | 已完成 | V4L2 multiplanar、DMA-BUF、30 FPS、RKAIQ 3A、旋转 |
| 六路容错 | 已完成 | 任一路断开不阻塞其他通道；500 ms 后清除冻结帧 |
| 软件帧同步 | 已完成 | 25 ms 时间窗选择最新可匹配帧组；失败时回退各路最新帧 |
| 低延迟丢旧 | 已完成 | 解码、同步和编码队列主动跳过过时帧，不补发历史画面 |
| RKNN 推理 | 已完成 | 六路都按 COCO/person + PPE 两个 INT8 模型轮转 |
| 六路独立推理 | 过渡状态 | 已关闭跨路结果复用；六路分别执行相同 COCO/person + PPE 路由，仍需接入中央公平调度 |
| RGA 合成 | 已完成 | DMA 图层直接合成、等比 `cover`、固定 2×3 |
| MPP 编码与发布 | 已完成 | H.264 High、1920×1080@30、12 Mbps、GOP 30 |
| RTSP/WebRTC | 已完成 | 板端发布 `/result`，WSL MediaMTX 转发 |
| 事件录像 | 已完成 | 预录/后录、触发防抖、60 秒分片上限、容量和文件数保留策略 |
| SQLite/MQTT | 已完成 | WAL、本地批量写入、QoS 1、状态和流信息上报 |
| 温控与调度 | 已完成 | NPU 温度分级、预测性降载、CPU 亲和性、RR 调度 |
| 服务恢复 | 已完成 | systemd 异常拉起、输入流自动重连、FFmpeg 发布器自动重启、可选硬件看门狗 |
| 运行可观测性 | 已完成 | FPS、队列、丢帧、帧龄、CPU/NPU/RGA/DDR、温度和存储指标 |

### 2.2 远程 OTA 与运维能力

远程运维不是独立于本项目的规划文档；仓库已经包含云端服务、Web 管理界面、板端命令通道
以及配置、模型、标签和诊断管理器。各能力当前边界如下：

| 模块 | 代码状态 | 已实现内容与接入边界 |
|---|---|---|
| 云端设备管理 | 已实现 | 设备注册、设备列表、状态/遥测缓存、命令历史和在线状态 |
| Web 与 REST API | 已实现 | Flask API、Web 控制台、Nginx/Gunicorn 部署和单设备/批量命令 |
| OTA 包仓库 | 已实现 | 配置、模型、标签、应用四类文件的上传、下载、删除、大小与 SHA256 |
| MQTT 控制通道 | 已实现 | QoS 1 命令下发、状态/遥测/事件上报、执行响应、OTA 进度和结果主题 |
| 配置 OTA | 已实现 | 内容或 URL 更新、SHA256 校验、语法校验、当前版本备份、历史版本和回滚 |
| 模型 OTA | 已实现文件管理 | 下载、SHA256、暂存、备份、切换和回滚已实现；运行中 RKNN 实例热重绑定仍需接入活动 `InferenceService` |
| 标签 OTA | 已实现 | COCO、Fire/Smoke、PPE 标签解析、校验、更新、备份和回滚 |
| 远程控制 | 已实现命令处理 | 服务重启、整机重启、状态查询和设备信息查询；主程序启用远程模块时需绑定执行回调 |
| 远程诊断 | 已实现 | 收集系统信息、日志、配置和运行指标，生成压缩诊断包并执行数量保留 |
| 应用整包 OTA | 接口已预留 | 云端支持 `apps` 包；板端 `app_upgrade` 命令枚举已有，安全替换主程序和失败回退尚未接入命令处理器 |
| 安全传输 | 配置已预留 | 板端具有 MQTT TLS/证书字段；当前示例 Broker 允许匿名连接，生产环境必须启用认证、TLS 和命令签名校验 |

当前经过 30 FPS 实机验收的默认构建使用
`ENABLE_REMOTE_MANAGEMENT=OFF`，目的是让视频性能基线与运维模块隔离验证。完整远程版本需要
在交叉编译时显式启用该选项，并在主程序初始化阶段注入设备 ID、MQTT 配置、
`InferenceService` 和重启回调。部署边界和当前尚需完成的接线见第 14 节。

### 2.3 部分完成或默认关闭

| 模块 | 状态 | 说明 |
|---|---|---|
| 跨设备真实采集同步 | 部分完成 | 当前是板端时间域的软件同步，不是 PTP/硬件曝光同步 |
| 五台真实工业相机 | 未验证 | 当前 `/camera1`–`/camera5` 是同一物理摄像头码流的五路复制，但仍按六个逻辑源独立推理 |
| 硬件看门狗 | 已实现、默认关闭 | `[watchdog].enable=false`，便于故障阶段保留现场 |
| 自动化测试 | 待补充 | CMake 已接入 CTest，但仓库目前没有 `tests/` 测试集 |

当前需求要求每个逻辑视频源都独立执行推理，因此必须保持：

```ini
[visible_inference]
external_reuse_enable = false
```

即使 camera1–camera5 的内容暂时相同，也不能让 camera2–5 复用 camera1 的检测结果。
当前六路的目标路由统一为 COCO/person + PPE；为保证六路公平性、截止时间和容量边界所需的
中央调度改造见 [六路独立推理、低延迟与远程运维实施方案](docs/six_stream_inference/SIX_STREAM_INFERENCE_LATENCY_REMOTE_OPS_PLAN.md)。

### 2.4 当前环境验收数据

以下数据来自 2026-07-23 当前实验环境，只用于说明已验证的运行状态，不作为其他网络、
镜头或模型上的性能承诺：

| 项目 | 观测值 |
|---|---|
| Windows `/camera1`–`/camera5` | 每路 1280×720、H.264 High、30 FPS |
| 五路并发拉流 | 每路 5 秒读取 157 帧，帧率字段 `30/1` |
| IMX415 | 1920×1080、NV12、实际约 30 FPS |
| 最终 `/result` | 1920×1080、H.264 High、30 FPS |
| 最终流拉取 | 10 秒读取 306 帧，帧率字段 `30/1` |
| RTSP 解码队列 | 通常 0–1 帧，瞬时可见 2 帧 |
| 解码完成到消费驻留 | 最近观测约 22–48 ms |
| 合成帧内部帧龄 | 最近观测约 68 ms，拥塞时主动丢旧而非累积 |
| 板端负载参考 | CPU 约 32%、NPU 约 49%、RGA 约 47% |

上述 NPU 数据来自旧的 camera1 leader 结果复用基线。关闭跨路复用后，不能把 49% 当作六路
独立推理的容量结论；必须按每个模型的 p95 服务时间重新做准入计算。

`decode_latency_drop_total` 或 `queue_drops` 增长不一定表示故障。低延迟模式会主动丢弃
已经过时的帧，以少量跳帧换取不持续累积延迟。判断链路是否健康应同时查看实时 FPS、
队列深度、帧龄和网络重连次数。

## 3. 时间同步边界

当前确实对 RTSP 与 IMX415 做了六路同步，但它不是严格的“同一现实曝光时刻同步”。

- IMX415 使用 V4L2 驱动提供的 monotonic 时间戳，接近板端传感器采集时刻；
- RTSP 只有相对 PTS，板端把首个 PTS 锚定到接收时的本机 monotonic 时间；
- FrameHub 在同一板端时间域内，以默认 `25 ms` 窗口匹配六路帧；
- 找不到完整同步组时立即回退到各路最新帧，优先保证低延迟和连续输出。

因此日志中的 `[FrameSync] avg_span_ms/max_span_ms` 表示“映射后的板端时间跨度”，不能证明
Windows 摄像头和 IMX415 在物理世界同一时刻曝光。RTSP 源端编码、网络和解码延迟在当前
相对 PTS 中不可见。

若生产现场需要可证明的采集同步，需要：

1. Windows/相机和 RK3568 通过 PTP/IEEE 1588 或统一硬件触发同步时钟；
2. 相机提供源端采集/曝光时间戳；
3. 通过 RTP 扩展、H.264 SEI 或旁路元数据把时间戳传到板端；
4. 板端根据源端时间戳配对，必要时缓存并延迟更快的 IMX415。

严格同步会增加整体延迟；当前默认策略选择“尽可能新、允许降级”，适合实时预览和巡检。

## 4. 运行环境

### 4.1 RK3568 基线

| 项目 | 当前基线 |
|---|---|
| 板卡 | 正点原子 `ATK-DLRK3568` |
| SoC | Rockchip RK3568，4× Cortex-A55，1 TOPS NPU |
| 系统 | Debian GNU/Linux 11 |
| 架构 | `aarch64` |
| 内核 | Rockchip Linux `5.10.160` |
| 摄像头 | IMX415，V4L2 NV12 multiplanar |
| 默认安装目录 | `/userdata/rk3568_inspection_terminal` |
| 数据目录 | `/userdata/rk3568_inspection_terminal/data` |

### 4.2 NPU 和用户态库

| 组件 | 当前版本/来源 |
|---|---|
| RKNPU 内核驱动 | `0.9.8` |
| RKNN Runtime | `2.3.2`，仓库 `lib/rknn/` |
| RKNN Server | `2.3.2` |
| RKNN 模型目标 | `rk3568`、INT8 |
| Rockchip MPP | 仓库 `lib/mpp/` |
| RGA im2d API | `1.10.1`，仓库 `lib/rga/` |
| OpenCV | `4.5.1`，Debian 11/aarch64 |
| FFmpeg libraries | `4.3.1`，libavcodec 58.91.100 |
| Mosquitto | `2.0.11` |
| MediaMTX | `1.19.2` |

不要混用旧版 `librknn_api.so`。RKNN 模型转换工具、`librknnrt.so`、RKNN Server 和
RKNPU 内核驱动必须相互兼容。第三方库布局与校验值见
[lib/README.md](lib/README.md)。

### 4.3 开发主机

- Windows 10/11；
- WSL2 Ubuntu 22.04；
- WSL 已启用 systemd；
- RK3568 Linux SDK 默认位于 `/home/saturday/rk3568_linux_sdk`；
- Windows 和 WSL 对板端可通过 `192.168.137.1` 提供服务；
- RK3568 默认地址为 `192.168.137.2`。

如果 WSL 尚未启用 systemd，在 `/etc/wsl.conf` 中加入：

```ini
[boot]
systemd=true
```

然后在 Windows PowerShell 执行：

```powershell
wsl --shutdown
```

重新进入 WSL 后确认：

```bash
systemctl --user status
```

## 5. 仓库目录

| 路径 | 内容 |
|---|---|
| `include/`, `src/` | C++17 板端程序 |
| `include/remote/`, `src/remote/` | 板端 MQTT 命令、配置/模型/标签 OTA、诊断和远程控制模块 |
| `config/sensors.ini` | 视频源、推理、同步、编码、存储、MQTT 和调度配置 |
| `model/` | RK3568 INT8 RKNN 模型和标签 |
| `lib/` | Debian 11/aarch64 第三方头文件与运行库 |
| `cmake/toolchains/` | RK3568 Debian 11 交叉编译工具链 |
| `windows/` | Windows MediaMTX 配置和五路相机发布脚本 |
| `wsl/` | WSL MediaMTX 配置、启动脚本和用户级 systemd unit |
| `systemd/` | RK3568 主程序和 RKAIQ unit |
| `scripts/` | 板端安装、启动、状态和清理脚本 |
| `docs/` | 部署、同步、性能和远程管理设计文档 |
| `cloud_server/` | 云端 Web 控制台、REST API、MQTT 控制服务、OTA 包仓库和部署配置 |
| `deploy/` | 交叉编译后的板端完整部署包 |

## 6. 默认地址、端口和流格式

### 6.1 网络地址

| 节点 | 默认地址 |
|---|---|
| Windows/WSL 主机 | `192.168.137.1` |
| RK3568 | `192.168.137.2` |

### 6.2 服务端口

| 端口 | 所在端 | 用途 |
|---:|---|---|
| `8555/TCP` | Windows | 五路模拟相机 RTSP |
| `8554/TCP` | WSL | 最终结果 RTSP 发布与拉取 |
| `8889/TCP` | WSL | WebRTC HTTP/信令 |
| `8189/UDP` | WSL | WebRTC 媒体 |
| `1883/TCP` | RK3568 | 默认业务数据上报使用的本地 Mosquitto |
| `1883/TCP` | WSL/运维服务器 | 远程命令、状态、遥测和 OTA 结果 MQTT |
| `5000/TCP` | WSL/运维服务器 | Flask 开发模式 Web/API |
| `80/TCP` | WSL/运维服务器 | Nginx 生产模式 Web/API |

### 6.3 URL

| 流 | URL |
|---|---|
| 相机 1–5 | `rtsp://192.168.137.1:8555/camera1` … `/camera5` |
| 最终 RTSP | `rtsp://192.168.137.1:8554/result` |
| Windows 浏览器 WebRTC | `http://localhost:8889/result` |
| 局域网 WebRTC | `http://192.168.137.1:8889/result` |
| 运维 Web/API（开发模式） | `http://192.168.137.1:5000/`、`/api/status` |
| 运维 Web/API（生产模式） | `http://192.168.137.1/`、`/api/status` |

### 6.4 默认视频参数

| 链路 | 参数 |
|---|---|
| Windows 摄像头输入 | YUYV422、1280×720、30 FPS |
| Windows RTSP 输出 | H.264 High、4 Mbps、GOP 30、无 B 帧 |
| IMX415 | NV12、1920×1080、30 FPS、旋转 270° |
| 最终合成流 | H.264 High、1920×1080、30 FPS、12 Mbps、GOP 30 |

## 7. 首次完整部署

建议按“网络 → Windows 输入 → WSL 输出服务器 → 云端运维服务 → 板端程序”的顺序完成。

### 7.1 网络检查

在 WSL：

```bash
ip addr
ping -c 3 192.168.137.2
```

在 RK3568：

```bash
ip addr
ping -c 3 192.168.137.1
```

确保 Windows/WSL 主机到板端的 `8555/TCP` 和 `8554/TCP` 可达。若实际网段不同，
需要同步修改：

- `config/sensors.ini` 的五个 RTSP 输入 URL；
- `[stream_output].url`；
- `wsl/mediamtx.yml` 的 `webrtcAdditionalHosts`；
- 本文和现场客户端使用的 URL。

### 7.2 Windows：安装和配置 FFmpeg

安装 FFmpeg：

```powershell
winget install --id Gyan.FFmpeg -e
```

重新打开 PowerShell 后检查：

```powershell
ffmpeg -version
ffmpeg -hide_banner -list_devices true -f dshow -i dummy
```

查询当前摄像头能力：

```powershell
ffmpeg -hide_banner -list_options true -f dshow -i video="Integrated Camera"
```

当前验证设备应至少返回：

```text
pixel_format=yuyv422  min s=1280x720 fps=30  max s=1280x720 fps=30
```

`windows/start_all_cameras.ps1` 当前包含本机 WinGet FFmpeg 8.1.2 的绝对路径。若安装位置
不同，先执行：

```powershell
(Get-Command ffmpeg).Source
```

然后修改脚本中的 `$ffmpeg` 路径。

### 7.3 Windows：安装 MediaMTX

当前脚本固定使用：

```text
C:\Tools\MediaMTX\mediamtx.exe
C:\Tools\MediaMTX\mediamtx.yml
```

以当前下载文件为例，在 PowerShell 执行：

```powershell
New-Item -ItemType Directory -Force C:\Tools\MediaMTX | Out-Null
Copy-Item `
  C:\Users\Saturday\Downloads\mediamtx_v1.19.2_windows_amd64\mediamtx.exe `
  C:\Tools\MediaMTX\mediamtx.exe
Copy-Item `
  \\wsl.localhost\Ubuntu-22.04\home\saturday\RK3568_workspace\windows\mediamtx.yml `
  C:\Tools\MediaMTX\mediamtx.yml
```

首次部署，以管理员 PowerShell 放行板端访问端口：

```powershell
cd \\wsl.localhost\Ubuntu-22.04\home\saturday\RK3568_workspace\windows
powershell.exe -NoProfile -ExecutionPolicy Bypass `
  -File .\configure_mediamtx_firewall.ps1
```

启动 Windows MediaMTX：

```powershell
.\start_mediamtx.cmd
```

另开一个 PowerShell，启动五路摄像头发布：

```powershell
cd \\wsl.localhost\Ubuntu-22.04\home\saturday\RK3568_workspace\windows
powershell.exe -NoProfile -ExecutionPolicy Bypass `
  -File .\start_all_cameras.ps1
```

指定其他摄像头：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass `
  -File .\start_all_cameras.ps1 -DeviceName "USB Camera"
```

发布脚本只通过 `Ctrl+C` 停止，普通按键不会退出；FFmpeg 异常退出后脚本等待 2 秒自动恢复。

验证 Windows RTSP：

```powershell
Test-NetConnection 127.0.0.1 -Port 8555
ffprobe -v error -rtsp_transport tcp `
  -show_entries stream=codec_name,profile,width,height,avg_frame_rate `
  -of default=nw=1 rtsp://127.0.0.1:8555/camera1
```

停止 Windows MediaMTX：

```powershell
.\stop_mediamtx.cmd
```

### 7.4 WSL：安装和配置 MediaMTX

下载与当前配置匹配的 Linux amd64 MediaMTX 1.19.2，把可执行文件安装到用户 PATH：

```bash
mkdir -p "$HOME/.local/bin"
install -m 0755 /path/to/mediamtx "$HOME/.local/bin/mediamtx"
mediamtx --version
```

预期版本：

```text
v1.19.2
```

仓库默认位于 `$HOME/RK3568_workspace`。安装并启动用户级服务：

```bash
cd "$HOME/RK3568_workspace"
chmod +x wsl/start_mediamtx.sh wsl/install_wsl_services.sh
./wsl/install_wsl_services.sh
systemctl --user status rk_mediamtx.service --no-pager
```

`wsl/rk_mediamtx.service` 的 `ExecStart` 默认是
`%h/RK3568_workspace/wsl/start_mediamtx.sh`。如果仓库不在该路径，必须先修改 unit。

端口检查：

```bash
ss -ltnp | grep -E ':(8554|8889)\b'
ss -lunp | grep ':8189\b'
```

不要同时运行 `./wsl/start_mediamtx.sh` 和 `rk_mediamtx.service`，否则会出现：

```text
listen tcp :8554: bind: address already in use
```

出现该错误时先定位已有进程：

```bash
systemctl --user status rk_mediamtx.service --no-pager
pgrep -a mediamtx
ss -ltnp | grep ':8554\b'
```

### 7.5 WSL/服务器：部署远程运维服务

`cloud_server/` 可以和 WSL MediaMTX 部署在同一主机；两者端口和职责不同，不会混入同一个
媒体服务。安装基础依赖：

```bash
sudo apt update
sudo apt install -y python3 python3-pip mosquitto nginx curl
python3 -m pip install --user flask flask-cors paho-mqtt gunicorn
```

开发模式直接运行 Flask，适合联调：

```bash
cd "$HOME/RK3568_workspace/cloud_server"
chmod +x start.sh
./start.sh dev
```

访问：

```text
http://192.168.137.1:5000/
http://192.168.137.1:5000/api/status
```

生产模式使用 Gunicorn Unix socket 和 Nginx：

```bash
cd "$HOME/RK3568_workspace/cloud_server"
./start.sh production
./start.sh status
```

访问：

```text
http://192.168.137.1/
http://192.168.137.1/api/status
```

确保 RK3568 能访问服务器的 `1883/TCP` 和 `80/TCP`：

```bash
# 在 RK3568 执行
nc -vz 192.168.137.1 1883
nc -vz 192.168.137.1 80
```

注册当前设备：

```bash
curl -X POST http://192.168.137.1/api/devices \
  -H 'Content-Type: application/json' \
  -d '{"device_id":"rk3568_node_001","info":{"site_id":"site_001","fw_version":"1.0.0"}}'
```

示例 `cloud_server/config/mosquitto.conf` 使用 `allow_anonymous true`，只能用于隔离实验网。
生产部署必须先配置账户、ACL 和 TLS，再把板端 CA、证书和密钥路径写入远程 MQTT 配置。

### 7.6 WSL：配置交叉编译环境

工具链默认使用：

```text
/home/saturday/rk3568_linux_sdk
```

SDK 必须包含：

- `debian/binary` Debian 11 aarch64 sysroot；
- GCC 10.3 aarch64 工具链；
- 与板端 glibc 2.31 匹配的 CRT、libstdc++ 和系统库。

首次配置经过实机验证的 Release 视频基线构建目录：

```bash
cd "$HOME/RK3568_workspace"
cmake -S . -B build-aarch64 \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/rk3568-debian11.cmake \
  -DRK3568_SDK_ROOT=/home/saturday/rk3568_linux_sdk \
  -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_SQLITE=ON \
  -DENABLE_MQTT=ON \
  -DENABLE_REMOTE_MANAGEMENT=OFF
```

构建：

```bash
cmake --build build-aarch64 -j"$(nproc)"
```

当前仓库没有自动化测试用例；执行下面命令会显示 `No tests were found`：

```bash
ctest --test-dir build-aarch64 --output-on-failure
```

完整运维版本使用：

```bash
cmake -S . -B build-aarch64-remote \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/rk3568-debian11.cmake \
  -DRK3568_SDK_ROOT=/home/saturday/rk3568_linux_sdk \
  -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_SQLITE=ON \
  -DENABLE_MQTT=ON \
  -DENABLE_REMOTE_MANAGEMENT=ON
```

远程模块使用 `openssl/sha.h`、`libcrypto` 和 `nlohmann/json.hpp`。这些必须是 Debian
11/aarch64 目标依赖，不能误用 WSL 的 amd64 头文件和库。当前工作区的目标 sysroot 尚未包含
OpenSSL 开发头，且主程序还没有创建 `RemoteManager`；因此 `ON` 构建是远程集成入口，不是
当前已经完成实机验收的部署产物。正式启用前应完成第 14.8 节的接线和验收。

### 7.7 WSL：生成完整板端部署包

不要只复制 `build-aarch64/rk3568_inspection_terminal`。构建目录中的 RPATH 与安装后的
`$ORIGIN/../lib` 不同，单独复制可能加载错误版本的 MPP、RGA、FFmpeg 或 RKNN 库。

使用临时 staging 目录生成完整包：

```bash
cd "$HOME/RK3568_workspace"
stage_dir="$(mktemp -d /tmp/rk3568-stage.XXXXXX)"

DESTDIR="$stage_dir" \
  cmake --install build-aarch64 \
  --prefix /userdata/rk3568_inspection_terminal

mkdir -p deploy
tar -C "$stage_dir/userdata" -czf \
  deploy/rk3568_inspection_terminal-debian11.tar.gz \
  rk3568_inspection_terminal

sha256sum deploy/rk3568_inspection_terminal-debian11.tar.gz
du -h deploy/rk3568_inspection_terminal-debian11.tar.gz
rm -rf -- "$stage_dir"
```

部署包包含主程序、配置、模型、标签、运行库、systemd unit、安装脚本和文档。

### 7.8 上传并安装到 RK3568

从 WSL 上传：

```bash
scp deploy/rk3568_inspection_terminal-debian11.tar.gz \
  root@192.168.137.2:/userdata/
ssh root@192.168.137.2
```

在板端确认 `/userdata` 是独立可执行挂载：

```bash
findmnt /userdata
mount | grep ' /userdata '
df -h /userdata
```

首次安装或升级前建议备份当前程序与配置：

```bash
backup_dir="/userdata/rk3568_rollback/$(date +%Y%m%d-%H%M%S)"
mkdir -p "$backup_dir"
cp -a /userdata/rk3568_inspection_terminal/bin \
  /userdata/rk3568_inspection_terminal/config \
  "$backup_dir"/ 2>/dev/null || true
```

停止服务、解包并安装：

```bash
systemctl stop rk_video_ai.service 2>/dev/null || true
tar -xzf /userdata/rk3568_inspection_terminal-debian11.tar.gz \
  -C /userdata

cd /userdata/rk3568_inspection_terminal
./scripts/install_board_services.sh
./scripts/start_board_services.sh
```

安装脚本会：

- 安装 SQLite、Mosquitto 和必要的 V4L2 工具；
- 安装 `rk_video_ai.service`、`rkaiq_3A.service`；
- 启用 Mosquitto 和满足条件时的 RKAIQ；
- 默认禁用主程序开机启动；
- 由 `start_board_services.sh` 在本次会话启动主程序。

如需主程序开机自动启动：

```bash
systemctl enable rk_video_ai.service
```

恢复为默认手动启动：

```bash
systemctl disable rk_video_ai.service
```

## 8. 日常启动与停止

### 8.1 推荐启动顺序

1. 启动 Windows MediaMTX；
2. 启动 Windows 五路相机发布器；
3. 启动 WSL MediaMTX 用户服务；
4. 需要远程运维时，启动云端 Web/API 和 MQTT Broker；
5. 启动 RK3568 主服务；
6. 最后打开 RTSP/WebRTC 和运维 Web 客户端。

Windows：

```powershell
cd \\wsl.localhost\Ubuntu-22.04\home\saturday\RK3568_workspace\windows
.\start_mediamtx.cmd

# 在另一个 PowerShell 窗口
powershell.exe -NoProfile -ExecutionPolicy Bypass `
  -File .\start_all_cameras.ps1
```

WSL：

```bash
systemctl --user start rk_mediamtx.service

# 启用远程运维时
cd "$HOME/RK3568_workspace/cloud_server"
./start.sh production
```

RK3568：

```bash
systemctl start rk_video_ai.service
systemctl --no-pager --full status rk_video_ai.service
```

各模块支持断线恢复，所以顺序不是绝对要求；按以上顺序启动可以减少初始化阶段的离线日志。

### 8.2 停止

Windows 发布器：在运行窗口按 `Ctrl+C`。

Windows MediaMTX：

```powershell
.\stop_mediamtx.cmd
```

RK3568：

```bash
systemctl stop rk_video_ai.service
```

WSL：

```bash
systemctl --user stop rk_mediamtx.service

# 停止远程运维服务
cd "$HOME/RK3568_workspace/cloud_server"
./start.sh stop
```

## 9. 关键配置

配置文件：

```text
/userdata/rk3568_inspection_terminal/config/sensors.ini
```

仓库源文件为 `config/sensors.ini`。修改后重启主服务：

```bash
systemctl restart rk_video_ai.service
```

### 9.1 关键参数速查

| 配置段/参数 | 默认值 | 含义 |
|---|---:|---|
| `video_source_external*.url` | `:8555/cameraN` | 五路 Windows RTSP 输入 |
| `loader_rtsp_transport` | `tcp` | RTSP 传输方式 |
| `loader_max_ready_depth` | `8` | 接收突发时的硬上限 |
| `loader_target_ready_depth` | `1` | 消费后允许保留的前瞻帧数 |
| `video_source_imx415.fps` | `30` | IMX415 请求帧率 |
| `video_source_imx415.rotation` | `270` | IMX415 画面旋转 |
| `external_reuse_enable` | `false` | 禁止跨路复用结果，五路 RTSP 分别提交推理 |
| `specific_task_*.enable` | `false` | 六路额外特定任务占位；中央调度接入前保持关闭 |
| `mosaic_stream.width/height` | `1920/1080` | 最终分辨率 |
| `mosaic_stream.fps` | `30` | 合成和编码帧率 |
| `mosaic_stream.bitrate` | `12000000` | 最终 H.264 码率 |
| `stream_consume_latest_only` | `true` | 编码落后时直接取最新帧 |
| `rtsp_packet_queue_size` | `8` | 最终 RTSP 编码包队列 |
| `sync.threshold_ms` | `25` | 软件同步窗口 |
| `sync.queue_depth` | `4` | 每路同步历史深度 |
| `sync.source_stale_ms` | `500` | 判定离线并清除冻结帧 |
| `record.pre_seconds` | `3` | 事件前预录 |
| `record.post_seconds` | `3` | 事件后续录 |
| `record.max_clip_seconds` | `60` | 单文件最长时长 |
| `record.max_storage_mb` | `4096` | 录像最大占用 |
| `watchdog.enable` | `false` | 硬件看门狗总开关 |

### 9.2 推理模型分配

当前配置：

```ini
external_models = coco,ppe
imx415_models = coco,ppe
external_models_per_frame = 1
imx415_models_per_frame = 1
```

单核 NPU 每次只运行一个模型，多个模型轮转，避免同时执行导致排队延迟。每路
`inference_interval_ms=150`，当前约 6–7 次/秒提交。

camera1–camera5 和 IMX415 当前都使用 COCO/person + PPE，并分别处理自己的图像。两个
`models_per_frame` 都是 1，所以每路提交时在 COCO 与 PPE 之间轮转，而不是一次提交连续执行
两个模型。

另外，`sensors.ini` 为六路分别预留了默认关闭的额外任务段：

```text
[specific_task_camera1] ... [specific_task_camera5]
[specific_task_imx415]
```

每个占位都包含独立的模型/标签/版本、目标 FPS、截止时间、结果有效期和优先级。当前版本只
保存这些配置，不会加载空模型；完成中央 `InferenceScheduler/ModelRegistry` 后才能逐路启用。
旧的约 49% NPU 数据只覆盖两个活跃推理源；六路仍按 150 ms 提交的配置尚未通过容量验收，
只能短时验证，不能直接作为量产参数。

### 9.3 线程调度

`[thread_rt]` 将应用限制在 CPU1–3，预留 CPU0 给内核和中断；采集、RTSP 处理、拼接、
编码使用 RR 策略，录像、MQTT 和温控使用普通调度。

手工以普通用户运行可能缺少 `CAP_SYS_NICE`、`RLIMIT_RTPRIO` 和内存锁权限。生产运行应使用
systemd unit。

### 9.4 远程管理配置边界

远程命令连接与当前 `[mqtt]` 业务数据上传器是两个逻辑客户端。完整远程版本至少需要以下配置：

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

上述字段与 `MQTTCommandListener::Config` 对应；当前
`loadMQTTCommandConfig()` 仍是待接入函数，不能只向 `sensors.ini` 添加该段就认为远程代理
已经启动。必须同时完成第 14.8 节的初始化接线。

## 10. 验收

### 10.1 Windows 五路输入

```powershell
1..5 | ForEach-Object {
  ffprobe -v error -rtsp_transport tcp `
    -read_intervals %+5 -count_frames -select_streams v:0 `
    -show_entries stream=width,height,avg_frame_rate,nb_read_frames `
    -of default=nw=1 "rtsp://127.0.0.1:8555/camera$_"
}
```

每路应为 `1280×720`、`30/1`，5 秒读帧数约为 150，首帧和读取边界可能令结果略大。

### 10.2 板端服务和硬件

```bash
systemctl status mosquitto rkaiq_3A rk_video_ai --no-pager
/userdata/rk3568_inspection_terminal/scripts/board_hardware_status.sh
```

实时日志：

```bash
journalctl -u rk_video_ai.service -f |
  grep -E 'RuntimeStats|Metrics|FrameSync|Thermal|EventRecorder|reconnect'
```

启动日志应显示：

- camera1–camera5 均连接；
- RTSP 检测到 30 FPS；
- IMX415 请求和实际帧率约为 30；
- `2x3 mosaic topology ready: 6/6`；
- MPP 编码器初始化为 `1920x1080@30`。

### 10.3 WSL 最终 RTSP

```bash
ffprobe -v error -rtsp_transport tcp \
  -read_intervals %+10 -count_frames -select_streams v:0 \
  -show_entries stream=codec_name,profile,width,height,avg_frame_rate,nb_read_frames \
  -of default=nw=1 rtsp://127.0.0.1:8554/result
```

预期：

```text
codec_name=h264
profile=High
width=1920
height=1080
avg_frame_rate=30/1
```

### 10.4 WebRTC

Windows 浏览器打开：

```text
http://localhost:8889/result
```

或：

```text
http://192.168.137.1:8889/result
```

修改延迟配置或重启流后，应关闭旧页面再重新打开，避免浏览器保留旧 WebRTC 会话和抖动缓冲。

### 10.5 录像

```bash
find /userdata/rk3568_inspection_terminal/data/records \
  -maxdepth 1 -type f -ls
```

检查文件：

```bash
ffprobe -v error -select_streams v:0 \
  -show_entries stream=codec_name,width,height,duration \
  /userdata/rk3568_inspection_terminal/data/records/<FILE>.mp4
```

验证录像与 RTSP 输出解耦：

1. 正常触发一次录像；
2. 停止 WSL MediaMTX；
3. 等待板端 RTSP 输出进入重连；
4. 再次触发事件；
5. 确认本地 MP4 仍然正常完成。

### 10.6 SQLite 与 MQTT

```bash
find /userdata/rk3568_inspection_terminal/data/sqlite -name '*.db' -type f
sqlite3 \
  /userdata/rk3568_inspection_terminal/data/sqlite/edge_data_$(date +%Y%m%d).db \
  '.tables'
mosquitto_sub -h 127.0.0.1 -t 'rk3568/#' -v
```

### 10.7 远程 OTA 与运维

仅对 `ENABLE_REMOTE_MANAGEMENT=ON` 且完成第 14.8 节接线的构建执行。

云端健康检查：

```bash
curl -s http://192.168.137.1/api/status
mosquitto_sub -h 192.168.137.1 \
  -t 'devices/rk3568_node_001/#' -v
```

验收顺序：

1. 板端上线后，`status` retained 消息和 Web 设备状态可见；
2. 下发 `get_device_info`、`get_status`，确认 `command/response` 返回相同 `cmd_id`；
3. 下发一份无业务影响的配置，确认 SHA256、备份、版本记录和 `requires_restart`；
4. 执行配置回滚并比较文件哈希；
5. 上传测试模型，故意使用错误 SHA256，确认安装被拒绝且当前模型未变化；
6. 生成诊断包，确认日志、配置、指标和设备信息可解压；
7. 断开云端 Broker，确认视频、推理、录像和 SQLite 继续运行；恢复后远程代理重新连接；
8. 最后才在可维护窗口验证服务重启和整机重启命令。

## 11. 运行指标说明

主程序每 5 秒输出一条 `[RuntimeStats]` JSON。常用字段：

| 字段 | 含义 | 健康状态参考 |
|---|---|---|
| `cameraN.fps` | RTSP 处理帧率 | 接近 30 |
| `decode_queue_depth` | 当前硬解就绪队列 | 通常 0–1，瞬时 2 可接受 |
| `decode_queue_limit` | 队列硬上限 | 当前 8 |
| `decode_ready_age_ms` | 硬解完成到消费的驻留时间 | 应保持在少量帧周期内 |
| `decode_latency_drop_total` | 主动追新丢弃的旧帧 | 可缓慢增长，不应伴随持续掉帧 |
| `mosaic.output_fps` | 合成时钟 | 接近 30 |
| `mosaic.encoded_fps` | MPP 编码速率 | 接近 30 |
| `mosaic.sent_fps` | RTSP 发送速率 | 接近 30 |
| `mosaic.frame_age_ms` | 当前被编码帧的内部年龄 | 不应持续递增 |
| `frame_queue_depth` | 待编码帧 | 通常 0 |
| `rtsp_queue_depth` | 待发送 H.264 包 | 通常 0 |
| `rtsp_packet_drops` | 输出包队列丢弃 | 稳定网络下应为 0 |

单次 5 秒窗口可能显示 27–31 FPS。判断异常应观察多个窗口和累计帧数，不能只看一条日志。

## 12. 低延迟设计

### 12.1 Windows 输入

- DirectShow `-rtbufsize 4M`，约保留两帧 720p YUYV 数据；
- `-fflags nobuffer -flags low_delay`；
- x264 `veryfast + zerolatency`；
- 无 B 帧、`refs=1`、GOP 30；
- tee FIFO 只有 4 包，溢出时丢旧。

### 12.2 RK3568 RTSP 输入

- RTSP/TCP；
- `reorder_queue_size=0`；
- FFmpeg `nobuffer/low_delay`；
- MPP DMA-BUF 硬解码；
- 最大就绪深度 8，但消费者只保留 1 帧前瞻；
- 持续积压时主动丢弃最旧帧。

### 12.3 同步、合成和输出

- 同步历史队列用于吸收到达抖动，但每次选择最新公共时刻附近的帧；
- 合成端固定 30 Hz，不为短期慢源降低全局输出帧率；
- 编码线程启用 `consume_latest_only`，落后时不补发旧合成帧；
- RTSP 包队列缩短到 8；
- WSL 关闭 HLS/RTMP/SRT，只保留 RTSP 和 WebRTC。

### 12.4 如何正确测量延迟

最终 WebRTC 延迟包含：

```text
摄像头曝光/驱动
+ Windows 采集
+ H.264 编码
+ Windows MediaMTX
+ 网络
+ 板端解复用/硬解码
+ 同步/合成
+ 板端 H.264 编码
+ WSL MediaMTX
+ WebRTC 抖动缓冲和浏览器显示
```

比较 RTSP 和 IMX415 时，应在同一个最终 2×3 画面中同时拍摄毫秒时钟，多次测量并取中位数。
`RTSP 绝对延迟 - IMX415 绝对延迟` 才是 RTSP 输入链额外延迟；算术结果和测试轮次必须一致。

## 13. 整机性能与稳定性设计

本项目的优化目标不是让某个硬件单元长期跑满，而是在 30 FPS 约束下控制端到端延迟、
内存/句柄数量、温度和故障恢复时间。CPU、NPU 或 RGA 占用率低于 100% 并不表示链路没有
优化空间；实时系统更关注最慢阶段、队列驻留时间和 P95/P99 抖动。

### 13.1 硬件数据通路

| 阶段 | 主要实现 | 优化目的 |
|---|---|---|
| RTSP 输入 | FFmpeg 只做解复用，MPP 完成 H.264 硬解码 | 避免 CPU 软件解码 5 路 720p |
| IMX415 | V4L2 multiplanar + `VIDIOC_EXPBUF` 导出 DMA-BUF | 摄像头缓冲可直接交给 RGA/FrameHub |
| 推理预处理 | RGA 从 DMA fd 读入并写入 RKNN 输入内存 | 减少 NV12→RGB、resize 的 CPU 拷贝 |
| 六路汇聚 | FrameHub 独立槽位锁、共享租约和浅引用 | 不复制整帧，避免一条输入阻塞其他输入 |
| 合成 | RGA 按 2×3 ROI 缩放、旋转和写入画布 | 将大分辨率 resize/copy 从 CPU 移出 |
| 输出 | MPP H.264 编码，编码包同时供 RTSP 与事件录像消费 | 只编码一次，避免预览和录像重复编码 |

RGA 不可用时部分路径可以回退 OpenCV CPU 处理；实时量产配置应监控回退日志，因为 CPU
回退虽然保证可用性，但可能明显增加帧时和功耗。

### 13.2 FrameHub、同步与背压

FrameHub 是六路图像的集中交换中心：

- 每个源拥有独立 `Slot`、序号、条件变量、最新帧和同步历史队列；
- 帧快照同时保存 DMA 租约、capture monotonic 时间戳和检测元数据；
- `takeSynchronizedGroup()` 在时间窗内选择六路帧组，并丢弃无法再匹配的旧帧；
- Mosaic 同步连续失败时短暂回退“各路最新帧”，避免等待一条异常源拖住全部输出；
- 断流超过 `source_stale_ms` 后显示固定位置的 `OFFLINE`，不会拿冻结帧冒充实时画面。

解码、同步、合成和编码队列均有硬上限。满载时默认丢最旧帧、保留最新帧，而不是继续缓存。
这是实时预览中避免延迟从数百毫秒增长到数秒的核心策略。

### 13.3 NPU 调度与六路独立结果

- COCO/person 与 PPE 两个 RKNN INT8 模型由六路共同调用，但每路分别执行；
- `models_per_frame=1` 避免单帧连续占用 NPU 造成其他源饥饿；
- 当前 5 路 RTSP 虽是同一物理摄像头的复制流，仍分别执行相同任务并维护各自结果；
- 模型权重和运行时实例可以共享，但检测框不能跨视频源复用；
- 推理结果通过异步分发队列写入 SQLite/MQTT，慢存储或网络不会阻塞视频处理线程；
- 分发压力过高时动态增大采样间隔，优先保住实时视频和告警主链。

当前六路依靠各自推理线程争抢 NPU 锁，尚不能保证 person/PPE 任务在六路之间的公平性、
截止时间和热切换。目标实现采用 batch=1、六路最新帧邮箱、中央有界队列以及 EDF/DRR
调度，详见专项实施方案。

### 13.4 线程与内存运行时

`[thread_rt]` 对进程和关键线程分别设置 CPU 亲和性、`SCHED_RR` 优先级、nice 值和
`mlockall`。当前策略预留 CPU0 给内核/中断，把采集、解码、拼接、编码分布到 CPU1–3，
后台录像、MQTT 和温控使用普通调度。

这套配置的目标是减少关键路径被后台 I/O 抢占，而不是提高平均 CPU 使用率。现场修改前应同时
观察中断分布、线程运行队列和 P99 帧时间；错误的实时优先级可能反过来饿死网络、日志或
systemd 心跳。

### 13.5 温控、监控和故障恢复

| 机制 | 行为 |
|---|---|
| 预测性温控 | 根据温度和升温斜率提前降低推理提交率 |
| 分级热保护 | 65/75/85°C 默认进入轻/中/重度降载，带 4°C 回滞 |
| 运行遥测 | 采集 CPU、内存、磁盘、温度、NPU、RGA、DDR、FPS、帧龄和丢帧 |
| 输入恢复 | RTSP 读失败后关闭旧会话并按退避时间重连 |
| 服务恢复 | `rk_video_ai.service` 使用 `Restart=on-failure`，异常后 3 秒重启 |
| 硬件看门狗 | 可喂 `/dev/watchdog`；当前默认关闭，完成稳定性验证后再启用 |
| 优雅退出 | SIGINT/SIGTERM 先停止管线和后台线程，再释放 FrameHub DMA 租约和设备 |

调试崩溃时应保持硬件看门狗关闭并保留 core/journal；量产启用后，则用 systemd watchdog 与
硬件 watchdog 覆盖“进程失效”和“整机死锁”两类故障。

### 13.6 存储与网络稳定性

- SQLite 使用 WAL、批量事务、按天数据库和保留天数，推理线程不直接执行磁盘写入；
- 上传队列记录重试次数、最后错误和上传状态，失败数据可在网络恢复后补传；
- MQTT 使用 QoS 1、keepalive、指数退避和随机 jitter，避免批量设备同时重连形成惊群；
- 事件录像使用已编码 H.264 环形缓存，实现预录/后录而不增加编码器实例；
- 录像同时限制文件数、总容量和最小剩余空间，防止 `/userdata` 被写满；
- 单个持续告警片段有时长上限，异常 `.part` 文件不会无限增长。

## 14. 远程 OTA 与设备运维

### 14.1 组成与职责

| 组件 | 位置 | 职责 |
|---|---|---|
| Web 控制台 | `cloud_server/www/` | 设备、状态、命令和包管理界面 |
| REST API | `cloud_server/server.py` | 设备注册、命令编排、包 CRUD 和批量操作 |
| MQTT Broker | Mosquitto | 设备命令、状态、遥测、事件和 OTA 结果总线 |
| 包仓库 | `cloud_server/data/packages/` | `models/configs/apps/labels` 文件与 SHA256 |
| 远程代理 | `MQTTCommandListener` | 板端订阅、重连、状态上报和消息分发 |
| 命令路由 | `CommandHandler` | 解析命令、调度管理器、响应进度与结果 |
| OTA 管理器 | `ConfigManager`、`ModelManager`、`LabelManager` | 校验、备份、安装、版本信息和回滚 |
| 诊断收集 | `DiagnosticsCollector` | 系统、日志、配置、指标打包和数量保留 |

业务数据上传使用现有 `[mqtt]` 上传器；远程命令使用 `devices/{device_id}/...` 控制主题。
两者可以共用 Broker，也可以按安全域拆分为本地业务 Broker 和中心运维 Broker。

### 14.2 MQTT Topic

| 方向 | Topic | 用途 |
|---|---|---|
| 云端 → 板端 | `devices/{device_id}/command` | 通用远程命令 |
| 云端 → 板端 | `devices/{device_id}/config` | 配置下发入口 |
| 板端 → 云端 | `devices/{device_id}/status` | 在线状态、版本和配置哈希；retain |
| 板端 → 云端 | `devices/{device_id}/telemetry` | 运行遥测 |
| 板端 → 云端 | `devices/{device_id}/events` | 告警/业务事件 |
| 板端 → 云端 | `devices/{device_id}/command/response` | 命令接收或执行响应 |
| 板端 → 云端 | `devices/{device_id}/ota/progress/{cmd_id}` | OTA 执行进度 |
| 板端 → 云端 | `devices/{device_id}/ota/result/{cmd_id}` | OTA 最终结果 |

命令消息格式：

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

板端处理器当前已经实现：

```text
config_update      config_get       config_rollback
model_update       model_rollback   model_get_info
label_update       restart_service  reboot_device
collect_diagnostics                get_status
get_device_info
```

`config_validate`、`app_upgrade`、`app_check_update`、`app_get_version` 和 `factory_reset`
已经进入命令枚举，但尚未进入当前 `CommandHandler` 分发表。

### 14.3 REST API

| 方法 | 路径 | 用途 |
|---|---|---|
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

包接口的 `{type}` 当前使用单数：`model`、`config`、`app` 或 `label`。

### 14.4 上传包并下发模型

先上传模型，服务器会返回文件大小和 SHA256：

```bash
curl -X POST \
  http://192.168.137.1/api/packages/model/yolov8n_fire_smoke_v2.rknn \
  --data-binary @model/yolov8n_fire_smoke_int8.rknn
```

然后使用可从板端访问的绝对 URL 下发：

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

当前活动推理服务尚未注入 `ModelManager`，因此正式部署应使用 `apply_mode=restart`。只有完成
第 14.8 节的 RKNN 热重绑定后，才应使用 `hot_swap`。

### 14.5 配置、标签和诊断命令

配置更新：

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

标签更新：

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

状态、诊断和服务重启：

```bash
curl -X POST http://192.168.137.1/api/devices/rk3568_node_001/commands \
  -H 'Content-Type: application/json' \
  -d '{"cmd_type":"get_status","payload":{}}'

curl -X POST \
  http://192.168.137.1/api/devices/rk3568_node_001/diagnostics

curl -X POST \
  http://192.168.137.1/api/devices/rk3568_node_001/restart
```

`reboot` 会重启整块设备，应先确认命令目标、现场安全状态和本地录像已落盘。

### 14.6 OTA 更新与回滚流程

```text
上传包 → 服务器计算 SHA256 → MQTT 下发 cmd_id/URL/SHA256
       → 板端下载到 staging → 校验 → 备份当前版本 → 安装
       → 重启/热加载 → MQTT 上报 progress/result → 云端记录命令结果
                                              │
                                      失败时执行 rollback
```

- 配置更新保留版本记录并默认清理到最近 5 份备份；
- 模型更新保存当前模型的 `.backup`，回滚命令按模型类型恢复；
- 标签管理器在更新前备份现有标签，并提供回滚；
- 诊断包默认写入 `/userdata/rk3568_inspection_terminal/diagnostics`；
- 应用整包 OTA 仍需补齐 A/B 或版本目录切换、健康检查、失败自动回滚和断电恢复。

当前配置文件写入是直接覆盖，不是临时文件 `fsync + rename` 的原子提交。若要满足断电安全，
应在量产启用前升级为同文件系统原子替换，并在服务重启后执行健康检查再确认版本。

### 14.7 日常运维检查

云端：

```bash
cd "$HOME/RK3568_workspace/cloud_server"
./start.sh status
./start.sh logs
curl -s http://127.0.0.1/api/status
mosquitto_sub -h 127.0.0.1 -t 'devices/+/status' -v
mosquitto_sub -h 127.0.0.1 -t 'devices/+/ota/#' -v
```

板端：

```bash
systemctl status rk_video_ai mosquitto --no-pager
journalctl -u rk_video_ai.service -b -n 200 --no-pager
find /userdata/rk3568_inspection_terminal/diagnostics \
  -maxdepth 1 -type f -printf '%TY-%Tm-%Td %TH:%TM %s %p\n'
```

### 14.8 完整远程版本接入清单

远程模块已有独立实现，但当前默认视频入口未实例化它。把控制面正式接入主服务时需要完成：

1. 为目标 sysroot 补齐 aarch64 OpenSSL、`libcrypto` 和 nlohmann-json 开发文件，并在
   CMake 中正确链接；
2. 从配置文件加载独立远程 Broker、设备 ID、QoS、TLS、证书和上报周期；
3. 在 `InferenceService` 和 FrameHub 初始化完成后创建并启动 `RemoteManager`；
4. 将活动 `InferenceService` 注入 `ModelManager`，实现可失败回退的 RKNN 模型切换；
5. 绑定 `restart_service` 和 `reboot_device` 回调，并限制其运行身份和允许命令；
6. MQTT 发布回调必须保留调用方给出的原 Topic，不能把 progress/result 全部发布到 status；
7. 统一云端包类型和下载 URL，并确保板端收到绝对、可达的 HTTP(S) 地址；
8. 补齐应用 OTA/配置验证处理器，以及命令幂等、超时、重放保护和升级后健康确认；
9. 依次验证“下载失败、哈希错误、配置非法、模型加载失败、Broker 断开、升级中断、回滚失败”
   等故障注入场景。

### 14.9 生产安全要求

当前仓库默认配置面向隔离实验网。接入生产网络前至少需要：

- Mosquitto 禁止匿名访问，按设备设置用户名/证书和 Topic ACL；
- Web/API 增加 HTTPS、身份认证、RBAC、审计日志和请求速率限制；
- MQTT 启用 TLS 并验证服务端 CA；私钥权限限制为服务账户可读；
- SHA256 只能证明内容一致，不能证明发布者身份；OTA manifest/命令必须增加数字签名验证；
- 校验 `device_id`、时间戳、随机数和 `cmd_id`，拒绝过期或重复的高危命令；
- 大文件只允许来自可信 HTTPS 域名，禁止直接拼接未验证 URL 到 shell 命令；
- OTA 前检查磁盘空间、电源状态和当前告警，升级后执行健康检查，失败自动回滚。

## 15. 常见问题

### 15.1 PowerShell 禁止运行脚本或要求数字签名

脚本位于 `\\wsl.localhost\...` UNC 路径时，`RemoteSigned` 仍可能把它当成远程脚本。
在当前 PowerShell 进程使用 Bypass：

```powershell
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
.\start_all_cameras.ps1
```

或直接：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass `
  -File .\start_all_cameras.ps1
```

`Process` 作用域只影响当前窗口，不会永久修改系统策略。

### 15.2 PowerShell 中文乱码或语法报错

使用 Windows PowerShell 5.1 时，脚本应保存为 UTF-8 BOM。若出现中文变成乱码并提示缺少引号、
括号，先从仓库重新获取脚本，不要继续编辑损坏的文本。

语法检查：

```powershell
$errors = $null
[void][System.Management.Automation.Language.Parser]::ParseFile(
  (Resolve-Path .\start_all_cameras.ps1),
  [ref]$null,
  [ref]$errors
)
$errors
```

### 15.3 FFmpeg 找不到摄像头

设备名必须与 DirectShow 完全一致：

```powershell
ffmpeg -hide_banner -list_devices true -f dshow -i dummy
```

然后：

```powershell
.\start_all_cameras.ps1 -DeviceName "实际设备名称"
```

脚本已经处理 `"Integrated Camera"` 中的空格；不要手工改成 `video=Integrated`。

### 15.4 MediaMTX 提示端口已占用

Windows：

```powershell
Get-Process mediamtx -ErrorAction SilentlyContinue
Get-NetTCPConnection -LocalPort 8555 -State Listen
```

WSL：

```bash
systemctl --user status rk_mediamtx.service --no-pager
pgrep -a mediamtx
ss -ltnp | grep -E ':(8554|8889)\b'
```

不要为同一配置同时启动手工进程和 systemd 服务。

### 15.5 VLC 能拉流，但板端某些位置离线

依次检查：

```bash
# RK3568
ping -c 3 192.168.137.1
nc -vz 192.168.137.1 8555

ffprobe -v error -rtsp_transport tcp \
  rtsp://192.168.137.1:8555/camera1

journalctl -u rk_video_ai.service -b --no-pager |
  grep -E 'camera[1-5]|open input failed|reconnect|OFFLINE'
```

同时确认 Windows MediaMTX 中五个路径都有 publisher，而不是只验证了 camera1。

### 15.6 只有 25 FPS

先确认摄像头能力和脚本参数：

```powershell
ffmpeg -hide_banner -list_options true `
  -f dshow -i video="Integrated Camera"
```

再检查板端启动日志：

```bash
journalctl -u rk_video_ai.service -b --no-pager |
  grep -E 'detected frame rate|frame rate requested|actual'
```

最终配置中的 Windows 输入、IMX415、合成、编码都必须是 30 FPS。

### 15.7 延迟逐渐增大

确认 Windows FFmpeg 当前命令行包含 `-rtbufsize 4M`，并检查板端：

```bash
journalctl -u rk_video_ai.service --since '-30 seconds' --no-pager |
  grep '\[RuntimeStats\]'
```

重点查看：

- `decode_queue_depth` 是否长期大于 1；
- `decode_ready_age_ms` 是否持续增大；
- `mosaic.frame_age_ms` 是否持续增大；
- `frame_queue_depth`、`rtsp_queue_depth` 是否长期非零；
- 是否存在多个 FFmpeg 或 MediaMTX 实例。

浏览器侧关闭旧页面后重新连接 WebRTC。

### 15.8 RTSP 和 IMX415 看起来没有真正同步

这是当前软件同步的已知边界。RTSP 的源端真实采集时间没有随码流传到板端，当前只能按映射
PTS 和板端到达时间对齐。需要真实采集同步时应接入 PTP/硬件触发和源时间戳，详见第 3 节。

### 15.9 WebRTC 无画面，但 RTSP 正常

检查 WSL：

```bash
systemctl --user status rk_mediamtx.service --no-pager
ss -ltnp | grep ':8889\b'
ss -lunp | grep ':8189\b'
```

如果从其他主机访问，还需确保 `8889/TCP`、`8189/UDP` 可达，并把访问地址加入
`webrtcAdditionalHosts`。

### 15.10 主程序异常退出

```bash
systemctl status rk_video_ai.service --no-pager
journalctl -u rk_video_ai.service -b -n 200 --no-pager
coredumpctl list rk3568_inspection_terminal
```

`Restart=on-failure` 会在 3 秒后恢复。不要在调试阶段同时开启硬件看门狗，否则整机重启会丢失
故障现场。

### 15.11 动态库缺失

```bash
export LD_LIBRARY_PATH=/userdata/rk3568_inspection_terminal/lib:$LD_LIBRARY_PATH
ldd /userdata/rk3568_inspection_terminal/bin/rk3568_inspection_terminal |
  grep 'not found'
```

应重新部署完整 tar 包，而不是逐个补复制 `.so`。

### 15.12 录像占用过大

```bash
du -sh /userdata/rk3568_inspection_terminal/data/records
find /userdata/rk3568_inspection_terminal/data/records \
  -maxdepth 1 -type f | wc -l
```

默认最多 200 个文件、总量 4096 MB，并至少保留 512 MB 空闲空间。

## 16. 本地升级、回滚和清理

### 16.1 常规升级

1. 在 WSL 重新交叉编译和打包；
2. 校验 tar 包 SHA256；
3. 上传到 `/userdata`；
4. 备份当前 `bin/` 和 `config/`；
5. 停止服务；
6. 解包覆盖程序文件；
7. 运行安装脚本并重新启动；
8. 完成第 10 节验收。

数据目录不会包含在部署 tar 包内，正常覆盖安装不会删除已有录像和 SQLite 数据。

### 16.2 回滚

若只需回滚程序和配置：

```bash
systemctl stop rk_video_ai.service
cp -a /userdata/rk3568_rollback/<BACKUP>/bin \
  /userdata/rk3568_rollback/<BACKUP>/config \
  /userdata/rk3568_inspection_terminal/
systemctl start rk_video_ai.service
```

如果同时修改过运行库、模型或 systemd unit，应保存并重新部署上一版完整 tar 包。

### 16.3 清理

```bash
cd /userdata/rk3568_inspection_terminal
./scripts/clean_board_install.sh
```

警告：清理脚本会删除整个
`/userdata/rk3568_inspection_terminal`，包括 `data/records` 和 `data/sqlite`。
执行前必须先备份业务数据。

## 17. 相关文档

- [Agent 执行与监督规范](AGENTS.md)
- [RK3568、Windows 与 WSL 部署操作手册](docs/RK3568与WSL部署操作手册.md)
- [低延迟与同步方案](docs/LOW_LATENCY_SYNC_PLAN.md)
- [项目优化报告](docs/PROJECT_OPTIMIZATION_REPORT.md)
- [优化建议](docs/OPTIMIZATION_SUGGESTIONS.md)
- [远程 OTA 管理计划](docs/REMOTE_OTA_MANAGEMENT_PLAN.md)
- [六路独立推理、低延迟与远程运维实施方案](docs/six_stream_inference/SIX_STREAM_INFERENCE_LATENCY_REMOTE_OPS_PLAN.md)
- [实施与运行监督 TODO](docs/six_stream_inference/IMPLEMENTATION_AND_OPERATIONS_TODO.md)
- [第三方依赖说明](lib/README.md)
