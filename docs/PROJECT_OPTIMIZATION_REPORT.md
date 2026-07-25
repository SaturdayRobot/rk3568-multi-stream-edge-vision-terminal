# RK3568 双路视频 AI 巡检终端优化报告

生成日期：2026-07-09  
项目路径：`/home/saturday/RK3568_workspace`

## 1. 当前项目定位

本项目已经具备较扎实的边缘 AI 工程基础：

- RK3568 板端双路视频接入：
  - A 路：外部 Windows 摄像头 / H.264 / MPP 解码；
  - B 路：板载 IMX415 / V4L2 / DMA-BUF；
- RGA 硬件合成与预处理；
- RKNN 三模型推理：
  - COCO；
  - Fire/Smoke；
  - PPE；
- MPP H.264 编码输出；
- RTSP / WebRTC 结果流；
- SQLite 本地存储；
- MQTT 数据上传与健康心跳；
- 事件录像；
- systemd 服务化部署；
- 温控与运行统计；
- 硬件 watchdog 与 systemd watchdog 代码基础。

整体来看，本项目已经不是普通 demo，而是一个具备产品雏形的边缘智能巡检终端。后续优化重点不应只放在继续堆模型，而应转向“长期稳定运行、远程运维、事件闭环、安全交付、规模部署”。

## 2. 当前关键优化进展

### 2.1 IMX415 推理链路已改为硬件直通

当前 IMX415 管线已从旧链路：

```text
V4L2 DMA-BUF
  -> RGA 转 cv::Mat BGR
  -> infer(cv::Mat)
  -> 模型预处理
  -> RKNN
```

优化为：

```text
V4L2 DMA-BUF
  -> inference_dma_frame_
  -> inferFromFd()
  -> RGA 旋转 / 缩放 / YUV 转 RGB
  -> RKNN 绑定输入 DMA-BUF
  -> NPU
```

收益：

- 减少中间 BGR 帧物化；
- 减少 CPU 参与；
- 避免重复预处理；
- 与 A 路外部视频的 FD 直通推理链路统一；
- 支持 NV12 / NV21、色彩空间和 0/90/180/270° 旋转；
- 检测坐标按旋转后逻辑尺寸进行 letterbox 映射。

### 2.2 已清理的旧路径

已移除或不再保留以下旧逻辑：

- `DMA-BUF -> cv::Mat` 推理支路；
- `convertFrame()`；
- `processFromFd(..., cv::Mat&)`；
- `processRgaFd()`；
- `rotateBgr()`；
- IMX415 推理用 `processing_width / processing_height` 配置。

## 3. 长时间不间断运行能力评估

### 3.1 当前已有机制

| 能力 | 当前状态 | 说明 |
|---|---|---|
| systemd 自动重启 | 已有 | `Restart=on-failure`，进程异常退出会重启 |
| 硬件 watchdog | 代码已有 | 支持 `/dev/watchdog`，但配置默认关闭 |
| systemd watchdog | 代码有雏形 | 主循环会调用 `sd_notify("WATCHDOG=1")`，但 service 尚未启用 `WatchdogSec` |
| MQTT 健康心跳 | 已有 | 支持周期性健康上报 |
| 温控降载 | 已有 | NPU 温度过高时可跳过推理 |
| RuntimeStats | 已有 | 主循环周期性输出运行统计 |

### 3.2 当前不足

当前 watchdog 机制主要问题是“无条件喂狗”：

```text
只要主线程还在运行
  -> 每 5 秒 kickWatchdog()
  -> 即使某个关键业务线程卡死，也可能继续喂狗
```

这意味着当前机制能覆盖：

- 主进程崩溃；
- 主线程完全卡死；
- 系统级严重死锁；
- 硬件 watchdog 打开后的整机级挂死。

但不能可靠覆盖：

- RTSP 管线卡死；
- IMX415 长时间无帧；
- NPU 推理线程卡住；
- 编码线程卡住；
- 输出画面冻结；
- MQTT 队列持续堆积；
- 磁盘写满；
- 内存泄漏但尚未崩溃；
- 事件录像线程异常退出；
- 设备部分功能失效但主进程仍存活。

### 3.3 建议改造：HealthSupervisor

建议新增 `HealthSupervisor`，让 watchdog 喂狗行为与真实业务健康绑定。

目标链路：

```text
各业务模块上报 heartbeat / metrics
  -> HealthSupervisor 聚合判断
  -> 健康：喂硬件 watchdog + systemd WATCHDOG=1
  -> 不健康：主动退出或停止喂狗
  -> systemd 重启进程 / 硬件 watchdog 复位整机
```

建议检查项：

