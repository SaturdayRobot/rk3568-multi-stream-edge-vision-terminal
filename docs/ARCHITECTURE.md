# 系统架构详解

本文档详细说明 RK3568 六路视频 AI 巡检终端的架构设计、数据流、管线组件和时间戳机制。

## 1. 系统架构概览

### 1.1 三层架构

系统由三个相互协作的层次组成：

| 层次 | 职责 | 组件 |
|------|------|------|
| **视频与 AI 数据面** | 视频采集、解码、推理、合成、编码、推流 | StreamLoader, V4L2CameraPipeline, FrameHub, MosaicStreamPipeline, EncodedMediaService |
| **远程运维控制面** | 命令下发、状态上报、OTA 更新、诊断 | MQTTCommandListener, CommandHandler, ConfigManager, ModelManager, LabelManager, DiagnosticsCollector |
| **设备可靠性与性能层** | 温控、调度、存储、看门狗 | HealthSupervisor, InferenceScheduler, EventRecorder, SQLiteStore |

### 1.2 网络拓扑

```
┌──────────────────────────────────────────────────────────────────────────────┐
│ Windows 主机                                                                  │
│ Integrated Camera ── DirectShow ── FFmpeg x264 ── MediaMTX :8555           │
│                                              ├─ /camera1                    │
│                                              ├─ /camera2                    │
│                                              ├─ /camera3                    │
│                                              ├─ /camera4                    │
│                                              └─ /camera5                    │
└──────────────────────────────────────────────────────────────────────────────┘
                                    │ 5× RTSP/TCP H.264
                                    ▼
┌──────────────────────────────────────────────────────────────────────────────┐
│ RK3568 板端 (192.168.137.2)                                                 │
│                                                                              │
│ 5× RTSP ─ StreamLoader ─ MPP H.264 硬解码 ── DMA-BUF ──┐                   │
│                                                          │                   │
│ IMX415 ─ V4L2/DMA-BUF ─ RKAIQ 3A ──────────────────────┤                   │
│                                                          ▼                   │
│ ┌──────────────────────── FrameHub ────────────────────────────────┐       │
│ │ 六路独立槽位 · DMA帧租约 · 时间戳/检测元数据 · 同步历史队列       │       │
│ │ takeSynchronizedGroup()：按时间窗集中选择六路同步帧组            │       │
│ └────────────────────────────────┬──────────────────────────────────┘       │
│                                  ▼                                          │
│ MosaicStreamPipeline：RGA 2×3 合成 → OSD → MPP H.264 30 FPS/12 Mbps        │
│                                  │                                          │
│ ┌──────────────┬─────────────────┼──────────────────┐                      │
│ ▼              ▼                 ▼                  ▼                      │
│ RTSP 推流   事件录像      SQLite 存储          MQTT 上报                     │
└──────────────────────────────────────────────────────────────────────────────┘
                                    │
                                    ▼
┌──────────────────────────────────────────────────────────────────────────────┐
│ WSL/运维服务器 (192.168.137.1)                                               │
│                                                                              │
│ MediaMTX :8554 ── RTSP 拉流 / WebRTC :8889 ── 浏览器                        │
│ Mosquitto :1883 ── MQTT Broker ── Flask/Nginx Web API                      │
└──────────────────────────────────────────────────────────────────────────────┘
```

### 1.3 两个 MediaMTX 的职责分离

| 位置 | 端口 | 职责 |
|------|------|------|
| Windows MediaMTX | `8555/TCP` | 模拟 5 路工业 RTSP 摄像头，只向 RK3568 提供 `/camera1~5` |
| WSL MediaMTX | `8554/TCP`、`8889/TCP`、`8189/UDP` | 接收板端 `/result`，向 RTSP/WebRTC 客户端转发最终合成流 |

## 2. 六路视频数据流

### 2.1 完整数据处理流水线

