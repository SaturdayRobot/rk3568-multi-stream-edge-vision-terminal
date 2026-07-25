# RK3568 项目优化建议报告

生成日期：2026-07-13  
项目路径：`/home/saturday/RK3568_workspace`  
分析深度：核心代码逐行审阅

---

## 一、项目现状总结

### 1.1 已验证的核心能力

| 模块 | 状态 | 关键文件 |
|------|------|----------|
| 双路视频采集 | ✓ 稳定 | `stream_loader.cpp`, `v4l2_camera_pipeline.cpp` |
| 帧同步枢纽 | ✓ 可用 | `frame_hub.cpp` (takeSynchronized) |
| DMA-BUF 直通推理 | ✓ 已实现 | `inference_service.cpp` (inferFromFd) |
| RGA 硬件合成 | ✓ 已实现 | `mosaic_stream_pipeline.cpp` (rgaBatchCompose) |
| 事件预录像 | ✓ 已实现 | `event_recorder.cpp` |
| MQTT 心跳 | ✓ 可用 | `mqtt_uploader.cpp` |

### 1.2 当前瓶颈识别

通过代码分析，确认以下瓶颈：

```
┌─────────────────────────────────────────────────────────────────────┐
│                        当前延迟分布（估算）                          │
├─────────────────────────────────────────────────────────────────────┤
│  外部编码器缓存    │  约 40-80ms  │  FFmpeg 推流端                   │
│  TCP/MPEG-TS 缓冲  │  约 20-40ms  │  stream_loader.cpp              │
│  MPP 解码延迟      │  约 10-20ms  │  mpp_decoder.cpp                │
│  同步队列积压      │  约 10-30ms  │  frame_hub.cpp (threshold_ms)   │
│  RGA 合成          │  约 5-10ms   │  mosaic_stream_pipeline.cpp     │
│  RKNN 推理         │  约 30-50ms  │  inference_service.cpp          │
│  MPP H.264 编码    │  约 20-40ms  │  mpp_encoder.cpp                │
│  RTSP 推流缓冲     │  约 0-20ms   │  visible_rtsp_pipeline.cpp      │
├─────────────────────────────────────────────────────────────────────┤
│  端到端总计        │  约 135-290ms│  当前实测约 200ms               │
└─────────────────────────────────────────────────────────────────────┘
```

### 1.3 关键配置分析

`sensors.ini` 当前关键参数：

```ini
# 延迟相关（偏保守）
[video_source_external]
pull_interval_ms = 10          # 可降至 1-2ms
loader_max_ready_depth = 8     # 可降至 2-4
loader_max_delay_us = 100000   # 100ms，可降至 20ms

[mosaic_stream]
stream_queue_size = 1          # 已优化
rtsp_packet_queue_size = 6     # 可降至 2-3

[sync]
threshold_ms = 45              # 可降至 15-20
queue_depth = 4                # 可降至 2
```

---

## 二、分类优化建议

### 2.1 P0 级：稳定运行保障

#### 建议 2.1.1 实现 HealthSupervisor

**现状问题**：
- Watchdog 喂狗是无条件行为，即使业务线程卡死也会继续喂狗
- 无法感知 RTSP 卡死、推理线程挂起、编码器冻结等软故障

**建议实现**：

```cpp
// include/monitoring/health_supervisor.h
class HealthSupervisor {
public:
    struct HealthStatus {
        bool imx415_alive = false;      // IMX415 最近 2s 有新帧
        bool rtsp_stream_alive = false; // RTSP 连接正常
        bool mosaic_outputting = false; // 马赛克输出 FPS > 阈值
        bool encoder_healthy = false;   // 编码器正常
        bool npu_responding = false;    // NPU 推理正常
        bool disk_space_ok = false;     // 磁盘空间充足
        bool mqtt_queue_normal = false; // MQTT 队列不堆积
    };
    
    // 各模块心跳上报
    void reportHeartbeat(HeartbeatType type, int64_t mono_ns);
    
    // 综合判断是否健康
    HealthStatus getStatus() const;
    
    // 只有健康才喂狗
    bool shouldFeedWatchdog() const;
};
```