- IMX415 最近 N 秒是否有新帧；
- A 路 RTSP 是否在线或处于可恢复重连状态；
- mosaic 输出 FPS 是否大于阈值；
- MPP 编码 FPS 是否大于阈值；
- RTSP/WebRTC 输出是否存在持续丢包；
- NPU 推理线程是否有 heartbeat；
- 推理跳过是否为合理原因，例如温控；
- FrameHub 最新帧年龄是否超限；
- MQTT 队列是否持续堆积；
- SQLite 写入是否持续失败；
- 录像目录磁盘空间是否不足；
- 温度是否进入危险区；
- 关键 worker 线程是否长时间无响应。

建议 systemd 配置升级：

```ini
[Service]
Type=notify
WatchdogSec=20
Restart=always
RestartSec=3
StartLimitIntervalSec=300
StartLimitBurst=10
```

量产阶段建议打开硬件 watchdog：

```ini
[watchdog]
enable = true
device = /dev/watchdog
timeout_sec = 30
```

## 4. 企业级能力建设方向

### 4.1 告警事件闭环

当前项目已经能检测和录像，但应进一步形成完整事件闭环。

建议新增统一事件中心：

- 火焰 / 烟雾事件；
- PPE 缺失事件；
- 人员闯入事件；
- 摄像头断流事件；
- 设备过温事件；
- 磁盘空间不足事件；
- 推理服务异常事件。

每个事件建议包含：

- 事件 ID；
- 设备 ID；
- 发生时间；
- 事件类型；
- 严重级别；
- 置信度；
- 模型名称与版本；
- 关联截图；
- 事件前后录像；
- 当前设备健康快照；
- 处理状态。

事件状态建议：

```text
new -> acknowledged -> resolved
                 \-> ignored
                 \-> false_positive
```

这是项目从“AI 检测程序”变成“巡检产品”的关键一步。

### 4.2 远程设备运维平台

建议建设轻量 Web Dashboard 或云端管理服务。

核心页面：

- 设备列表；
- 在线 / 离线状态；
- 当前版本；
- 模型版本；
- 摄像头状态；
- NPU / CPU / 内存 / 磁盘 / 温度；
- 当前 RTSP / WebRTC 地址；
- 最近告警；
- 最近重启原因；
- 日志下载；
- 远程重启服务；
- 远程下发配置。

建议最小架构：

```text
RK3568 终端
  -> MQTT/HTTP 上报状态和事件
  -> 服务端存储设备与告警
  -> Web Dashboard 展示与操作
  -> 服务端下发配置 / 重启 / 模型切换命令
```

### 4.3 OTA 升级体系

建议将 OTA 分三层：

1. 应用 OTA：
   - 主程序；
   - systemd 服务；
   - 脚本；
   - 配置模板。

2. 模型 OTA：
   - `.rknn` 文件；
   - label 文件；
   - 模型 manifest；
   - SHA256 校验；
   - 目标平台校验。

3. 配置 OTA：
   - `sensors.ini`；
   - 阈值；
   - 规则；
   - 视频源；
   - MQTT 参数。

企业级 OTA 必须具备：

- 版本号；
- SHA256 校验；
- 签名校验；
- 安装前备份；
- 启动失败自动回滚；
- 更新日志；
- 更新结果上报；
- 灰度发布能力。

### 4.4 安全加固

建议补齐：

- MQTT TLS；
- 每台设备独立 Token / 证书；
- OTA 包签名校验；
- 配置文件权限控制；
- 敏感字段加密；
- systemd 安全限制；
- 日志脱敏；
- 防止录像目录无限增长；
- 本地 API 认证；
- 设备唯一 ID 管理。

systemd 可考虑增加：

```ini
NoNewPrivileges=true
PrivateTmp=true
ProtectSystem=full
ProtectHome=true
ReadWritePaths=/userdata/rk3568_inspection_terminal
```

需要注意：硬件访问类程序不能盲目开启过严沙箱，应逐项验证 V4L2、RGA、MPP、RKNN、MQTT、SQLite 是否仍可访问。

### 4.5 统一健康报告与诊断包

建议统一健康报告结构：

```json
{
  "device_id": "rk3568_node_001",
  "version": "1.0.0",
  "uptime_sec": 123456,
  "temperature": 62.3,
  "cpu_usage": 41.2,
  "memory_usage": 58.1,
  "disk_usage": 72.5,
  "npu_infer_fps": 6.4,
  "video_output_fps": 25.0,
  "rtsp_connected": true,
  "imx415_online": true,
  "event_queue_depth": 12,
  "mqtt_connected": true
}
```

建议新增一键诊断脚本：

```bash
scripts/collect_diagnostics.sh
```

诊断包内容：

- 当前配置；
- systemd 状态；
- 最近 journal 日志；
- RuntimeStats；
- 模型 hash；
- 主程序版本；
- 磁盘空间；
- 温度信息；
- V4L2 设备状态；
- RGA / MPP / RKNN 版本；
- 最近崩溃或重启原因。