```
┌─────────────────────────────────────────────────────────────────────────────┐
│                           六路视频数据处理流水线                              │
├─────────────────────────────────────────────────────────────────────────────┤
│                                                                             │
│  camera1 ──────────────────────────────────────────────────────────────────│
│    │  RTSP/TCP H.264                                                        │
│    ▼  [StreamLoader]                                                        │
│  FFmpeg demuxer ── MPP H.264 硬解码 ── DMA-BUF ── [VisibleRtspPipeline]    │
│    │  ── RGA resize/NV12→RGB ── RKNN COCO/PPE 推理 ── 结果分发            │
│    ▼                                                                        │
│  camera2 ──────────────────────────────────────────────────────────────────│
│    │  (同上，独立通道)                                                       │
│  camera3 ──────────────────────────────────────────────────────────────────│
│    │  (同上，独立通道)                                                       │
│  camera4 ──────────────────────────────────────────────────────────────────│
│    │  (同上，独立通道)                                                       │
│  camera5 ──────────────────────────────────────────────────────────────────│
│    │  (同上，独立通道)                                                       │
│  IMX415 ───────────────────────────────────────────────────────────────────│
│    │  V4L2 multiplanar + DMA-BUF                                            │
│    ▼  [V4L2CameraPipeline]                                                  │
│  RKAIQ 3A ── DMA-BUF ── RGA 旋转/缩放 ── RKNN COCO/PPE 推理 ── 结果分发 │
│    │                                                                        │
│    ▼                                                                        │
│  [FrameHub] ── 六路帧同步中枢 ── takeSynchronizedGroup()                    │
│    │  每个源独立 Slot、独立锁、同步历史队列                                   │
│    ▼                                                                        │
│  [MosaicStreamPipeline]                                                     │
│    │  RGA 2×3 批量合成 ── OSD 叠加 ── MPP H.264 编码                      │
│    ▼                                                                        │
│  [EncodedMediaService]                                                       │
│    │  RTSP 推流 ── /result                                                  │
│    ▼                                                                        │
│  [EventRecorder]                                                           │
│    │  预录/后录、环形缓冲                                                   │
│    ▼                                                                        │
│  [SQLiteStore] + [MQTTUploader]                                             │
│    │  WAL 批量写入 ── 异步上报                                               │
│    ▼                                                                        │
└─────────────────────────────────────────────────────────────────────────────┘
```

### 2.2 关键设计原则

1. **六路独立推理**：每路视频源独立执行推理，不复用其他路检测结果
2. **DMA-BUF 零拷贝**：硬件缓冲直通传递，避免 CPU 像素拷贝
3. **中央同步枢纽**：FrameHub 统一管理六路帧同步
4. **低延迟丢旧策略**：队列满时主动丢弃过时帧，不累积延迟

## 3. 各管线组件详解

### 3.1 组件职责表

| 管线类 | 职责 | 关键方法 | 线程模型 |
|--------|------|----------|----------|
| `StreamLoader` | RTSP 拉流、解复用 | `pullFrame()`、`reconnect()` | 独立拉流线程 |
| `VisibleRtspPipeline` | RTSP 解码、RGA预处理、推理提交 | `decodeAndInfer()`、`updateToHub()` | 解码线程 + 推理线程 |
| `V4L2CameraPipeline` | IMX415 采集、3A处理、DMA导出 | `captureFrame()`、`exportDma()` | 采集线程 + 推理线程 |
| `FrameHub` | 六路帧同步中枢 | `update()`、`takeSynchronizedGroup()` | 无锁设计（per-slot锁） |
| `MosaicStreamPipeline` | RGA 2×3 合成、OSD、编码 | `composeFrame()`、`rgaBatchCompose()` | 合成线程 |
| `EncodedMediaService` | RTSP 封包、推流 | `encode()`、`publish()` | 编码线程 + 推流线程 |
| `EventRecorder` | 事件录像、预录/后录 | `trigger()`、`onEncodedPacket()` | 事件线程 |
| `InferenceService` | RKNN 模型管理、推理执行 | `inferFromFd()`、`executeJob()` | 推理工作线程池 |
| `InferenceScheduler` | 中央 EDF+DRR 调度 | `submit()`、`schedule()` | 独立调度线程 |