**检查项清单**：

| 检查项 | 阈值 | 超时处理 |
|--------|------|----------|
| IMX415 新帧 | 最近 2s | 标记离线，继续输出 |
| RTSP 连接 | 最近 5s | 触发重连 |
| Mosaic FPS | < 10 fps | 记录警告 |
| 编码器 FPS | < 10 fps | 记录警告 |
| NPU 推理 | 最近 3s | 标记降载 |
| 磁盘空间 | < 512MB | 停止录像 |
| MQTT 队列 | > 1000 | 丢弃旧消息 |

#### 建议 2.1.2 systemd Watchdog 配置升级

修改 `systemd/rk_video_ai.service`：

```ini
[Service]
Type=notify                    # 必须改为 notify 才支持 watchdog
WatchdogSec=20                 # 20s 无 WATCHDOG=1 则重启
Restart=always
RestartSec=3
StartLimitIntervalSec=300      # 5分钟内最多
StartLimitBurst=5              # 重启 5 次则放弃

# 健康喂狗：只有业务健康才发 WATCHDOG=1
# 主循环修改：
if (health_supervisor.shouldFeedWatchdog()) {
    sd_notify(0, "WATCHDOG=1");
}
```

### 2.2 P1 级：低延迟优化

#### 建议 2.2.1 配置层面优化（已文档化）

参考 `LOW_LATENCY_SYNC_PLAN.md`，分阶段执行：

**第一阶段（稳妥低延迟）**：

```ini
[video_source_external]
pull_interval_ms = 2
loader_max_ready_depth = 3
loader_max_delay_us = 30000

[mosaic_stream]
rtsp_packet_queue_size = 3

[sync]
threshold_ms = 20
queue_depth = 2
```

**第二阶段（激进低延迟）**：

```ini
[video_source_external]
pull_interval_ms = 1
loader_max_ready_depth = 2
loader_max_delay_us = 15000

[mosaic_stream]
rtsp_packet_queue_size = 2
draw_overlay = false    # 极限延迟时关闭 OSD

[sync]
threshold_ms = 15
queue_depth = 2
source_stale_ms = 100
```

#### 建议 2.2.2 代码层面优化

**2.2.2.1 优化 stream_loader.cpp 拉流间隔**

当前实现可能使用固定 `pull_interval_ms` 轮询，建议：

```cpp
// 使用条件变量等待而非固定轮询
void StreamLoader::waitForData() {
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait_for(lock, std::chrono::milliseconds(pull_interval_ms_),
                 [this] { return !buffer_.empty() || !running_; });
}
```

**2.2.2.2 优化 FrameHub 同步队列**

当前 `takeSynchronized` 每次都需要遍历两个队列，建议缓存最新配对：

```cpp
// 新增快速路径：直接返回缓存的同步对
bool FrameHub::getLatestSyncedPair(FrameSource first, FrameSource second,
                                    int64_t threshold_ns, SyncResult& out) {
    // 如果缓存有效且未过期，直接返回
    std::lock_guard<std::mutex> lock(cached_pair_mutex_);
    if (cached_pair_valid_ && 
        std::llabs(cached_pair_.delta_ns) <= threshold_ns) {
        out = cached_pair_;
        return true;
    }
    return false;
}
```

**2.2.2.3 优化 RGA 提交效率**

当前 `rgaBatchCompose` 已经优化，但可以进一步减少同步等待：

```cpp
// 使用 IM_ASYNC 异步提交，配合双缓冲
IM_STATUS status = imendJob(job, IM_ASYNC, 0, nullptr);
// 主线程继续处理其他任务
// 下一帧开始前等待上一帧 RGA 完成
```

### 2.3 P2 级：事件闭环