### 4.6 模型生命周期管理

建议为每个模型增加 manifest：

```json
{
  "name": "fire_smoke",
  "version": "2026.07.09",
  "target": "rk3568",
  "input_size": "640x640",
  "classes": ["smoke", "fire"],
  "sha256": "...",
  "threshold": 0.45
}
```

建议能力：

- 模型版本管理；
- 模型 SHA256 校验；
- 模型目标平台校验；
- 每路视频独立启用模型；
- 每模型独立阈值；
- 模型灰度切换；
- 误报样本回收；
- 事件样本导出；
- 模型效果统计。

### 4.7 边缘规则引擎

建议在检测结果和事件之间增加规则层。

示例：

```ini
[rule.fire]
enabled = true
min_duration_ms = 1500
cooldown_sec = 60
min_confidence = 0.55

[rule.ppe]
enabled = true
roi = 100,200,900,800
min_duration_ms = 3000
cooldown_sec = 120
```

支持规则：

- 持续时间过滤；
- 冷却时间；
- ROI 区域；
- 最小置信度；
- 多模型组合告警；
- 按时间段启用不同阈值；
- 事件去重；
- 告警升级。

### 4.8 质量体系

建议补齐：

- 单元测试：
  - 配置解析；
  - 事件去重；
  - 坐标映射；
  - MQTT payload；
  - SQLite 写入；
  - HealthSupervisor 判定。

- 回放测试：
  - 固定视频输入；
  - 固定事件数量；
  - 固定性能阈值。

- 稳定性测试：
  - 24h / 72h / 168h 烤机；
  - RTSP 断流恢复；
  - IMX415 拔插或异常；
  - MQTT broker 断开；
  - 磁盘写满；
  - 温度升高；
  - 模型加载失败；
  - 网络抖动；
  - systemd 重启。

- 性能基准：
  - 双路输入 FPS；
  - 输出 FPS；
  - 编码 FPS；
  - 推理 FPS；
  - 端到端延迟；
  - CPU / 内存 / 温度；
  - RGA / NPU 耗时。

## 5. 推荐实施优先级

### P0：稳定运行闭环

目标：设备能 7×24 小时无人值守运行。

建议任务：

1. 实现 `HealthSupervisor`；
2. systemd 启用 `Type=notify` 和 `WatchdogSec`；
3. 量产配置打开硬件 watchdog；
4. 主循环只在健康状态下喂狗；
5. 关键线程增加 heartbeat；
6. 增加磁盘空间、帧龄、FPS、MQTT 队列、推理状态监控；
7. 增加异常主动退出策略，让 systemd 接管恢复。

### P1：事件闭环

目标：从检测结果升级为可处理业务事件。

建议任务：

1. 新增事件表；
2. 新增事件状态；
3. 事件绑定截图和录像；
4. MQTT 上传事件；
5. 事件去重；
6. 事件冷却；
7. 事件查询接口或导出工具。

### P2：远程运维

目标：支持多设备管理。

建议任务：

1. 统一健康报告；
2. 设备在线状态；
3. 日志下载；
4. 配置下发；
5. 远程重启；
6. Web Dashboard。

### P3：OTA

目标：支持现场批量升级。

建议任务：

1. 应用包升级；
2. 模型升级；
3. 配置升级；
4. SHA256 校验；
5. 签名校验；
6. 回滚；
7. OTA 结果上报。

### P4：安全和质量体系

目标：达到企业交付标准。

建议任务：

1. MQTT TLS；
2. 设备证书；
3. systemd 安全加固；
4. 自动化测试；
5. 回放测试；
6. 烤机测试；
7. 诊断包。

## 6. 最小企业级版本建议

如果希望尽快形成一个“可演示、可交付、可解释价值”的版本，建议最小企业级版本包含：

- 双路稳定输出；
- FD 直通推理；
- 事件中心；
- 事件录像；
- MQTT 事件上传；
- 健康心跳；
- HealthSupervisor；
- systemd watchdog；
- 硬件 watchdog；
- 日志诊断包；
- OTA 预留接口；
- 基础 Web Dashboard。

此版本可以定位为：

> RK3568 边缘 AI 安全巡检终端，支持双路视频接入、多模型实时识别、事件录像、远程状态上报和无人值守运行。

## 7. 结论

本项目目前已经具备成为企业级边缘 AI 产品的基础。下一阶段最重要的不是继续增加单点算法，而是补齐以下闭环：

```text
稳定运行闭环
  + 事件业务闭环
  + 远程运维闭环
  + OTA 交付闭环
  + 安全与质量闭环
```

建议优先从 `HealthSupervisor + Watchdog 门控 + 事件闭环` 开始。这三项完成后，项目会从“能跑的工程系统”明显升级为“能长期部署、能产生业务价值、能现场维护”的企业级边缘智能终端。