### 3.2 各管线输入输出

```
VisibleRtspPipeline:
  输入: RTSP 流 URL (rtsp://192.168.137.1:8555/cameraN)
  输出: FrameHub Slot (DMA 帧 + 检测结果)

V4L2CameraPipeline:
  输入: /dev/video0 (IMX415)
  输出: FrameHub Slot (DMA 帧 + 检测结果)

MosaicStreamPipeline:
  输入: FrameHub 六路快照
  输出: 编码后 H.264 包 → RTSP 推流 + 录像

InferenceService:
  输入: DMA fd + 模型类型
  输出: detect_result_group_t (检测框、类别、置信度)

InferenceScheduler:
  输入: 6路 × 4类任务提交
  输出: 调度决策 → NpuInferenceWorker 执行
```

### 3.3 线程模型

```
┌─────────────────────────────────────────────────────────────────────────────┐
│                              线程模型                                        │
├─────────────────────────────────────────────────────────────────────────────┤
│                                                                             │
│  StreamLoader × 5      RTSP 解码线程 × 5    推理提交线程 × 5               │
│  ─────────────────────────────────────────────────────────────────────────  │
│                                                                             │
│  V4L2CameraPipeline    采集线程 × 1         推理提交线程 × 1               │
│  ─────────────────────────────────────────────────────────────────────────  │
│                                                                             │
│  FrameHub               Slot 更新（per-slot 锁）                             │
│  ─────────────────────────────────────────────────────────────────────────  │
│                                                                             │
│  MosaicStreamPipeline  合成线程 × 1                                         │
│  ─────────────────────────────────────────────────────────────────────────  │
│                                                                             │
│  EncodedMediaService   编码线程 × 1          推流线程 × 1                 │
│  ─────────────────────────────────────────────────────────────────────────  │
│                                                                             │
│  EventRecorder         事件处理线程 × 1                                      │
│  ─────────────────────────────────────────────────────────────────────────  │
│                                                                             │
│  InferenceScheduler    调度线程 × 1          NpuInferenceWorker × 1        │
│  ─────────────────────────────────────────────────────────────────────────  │
│                                                                             │
│  HealthSupervisor       健康检查线程 × 1                                      │
│  ─────────────────────────────────────────────────────────────────────────  │
│                                                                             │
│  MetricsCollector      指标收集线程 × 1                                      │
│                                                                             │
└─────────────────────────────────────────────────────────────────────────────┘
```

## 4. 时间戳处理机制

### 4.1 T0~T4 五点打点

系统采用 **T0~T4 五点打点** 机制，实现微秒级端到端延迟追踪：

```cpp
struct FrameOverlay {
    // T0~T4 五点打点（单调时钟纳秒）
    int64_t t0_capture_mono_ns;   // T0: 传感器曝光 / 源端采集时刻
    int64_t t1_source_enc_mono_ns; // T1: 源端 H.264 编码输出时刻
    int64_t t2_mpp_dec_mono_ns;   // T2: RK3568 MPP 解码输出时刻
    int64_t t3_framehub_select_mono_ns; // T3: FrameHub 选帧合成时刻
    int64_t t4_mpp_enc_mono_ns;   // T4: MPP 编码输出时刻
    // ...
};
```

### 4.2 各阶段延迟计算

| 延迟指标 | 计算公式 | 含义 |
|----------|----------|------|
| `source_enc` | T1 - T0 | 源端采集到编码耗时 |
| `net_dec` | T2 - T1 | 网络传输 + 解码耗时 |
| `dec_to_select` | T3 - T2 | 解码到 FrameHub 选帧耗时 |
| `capture_to_select` | T3 - T0 | 采集到选帧总耗时 |
| `select_to_render` | T4 - T3 | 选帧到渲染/编码耗时 |
| `total_pipeline` | T4 - T0 | 全管线端到端耗时 |