#### 建议 2.3.1 统一事件模型

```cpp
// include/storage/unified_event.h
struct UnifiedEvent {
    std::string event_id;           // UUID
    std::string device_id;           // 设备唯一标识
    int64_t timestamp_ms;            // 事件时间戳
    
    EventType type;                  // 事件类型枚举
    EventSeverity severity;          // 严重级别
    
    // 检测信息
    std::string model_name;
    float confidence;
    cv::Rect2f bounding_box;
    
    // 媒体关联
    std::string snapshot_path;       // 事件截图
    std::string video_path;          // 事件录像
    int64_t video_start_ms;          // 录像起始时间
    
    // 元数据
    nlohmann::json raw_data;         // 原始数据
    EventStatus status = NEW;        // 事件状态
    
    // 溯源信息
    FrameSource source;              // 来自哪路视频
    std::string source_label;        // 如 "ExternalRTSP" / "IMX415"
};

// 事件状态机
enum class EventStatus {
    NEW,              // 新事件
    ACKNOWLEDGED,     // 已确认
    RESOLVED,         // 已解决
    IGNORED,          // 已忽略
    FALSE_POSITIVE    // 误报
};
```

#### 建议 2.3.2 事件规则引擎

```ini
# config/event_rules.ini
[rule.fire]
enabled = true
min_duration_ms = 1500          # 持续 1.5s 才触发
cooldown_sec = 60               # 60s 内不重复
min_confidence = 0.60
severity = HIGH
require_confirmation = true
confirm_frames = 3

[rule.ppe_helmet]
enabled = true
roi = 100,200,900,800           # 感兴趣区域
min_duration_ms = 2000
cooldown_sec = 120
min_confidence = 0.55
severity = MEDIUM

[rule.person]
enabled = true
min_duration_ms = 1000
cooldown_sec = 30
min_confidence = 0.70
severity = LOW
```

### 2.4 P3 级：远程运维

#### 建议 2.4.1 统一健康报告格式

```json
{
  "device_id": "rk3568_node_001",
  "timestamp": 1720886400000,
  "version": {
    "app": "1.0.0",
    "fw": "1.0.0",
    "models": {
      "coco": "2026.07.01",
      "fire": "2026.06.15",
      "ppe": "2026.06.20"
    }
  },
  "uptime_sec": 123456,
  "health": {
    "overall": "OK",          // OK / DEGRADED / CRITICAL
    "imx415": "online",
    "rtsp_input": "connected",
    "npu": "normal",
    "thermal": 58.5,
    "disk_space_mb": 2048
  },
  "metrics": {
    "input_fps": {"external": 25.0, "imx415": 25.0},
    "output_fps": 24.8,
    "inference_fps": 12.5,
    "latency_ms": 135,
    "sync_delta_ms": 18,
    "drop_percent": 0.5,
    "cpu_percent": 45.2,
    "npu_percent": 72.1,
    "rga_percent": 15.3,
    "ddr_percent": 38.7
  },
  "recent_events": [
    {"type": "fire", "time": "...", "confidence": 0.82, "status": "NEW"}
  ]
}
```

#### 建议 2.4.2 诊断包收集脚本

```bash
#!/bin/bash
# scripts/collect_diagnostics.sh
TIMESTAMP=$(date +%Y%m%d_%H%M%S)
OUTPUT="/tmp/rk3568_diag_${TIMESTAMP}.tar.gz"
DIR="/tmp/rk3568_diag_${TIMESTAMP}"

mkdir -p $DIR

# 收集系统信息
echo "=== System Info ===" > $DIR/system_info.txt
uname -a >> $DIR/system_info.txt
cat /proc/cpuinfo >> $DIR/system_info.txt
cat /proc/meminfo >> $DIR/system_info.txt

# 收集配置
cp config/sensors.ini $DIR/

# 收集日志
journalctl -u rk_video_ai --since "24 hours ago" > $DIR/app.log

# 收集运行时统计
curl -s http://localhost:8080/api/metrics > $DIR/metrics.json 2>/dev/null || true

# 收集模型信息
ls -la model/*.rknn > $DIR/model_list.txt 2>/dev/null || true

# 收集磁盘状态
df -h > $DIR/disk_usage.txt

tar -czf $OUTPUT -C /tmp $(basename $DIR)
echo "Diagnostics saved to $OUTPUT"
```