### 4.3 打点时机

| 时间点 | RTSP 源 | IMX415 源 |
|--------|----------|-----------|
| T0 | FFmpeg 首个 PTS 到达时锚定 | V4L2 驱动返回帧时记录 |
| T1 | Windows FFmpeg 编码输出时刻（需 SEI 嵌入） | N/A |
| T2 | MPP `mpi->decode_get_frame()` 返回时刻 | 同左 |
| T3 | `MosaicStreamPipeline.composeFrame()` 调用时刻 | 同左 |
| T4 | `EncodedMediaService` 编码器输出时刻 | 同左 |

### 4.4 延迟统计结构

```cpp
struct LatencyMetricStats {
    uint64_t count = 0;
    int64_t last_us = 0;
    int64_t min_us = 0;
    int64_t max_us = 0;
    int64_t sum_us = 0;
    double avg_us = 0.0;
};
```

### 4.5 日志输出示例

```
[FrameSync] avg_span_ms=18.5 max_span_ms=45 camera1 22:38:15.123
[RuntimeStats] capture_to_select: avg=23456us p95=45678us max=78901us
```

## 5. FrameHub 帧同步设计

### 5.1 槽位结构

```cpp
struct Slot {
    std::mutex mutex;
    uint32_t slot_id;
    bool has_frame;
    FrameMetadata latest_meta;          // 最新帧元数据
    std::vector<FrameMetadata> history; // 同步历史队列
    AggregateLatencyMetrics latency_metrics;
};
```

### 5.2 takeSynchronizedGroup() 算法

1. **时间窗匹配**：在 `[now - threshold_ms, now]` 窗口内查找各路最新帧
2. **优先最新帧**：如果找不到完整同步组，回退到各路最新帧
3. **超时清除**：超过 `source_stale_ms` 无新帧的源标记为 OFFLINE
4. **队列清理**：移除无法再匹配历史帧，释放内存

### 5.3 同步参数

| 参数 | 默认值 | 说明 |
|------|--------|------|
| `sync.threshold_ms` | 25 | 时间窗宽度 |
| `sync.queue_depth` | 4 | 每路同步历史深度 |
| `sync.source_stale_ms` | 500 | 判定离线阈值 |

## 6. 推理调度架构

### 6.1 分层设计

```
┌─────────────────────────────────────────────────────────────────────────────┐
│                           分层推理调度架构                                    │
├─────────────────────────────────────────────────────────────────────────────┤
│                                                                             │
│  ┌─────────────┐  ┌─────────────┐  ┌─────────────┐                        │
│  │ Camera1     │  │ Camera2     │  │ ... Camera6 │                        │
│  │ Pipeline    │  │ Pipeline    │  │ Pipeline    │                        │
│  └──────┬──────┘  └──────┬──────┘  └──────┬──────┘                        │
│         │                 │                 │                               │
│         └─────────────────┼─────────────────┘                               │
│                           ▼                                                 │
│                  ┌─────────────────┐                                        │
│                  │ InferenceScheduler│   中央调度器                         │
│                  │ - 6路 × 4类任务  │   - 邮箱层（最新帧）                   │
│                  │ - EDF + DRR     │   - EDF 最早截止时间优先               │
│                  │ - 容量利用率 ρ   │   - DRR 公平带宽分配                  │
│                  └────────┬────────┘                                        │
│                           │                                                 │
│                           ▼                                                 │
│                  ┌─────────────────┐                                        │
│                  │NpuInferenceWorker│  单线程串行执行                         │
│                  │ - 心跳监控       │                                        │
│                  │ - RKNN 执行      │                                        │
│                  └────────┬────────┘                                        │
│                           │                                                 │
│                           ▼                                                 │
│                  ┌─────────────────┐                                        │
│                  │  ResultStore     │  结果发布与查询                        │
│                  └─────────────────┘                                        │
│                                                                             │
└─────────────────────────────────────────────────────────────────────────────┘
```