---

## 三、代码级优化（可选）

### 3.1 减少内存拷贝

**当前问题**：`mosaic_stream_pipeline.cpp` 中存在多次 Mat 拷贝

**优化建议**：

```cpp
// 使用 move 语义传递 cv::Mat
void FrameHub::update(FrameSource source, cv::Mat&& frame, ...) {
    // frame 已经使用 move，避免拷贝
    auto holder = std::make_shared<cv::Mat>(std::move(frame));
    // ...
}
```

### 3.2 优化锁竞争

**当前问题**：`InferenceService` 中模型锁粒度较粗

**优化建议**：

```cpp
// 当前：每个模型一把锁
std::array<std::mutex, kMaxInferenceModels> model_mutex_;

// 优化：读写锁分离（读多写少场景）
std::array<std::shared_mutex, kMaxInferenceModels> model_mutex_;
```

### 3.3 SIMD 优化（可选）

对于后处理中的 NMS 操作，可以考虑使用 SIMD 加速：

```cpp
// 使用 Neon SIMD 加速 IoU 计算
void fastNms(const detect_result_t* boxes, int n, float iou_thresh) {
    // ARM NEON 指令加速
}
```

---

## 四、实施优先级与工作量估算

| 优先级 | 任务 | 工作量 | 风险 |
|--------|------|--------|------|
| P0-1 | HealthSupervisor 实现 | 中（~3天） | 低 |
| P0-2 | systemd Watchdog 门控 | 小（~0.5天） | 低 |
| P1-1 | 低延迟配置部署 | 小（~0.5天） | 低 |
| P1-2 | 代码级延迟优化 | 中（~2天） | 中 |
| P2-1 | 统一事件模型 | 中（~2天） | 低 |
| P2-2 | 事件规则引擎 | 中（~3天） | 中 |
| P3-1 | 健康报告格式 | 小（~1天） | 低 |
| P3-2 | 诊断包工具 | 小（~1天） | 低 |

---

## 五、推荐执行路线

### 阶段 1：稳定运行（1-2周）

```
1. 实现 HealthSupervisor 基础框架
2. 集成到主循环，替换无条件喂狗
3. 配置 systemd WatchdogSec
4. 验证故障恢复机制
```

### 阶段 2：低延迟调优（1周）

```
1. 按 LOW_LATENCY_SYNC_PLAN.md 部署第一阶段配置
2. 运行 1 小时稳定性测试
3. 收集延迟指标
4. 根据结果决定是否进入第二阶段
```

### 阶段 3：事件闭环（2-3周）

```
1. 设计统一事件模型
2. 实现事件规则引擎
3. 集成到现有推理管线
4. 测试各种事件场景
```

### 阶段 4：运维能力（1-2周）

```
1. 实现统一健康报告格式
2. 开发诊断包收集脚本
3. 配置 MQTT 增强上报
4. 搭建运维 Dashboard（可选）
```

---

## 六、结论

本项目架构设计合理，核心模块（FrameHub、InferenceService、MosaicStreamPipeline）代码质量较高。

**首要任务**是实现 HealthSupervisor，将 watchdog 喂狗与业务健康绑定，确保设备能 7×24 小时无人值守运行。

**次要任务**是按文档部署低延迟配置，并行验证延迟优化效果。

**后续任务**是逐步完善事件闭环和运维能力，将项目从"能跑的工程系统"升级为"能长期部署、能产生业务价值"的企业级边缘智能终端。