### 6.2 调度策略

| 策略 | 说明 |
|------|------|
| EDF | Earliest Deadline First，最早截止时间优先 |
| DRR | Deficit Round Robin，赤字轮询保证公平性 |
| 容量利用率 ρ | ≤70% 正常，≤80% 短时，>80% 降级 |

### 6.3 过载降级

| 等级 | 容量 | 行为 |
|------|------|------|
| Normal | ρ ≤ 70% | 全速推理 |
| Warning | 70% < ρ ≤ 80% | 延长推理间隔 |
| Critical | 80% < ρ ≤ 90% | 跳帧推理 |
| Emergency | ρ > 90% | 仅保留安全检测 |

## 7. 内存与 DMA-BUF 管理

### 7.1 DMA-BUF 零拷贝路径

```
V4L2 驱动
    │  VIDIOC_QBUF (DMA-BUF fd)
    ▼
FrameHub Slot
    │  dup() 复制 fd
    ▼
RGA Preprocessor
    │  importfd() 导入
    ▼
RKNN 输入内存
    │  inferPrepared()
    ▼
推理结果 → OSD → 合成画布
```

### 7.2 帧租约机制

- 每个 Slot 持有帧的 DMA fd 引用
- 消费完成后显式释放，避免泄漏
- 定时清理过期历史帧

## 8. 可靠性设计

### 8.1 温控降载策略

| NPU 温度 | 热等级 | 节流因子 | 行为 |
|----------|--------|----------|------|
| <65°C | 正常 | 1.0 | 全速推理 |
| 65-75°C | 轻度 | 0.8 | 延长推理间隔 |
| 75-85°C | 中度 | 0.5 | 降低帧率、跳帧推理 |
| >85°C | 重度 | 0.25 | 仅保留安全检测 |

### 8.2 异常恢复机制

| 异常类型 | 检测方式 | 恢复策略 |
|----------|----------|----------|
| RTSP 断流 | FFmpeg `AVERROR_EOF` | 关闭旧会话，按退避时间重连 |
| IMX415 断开 | `/dev/video0` 不存在 | 停止采集线程，显示 OFFLINE |
| 推理超时 | 心跳超时 5s | 重置 RKNN 上下文 |
| 编码器冻结 | 连续 30 帧无输出 | 重启编码器 |
| NPU 挂起 | 心跳超时 10s | 重启 RKNN Runtime |

### 8.3 队列管理策略

```ini
decode_queue: max=8, target=1    ; 消费后保留 1 帧，溢出丢最旧
sync_queue: depth=4              ; 同步历史队列保留 4 帧
stream_queue: max=3              ; 编码队列保留 3 帧
rtsp_packet_queue: max=8        ; RTSP 包队列保留 8 包
```

## 9. 时间同步边界

### 9.1 当前同步限制

- IMX415 使用 V4L2 驱动提供的 monotonic 时间戳，接近板端传感器采集时刻
- RTSP 只有相对 PTS，板端把首个 PTS 锚定到接收时的本机 monotonic 时间
- FrameHub 在同一板端时间域内，以默认 `25ms` 窗口匹配六路帧
- 找不到完整同步组时立即回退到各路最新帧

### 9.2 严格同步需求（未来）

若生产现场需要可证明的采集同步，需要：
1. Windows/相机和 RK3568 通过 PTP/IEEE 1588 或统一硬件触发同步时钟
2. 相机提供源端采集/曝光时间戳
3. 通过 RTP 扩展、H.264 SEI 或旁路元数据把时间戳传到板端
4. 板端根据源端时间戳配对，必要时缓存并延迟更快的 IMX415

## 10. 相关文档

- [README.md](../README.md) - 项目概述与快速开始
- [DEPLOYMENT.md](DEPLOYMENT.md) - 完整部署手册
- [OPERATION.md](OPERATION.md) - 运维与监控
- [REMOTE_MANAGEMENT.md](REMOTE_MANAGEMENT.md) - 远程 OTA 与运维
