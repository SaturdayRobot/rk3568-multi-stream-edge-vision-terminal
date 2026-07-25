# RK3568 六路独立推理、低延迟与远程运维实施方案

版本：v1.0  
日期：2026-07-24  
适用工程：`/home/saturday/RK3568_workspace`

## 1. 结论与需求澄清

本方案以以下需求为准：

1. camera1～camera5 虽然当前来自同一物理摄像头的五路重复 RTSP，但六个逻辑视频源都必须独立执行推理。
2. camera2～camera5 当前使用与 camera1 相同的任务，不等于复用 camera1 的检测结果。
3. camera1～camera5 和 IMX415 共六路，每路都要分别执行 COCO/person 和 PPE。
4. 六路当前使用相同的双模型任务，但每路输入、结果、统计和事件必须相互隔离。
5. 六路各自预留一个默认关闭的额外特定任务槽，后续可配置为不同模型。
6. 可以共享同一个模型权重、RKNN 上下文管理器和预处理设施，但结果缓存必须按
   `stream_id + model_id + model_version` 隔离，禁止跨视频源复用检测框。
7. 不降低源分辨率、输出分辨率、帧率、码率下限、H.264 Profile、模型输入尺寸和量化精度。

原配置中的：

```ini
external_reuse_enable = true
```

不符合上述需求，应关闭。关闭后，五路 RTSP 会各自提交图像，但这仍只是过渡状态：当前代码
仍把五路 RTSP 全部映射到同一个调度槽位，不能显式保证六路 person/PPE 任务的公平性和
截止时间。

本方案的核心选择如下：

| 项目 | 选择 |
|---|---|
| 六路结果 | 六路独立产生，绝不跨路复用 |
| person 模型 | COCO 模型实例/权重可以共享，六路分别执行 |
| PPE 模型 | PPE 模型实例/权重可以共享，六路分别执行 |
| 特定任务 | 每路一个独立占位，默认关闭，模型与结果不跨路 |
| 默认 batch | batch=1 |
| 调度方式 | 最新帧邮箱 + 有界全局队列 + 分级 EDF/DRR 公平调度 |
| NPU 并发 | 单 NPU worker 串行执行，RGA 预处理可受控并行 |
| 低延迟原则 | 不补算旧帧；超期任务取消；视频主链不等待推理 |
| 远程运维 | 出站 MQTT/HTTPS 控制面，叠加签名、幂等、审计和自动回滚 |

## 2. 当前工程与目标架构的差距

### 2.1 当前推理实现

当前 `InferenceService` 有以下约束：

- `source_model_masks`、`source_models_per_frame`、类别过滤器和轮询计数器都只有两个槽位：
  外部 RTSP 和 IMX415；
- 五个 `VisibleRtspPipeline` 调用推理时都设置 `scheduler_slot=0`；
- IMX415 使用 `scheduler_slot=1`；
- `kMaxInferenceModels=4`，只能容纳 COCO、Fire、PPE 和一个备用模型；
- `InferenceResult.updated_mask` 是 8 bit 位图；
- 每条视频管线拥有自己的推理线程，最终依赖 `InferenceService::npu_mutex_` 被动串行，
  线程到锁的先后顺序不是可控的公平调度；
- `rknn_lite` 明确要求输入为静态四维且 batch=1；
- 配置启用 `external_reuse_enable` 后，只有 leader 路执行外部推理，其余路复制其检测元数据。

因此，仅把 `external_reuse_enable` 改为 `false` 可以纠正“结果复用”，但不能完成六路
person/PPE 公平调度、容量准入、截止时间控制和热更新的目标。

### 2.2 当前远程运维实现

仓库已有 `cloud_server`、配置/模型/标签管理器、MQTT 命令监听和诊断包收集代码，但量产接入
仍有明确缺口：

- `ENABLE_REMOTE_MANAGEMENT` 默认关闭；
- 主程序没有实例化和启动 `RemoteManager`；
- `ModelManager` 收到的是空 `InferenceService` 指针，不能真正热切换活动模型；
- MQTT 发布回调忽略调用方指定的 Topic，进度/结果可能被错误发到 status Topic；
- 应用整包 OTA 没有安全安装、启动健康确认和失败自动回滚；
- 命令签名、时间窗、nonce、防重放和持久化幂等没有形成闭环；
- 示例 Broker 允许匿名访问，TLS 默认关闭；
- 云端缺少完整 RBAC、审计、灰度发布和告警闭环；
- systemd 当前是 `Type=simple`，没有业务健康驱动的 systemd watchdog；
- 硬件 watchdog 只判断主循环是否还在运行，不能判断视频、NPU 或编码线程是否冻结。

## 3. 延迟现状与正确解释

当前实测：

| 对比 | 延迟 |
|---|---:|
| RTSP 与 IMX415 画面时间差 | 约 110 ms |
| RTSP 与现实 | 约 330 ms |
| IMX415 与现实 | 约 220 ms |

三项数据彼此一致：

```text
330 ms - 220 ms = 110 ms
```

因此可先按下面的模型理解：

```text
RTSP 专有路径约 110 ms
                +
板端合成/编码 + MediaMTX + 播放端公共路径约 220 ms
                =
RTSP 总延迟约 330 ms
```

这只是定位假设，不是逐段实测结果。尤其是当前 RTSP 时间戳实现把首个相对 PTS 锚定到
板端接收时刻，源端 DirectShow、x264 和 Windows MediaMTX 已产生的延迟不会出现在板端
`capture_mono_ns` 中。因此：

- `FrameSync span <= 25 ms` 不代表真实曝光时刻相差不超过 25 ms；
- 继续减小 `sync.threshold_ms` 可能只增加同步失败和丢帧；
- 把 IMX415 人为延迟 110 ms 可以让画面对齐，但会把 IMX415 的总延迟提高到约 330 ms，
  不属于“降低延迟”；
- 真正同时降低总延迟和两路差值，必须先减少 RTSP 源端/传输端的 110 ms，再减少公共输出端
  的 220 ms。

## 4. 延迟测量改造

在调整参数前先建立分段时间戳。没有分段测量时，不应一次修改多个缓冲参数。

### 4.1 建议时间戳

| 时间戳 | 含义 | 获取方式 |
|---|---|---|
| T0 | 传感器曝光或源端采集完成 | IMX415 V4L2；RTSP 源端 DirectShow 回调 |
| T1 | H.264 源端编码输出 | Windows FFmpeg 旁路日志/SEI |
| T2 | RK3568 解码得到图像 | MPP decode 输出 |
| T3 | FrameHub 选择进入本次合成的帧 | `takeSynchronizedGroup()` |
| T4 | MPP 输出编码包 | `MppH264Encoder::encode()` 返回 |
| T5 | MediaMTX 收到/向客户端发送 | MediaMTX metrics/日志 |
| T6 | 客户端解码完成并呈现 | WebRTC `requestVideoFrameCallback` 或播放器回调 |

需要记录：

```text
源端编码       = T1 - T0
网络/解复用/解码 = T2 - T1
同步/合成等待    = T3 - T2
合成/编码       = T4 - T3
中继/播放       = T6 - T4
端到端          = T6 - T0
```

### 4.2 时间同步

实验环境至少使用 chrony/NTP 让 Windows、WSL、RK3568 时钟稳定；若要证明跨设备亚帧级曝光
同步，使用 PTP/IEEE 1588 或硬件触发。RTSP 源端把 T0 写入 H.264 SEI、RTP 扩展或旁路
UDP/MQTT 元数据，板端按帧序号关联。

最简单的独立验证仍是“毫秒计时器/LED + 高帧率手机同时拍摄现实目标和显示器”，但它只能
得到端到端结果，不能代替上述分段时间戳。

### 4.3 监控指标

每路至少增加：

```text
source_capture_to_decode_ms_p50/p95/p99
decode_to_mosaic_ms_p50/p95/p99
mosaic_to_encode_ms_p50/p95/p99
publish_to_render_ms_p50/p95/p99
end_to_end_ms_p50/p95/p99
frame_age_ms
inference_queue_wait_ms
inference_service_ms
inference_deadline_miss_total
inference_superseded_total
```

直方图使用固定桶，避免在板端保存无限样本。所有指标必须带 `stream_id`，模型指标额外带
`model_id` 和 `model_version`。

## 5. 不降低画质的低延迟措施

“不降低画质”在本方案中定义为不降低空间画质、编码质量和模型精度。实时系统过载时仍必须
允许“丢弃已经过期、尚未处理的帧”，否则延迟会持续增长。若连偶发时间帧丢失也不能接受，
则必须增加 NPU/网络/主机容量，不能只靠参数同时保证零丢帧和低延迟。

### 5.1 保持不变的质量参数

- Windows 输入：1280×720、30 FPS；
- IMX415：1920×1080、30 FPS；
- 合成输出：1920×1080、30 FPS；
- 输出 H.264 High、12 Mbps，不降低现有码率；
- Windows H.264 High、4 Mbps，不降低现有码率；
- B 帧保持为 0；
- COCO/person 和 PPE 模型的输入尺寸、INT8 校准集及阈值不因延迟优化而降低。

### 5.2 P0：先处理公共的客户端呈现延迟

当前 WSL MediaMTX 已启用 WebRTC。实时预览优先使用：

```text
http://192.168.137.1:8889/result
```

或 WHEP：

```text
http://192.168.137.1:8889/result/whep
```

RTSP 继续保留给兼容客户端和录像工具，但不再用带大网络缓存的 VLC 默认配置作为低延迟验收
基准。RTSP 对照测试使用：

```bash
ffplay -fflags nobuffer -flags low_delay -framedrop \
  -probesize 32 -analyzeduration 0 -sync ext \
  rtsp://192.168.137.1:8554/result
```

验收时分别记录 WebRTC、ffplay 和业务客户端的 T6。若 WebRTC 明显降低公共的 220 ms，
优先修正业务播放器，不先改板端画质参数。

### 5.3 P0：缩短板端有界队列

当前配置的输出帧队列为 4，RTSP 包队列为 8。它们在正常状态下未必都填满，但拥塞时分别有
约 133 ms 和 267 ms 的理论容量。建议分阶段测试：

```ini
[mosaic_stream]
stream_queue_size = 2
stream_consume_latest_only = true
rtsp_packet_queue_size = 3

[sync]
queue_depth = 2
```

注意：

- `EncodedMediaService` 已支持 `popLatest()`，应继续使用；
- RTSP 包队列降到 3 后，网络异常时应丢到下一个 IDR，并请求/等待新 IDR，不能发送缺少参考帧
  的残缺 P 帧链；
- 队列深度是硬上限，不应把“容量×帧周期”直接当成正常延迟；
- 每次只改一个参数，持续压测至少 30 分钟再继续。

### 5.4 P0：减少 RTSP 专有路径延迟

Windows 端已经具备 `zerolatency`、无 B 帧、`refs=1`、GOP 30 和单次编码五路 tee，这些应保留。
进一步措施：

1. 给 DirectShow 输入、x264 输出、tee FIFO 分别增加队列深度和帧龄日志；
2. 从当前 `-rtbufsize 4M` 开始试验 `3M`，稳定后再试 `2M`；
3. 保持 4 Mbps 不变；如果更快编码预设导致同码率质量变化，不切换预设；
4. tee FIFO 保持单路故障隔离，但把每个 FIFO 的当前深度、溢出和恢复次数输出到日志；
5. 在隔离、低丢包局域网中 A/B 测试 RTSP/RTP over UDP；发生任何花屏或丢包时回退 TCP；
6. 真实工业相机优先在相机端设置 low-latency、B=0、短 VBV、GOP=FPS，并关闭智能缓存、
   平滑发送和多秒预缓冲；
7. 保持单次采集、单次编码、五路发布，不能改为五次独立 x264 编码。

UDP 不改变编码画质，但丢包会破坏画面，所以只能作为网络质量满足条件后的可回滚实验项。

### 5.5 P1：取消“伪同步等待”

实时预览建议提供两种模式：

```ini
[sync]
mode = latest
```

- `latest`：每路取最新可用帧，不为对齐而等待，适合低延迟运维预览；
- `source_timestamp`：按真实 T0 配对，适合需要跨机位事件对齐的录像/分析。

不要使用板端接收时锚定的相对 PTS 做严格物理同步。严格同步模式可以保留 25 ms 窗口，但要
明确它可能增加延迟；实时预览与严格同步录像可以使用不同的 FrameHub 消费策略。

### 5.6 P1：避免推理阻塞视频链

推理任务只引用帧到 RGA 预处理完成。视频合成、编码和推流不等待 NPU 结果：

- OSD 使用该视频源上最近一次未过期的检测结果；
- 每个结果携带原始 `frame_id/capture_ts/model_version`；
- person 结果默认最大年龄建议 300～500 ms；
- PPE 结果的最大年龄按业务告警时效定义；
- 过期结果清除，不能跨源借用结果填充。

## 6. 六路“person + PPE + 特定任务占位”架构

### 6.1 数据面

```text
camera1 ─ latest-frame mailbox ─┐
camera2 ─ latest-frame mailbox ─┤
camera3 ─ latest-frame mailbox ─┤
camera4 ─ latest-frame mailbox ─┼─> InferenceScheduler ─> 单 NPU worker
camera5 ─ latest-frame mailbox ─┤         │                   │
IMX415  ─ latest-frame mailbox ─┘         │                   ├─ COCO/person
                                         │                   ├─ PPE
                                         │                   └─ per-stream specific（可选）
                                         ▼
                     ResultStore(stream, model, version, frame)
                                         │
                   OSD / 事件 / SQLite / MQTT / 录像
```

每路图像都产生自己的 job：

```cpp
struct InferenceJob {
    uint32_t stream_id;
    uint64_t frame_id;
    int64_t capture_mono_ns;
    std::string model_id;
    std::string model_version;
    TaskClass task_class;       // Person / Ppe / Specific
    int64_t release_ns;
    int64_t deadline_ns;
    int64_t expire_ns;
    uint32_t estimated_cost_us;
    FrameLease frame;
};
```

### 6.2 模型共享与结果隔离

允许的共享：

- 六路调用同一个 COCO `.rknn` 模型实例，但分别推理；
- 六路调用同一个 PPE `.rknn` 模型实例，但分别推理；
- 共享模型权重、标签、阈值模板和 RGA 内存池；
- 同一图像先后运行两个同输入规格模型时，可复用该图像的预处理结果。

特定任务占位：

| 视频源 | 配置段 | 默认 task_id |
|---|---|---|
| camera1 | `specific_task_camera1` | `camera1_specific` |
| camera2 | `specific_task_camera2` | `camera2_specific` |
| camera3 | `specific_task_camera3` | `camera3_specific` |
| camera4 | `specific_task_camera4` | `camera4_specific` |
| camera5 | `specific_task_camera5` | `camera5_specific` |
| IMX415（第六路） | `specific_task_imx415` | `imx415_specific` |

六个占位默认 `enable=false`。空 `model_path` 永远不能回退到其他路的模型，也不能阻止
person/PPE 主任务运行；`failure_policy=keep_person_ppe` 表示特定任务加载或推理失败时只隔离
该任务。

禁止的共享：

- camera1 的 COCO 检测框复制到 camera2～camera5；
- 不同 `model_version` 的结果混用；
- 模型切换后继续把旧版本结果作为新版本结果上报；
- 以五路 URL 相同或码流哈希相同为由跳过其中四路推理。

结果键建议为：

```text
(stream_id, task_class, model_id, model_version)
```

### 6.3 配置结构建议

```ini
[inference]
enable = true
scheduler = deadline_fair
npu_target_utilization = 0.70
queue_capacity = 24
drop_policy = superseded_then_expired
batch_mode = off

[model.coco]
path = ../model/yolov8n_coco_int8.rknn
label = ../model/labels/coco_trimmed.txt
role = person

[model.ppe]
path = ../model/yolov8n_sh17_ppe_int8.rknn
label = ../model/labels/sh17_ppe_trimmed.txt
role = ppe

[route.camera1]
person_model = coco
person_fps = 4
ppe_model = ppe
ppe_fps = 2
specific_task = specific_task_camera1
weight = 1

[route.camera2]
person_model = coco
person_fps = 4
ppe_model = ppe
ppe_fps = 2
specific_task = specific_task_camera2
weight = 1

# camera3～camera5 同样独立配置为 coco + ppe

[route.imx415]
person_model = coco
person_fps = 4
ppe_model = ppe
ppe_fps = 2
specific_task = specific_task_imx415
weight = 1
```

上述 FPS 是起始建议，不是最终容量承诺，应由第 8 节的实测公式计算。`person_fps` 和
`ppe_fps` 表示每路各模型检测频率，不要求 30 FPS 的每一个视频帧都运行 NPU；视频仍按
30 FPS 推流。若需求是“六路每个 30 FPS 帧都同时运行 person 和 PPE”，RK3568 单 NPU 无法承诺，应升级算力
或减少模型计算量。

## 7. 多 batch 是否适合

### 7.1 三个容易混淆的概念

| 概念 | 本项目结论 |
|---|---|
| 多帧组成一个 RKNN tensor batch | 当前不可直接使用 |
| 多路任务进入同一调度队列 | 应使用 |
| 多个线程/上下文同时调用 NPU | RK3568 单 NPU 核上不作为默认方案 |

当前 `rknn_lite` 在模型加载时明确拒绝 batch 不等于 1 的输入，因此配置层不存在一个可以直接
打开的 `batch_size` 开关。`rknn_set_batch_core_num()` 也不能把当前 batch=1 模型自动变成
多 batch 模型。

### 7.2 batch 的适用条件

只有同时满足下列条件才进入实验：

1. 同一个模型，例如六路共同的 COCO 或六路共同的 PPE；
2. 相同输入尺寸、格式和量化参数；
3. 模型重新导出为静态 batch=2/4，或经过验证的动态 batch；
4. 修改输入绑定、RGA 预处理、输出拆分和后处理代码；
5. RKNN Runtime、驱动和模型版本组合通过板端验证；
6. `batch=2/4` 的每图平均耗时确实低于 batch=1；
7. 最大凑批等待不超过 5～10 ms；
8. p95/p99 端到端延迟没有恶化。

### 7.3 推荐结论

第一版生产实现使用 batch=1。COCO 和 PPE 都可以分别作为 micro-batch 实验候选，但 COCO
帧与 PPE 帧不能混入同一个 batch。

实验判定：

```text
throughput_gain >= 15%
and p95_added_latency <= 10 ms
and zero accuracy regression
and memory/temperature within limit
```

不满足任一项就保持 batch=1。RK3568 是单 NPU 核平台，batch 更可能改善吞吐而不是单帧延迟，
不能把它当成六路调度问题的替代品。

## 8. 推荐调度方法

### 8.1 为什么不继续依赖六个推理线程抢锁

当前各路推理线程最终争抢同一个 `npu_mutex_`：

- 无法保证 camera1～camera6 公平；
- 高提交频率的源可能长期占先；
- 无法取消已经过期但正在锁外等待的任务；
- 无法对 person 和 PPE 设置不同截止时间；
- 无法做容量准入、按模型聚合和热更新排空。

应改为一个显式 `InferenceScheduler` 和一个 NPU worker。

### 8.2 两级调度

第一级按任务类别：

1. Person：六路 COCO/person 任务，较短周期和较早截止时间；
2. PPE：六路 PPE 任务；
3. Specific：只调度已启用且验证通过的逐路特定任务；
4. Maintenance：模型 warm-up、健康探针，只在空闲预算执行。

第二级在同一类别内使用：

- EDF（Earliest Deadline First）选择最早截止任务；
- DRR（Deficit Round Robin）或令牌桶保证六路公平；
- 同一路、同一模型只保留最新尚未开始的 job，新 job 到达时替换旧 job；
- 已超过 `expire_ns` 的 job 不进入 NPU；
- 连续跳过达到阈值时给该路增加 aging 优先级，避免饥饿。

建议评分：

```text
score =
  class_priority
  + deadline_urgency
  + fairness_credit
  + starvation_age
  - estimated_cost_penalty
```

不要用纯优先级队列长期压制专项任务，也不要用纯轮询忽略不同模型耗时。

### 8.3 容量计算

每个模型先在板端获得稳定温度下的 p95 服务时间：

```text
T_coco, T_ppe, T_specific_1 ... T_specific_6
```

目标 NPU 利用率：

```text
ρ = (6 × person_fps × T_coco
   + 6 × ppe_fps × T_ppe
   + Σ(specific_fps_i × T_specific_i)) / 1000
```

建议：

```text
正常目标 ρ <= 0.70
短时上限 ρ <= 0.80
```

剩余 20%～30% 用于 p99 抖动、温升降频、RGA 竞争和模型切换。

当前工程还有一个必须正视的粗略容量信号：旧的约 49% NPU 基线只让 camera1 leader 和
IMX415 两个源提交推理，每路约 6.7 次/秒；若关闭结果复用后仍让六路都按 150 ms 提交，
总提交量会从约 13.4 次/秒增至约 40 次/秒，即约 3 倍。若模型耗时近似，粗略外推会超过
100% NPU 容量。该外推不是实测结论，但足以说明：

- `external_reuse_enable=false + inference_interval_ms=150` 只能用于短时功能验证；
- 在中央调度、过期取消和容量准入完成前，不能把它作为稳定量产配置；
- 临时稳定基线可以增大每路推理间隔，使总 job 率接近旧基线，但具体值仍需按模型 p95
  服务时间计算。

仅作算例：若 COCO 和 PPE 的 p95 都是 30 ms，六路 person 4 FPS、PPE 2 FPS：

```text
ρ = 6 × (4 × 30 + 2 × 30) / 1000 = 1.08
```

即 108%，不可准入。降为 person 3 FPS、PPE 1 FPS 时：

```text
ρ = 6 × (3 × 30 + 1 × 30) / 1000 = 0.72
```

接近建议上限。实际数值必须使用本机 `average_us/p95_us/p99_us`，不能套用这个算例。

### 8.4 过载降级顺序

不改变画质时按以下顺序保护系统：

1. 丢弃已被更新帧取代、尚未开始的推理 job；
2. 先取消超过截止时间的 Specific job；
3. 再取消超过截止时间的 PPE job；
4. 保证每路 person 和 PPE 的最低服务率；
5. 按配置延长低优先级任务周期；
6. 停止模型 warm-up、诊断上传和非紧急后台 I/O；
7. 仍超载则明确上报告警 `capacity_exceeded`，不静默积累延迟。

视频采集、合成和编码 FPS 不随推理过载降低。

### 8.5 可选的进一步效率方案

- 同一帧的 person 与 PPE 输入规格相同时，复用 RGA 预处理输出；
- COCO/PPE 模型实例可供六路共用，但每路都必须实际运行；
- 使用轻量跟踪器在同一路内部平滑 30 FPS OSD，不跨路共享检测；
- 如果业务语义允许，可让 PPE 只处理 person 产生的 ROI；该方案必须单独做召回率验证；
- 长期需要六路高检测 FPS 时，优先考虑共享 backbone 的多头模型或升级到更高算力 SoC，
  不用无限压缩采样间隔。

## 9. 代码改造清单

### 9.1 推理核心

1. 用动态 `ModelRegistry` 替代固定四模型数组；
2. 引入 `constexpr kInferenceSourceCount = 6`；
3. 路由、类别过滤、统计和结果缓存按六路组织；
4. `scheduler_slot` 改为明确的 `stream_id`，camera1～camera5 分别为 0～4，IMX415 为 5；
5. 用 `InferenceScheduler` 统一接收六路 job；
6. 移除全局 NPU 锁上的无序竞争，只允许 NPU worker 调用 RKNN；
7. `updated_mask` 改为动态结果列表或足够宽的位图；
8. 结果携带 `stream_id/frame_id/model_id/model_version/capture_ts/infer_start/infer_end`；
9. 删除或永久禁用 `ExternalInferenceReuseState` 的跨源结果复制逻辑；
10. 每路分别只保留一个待执行 Person、PPE 和 Specific job，新帧替换同类旧 job。

### 9.2 视频管线

1. `VisibleRtspPipeline` 构造时注入唯一 `stream_id`；
2. 推理提交改为非阻塞 `scheduler.submitLatest()`；
3. RGA 完成输入预处理后立即释放解码帧 lease；
4. OSD 从 `ResultStore` 读取相同 stream 的最新结果；
5. IMX415 也走 FD 直连路径，避免 BGR 大帧物化；
6. 视频主链不等待模型加载、推理、SQLite、MQTT 或诊断上传。

### 9.3 模型热更新

采用 generation 切换：

```text
下载到 staging
 -> SHA256 + 签名 + manifest 校验
 -> 创建新 RKNN context
 -> 固定样本自检
 -> warm-up
 -> 原子切换 route generation
 -> 新 job 使用新版本
 -> 旧 job 排空
 -> 释放旧 context
```

若新模型加载、输出 shape、标签数量、固定样本或 warm-up 失败，保持旧 generation，不影响活动
推理。模型 manifest 至少包含：

```json
{
  "model_id": "ppe",
  "version": "2026.07.24.1",
  "target": "rk3568",
  "runtime_min": "2.3.2",
  "input_shape": [1, 640, 640, 3],
  "input_format": "NHWC_UINT8",
  "classes": 17,
  "sha256": "...",
  "signature": "...",
  "estimated_p95_us": 30000
}
```

## 10. 稳定性与效率优化

### 10.1 HealthSupervisor

新增统一健康监督器，各模块每秒上报单调时钟心跳：

| 模块 | 不健康条件示例 | 局部恢复 |
|---|---|---|
| RTSP 输入 | 2 s 无新帧 | 重建该路 demux/decode |
| IMX415 | 2 s 无 DQBUF | 重启 V4L2 管线/RKAIQ |
| NPU worker | job 执行超时 | 停止接单，重建模型上下文 |
| Mosaic | 输出 FPS 连续低于 25 | 清队列并重建合成/编码 |
| RTSP 输出 | 发送停滞或队列满 | 断开并从新 IDR 重连 |
| SQLite | 连续事务失败 | 切只读/内存缓冲并告警 |
| 磁盘 | 空闲低于 512 MB | 停录像并执行保留策略 |
| 温度 | 超过重度阈值 | 降推理任务率，不降视频质量 |
| MQTT | 长期断开 | 本地 outbox，指数退避 |

只有关键业务健康时才发送 systemd `WATCHDOG=1` 和喂硬件 watchdog。局部故障先局部重建，多次
失败再退出进程，进程多次失败再由硬件 watchdog 重启整机。

### 10.2 资源边界

- 所有队列有容量、最大帧龄和丢弃计数；
- 禁止 detached 线程持有可能被销毁的 manager；
- 诊断、OTA、MQTT、SQLite 使用普通调度，不进入实时 CPU；
- cgroup/systemd 设置内存高水位和文件句柄限制；
- journald 限速、限容量并持久化关键日志；
- 事件录像、诊断包、模型备份分别设置容量和数量保留；
- 每 24 小时记录 RSS、DMA-BUF、文件描述符和线程数趋势，用于泄漏检测。

### 10.3 线程优先级

实时优先级建议顺序：

```text
IMX415 capture
> RTSP decode/process
> mosaic/encoder/output
> inference scheduler/NPU
> recorder/MQTT/OTA/diagnostics
```

NPU 推理不能高于输出线程，否则模型执行和后处理可能饿死 RTSP 发包。`SCHED_RR` 调整必须同时
观察 IRQ 分布、软中断、p99 帧龄和网络重传。

## 11. 远程运维目标架构

```text
运维人员
  -> HTTPS + MFA + RBAC
  -> 运维 API / Web
       ├─ PostgreSQL：设备、版本、命令、审计
       ├─ 对象存储：签名 OTA/模型/诊断包
       ├─ MQTT Broker：命令、状态、事件
       ├─ Metrics/Alert：时序指标与告警
       └─ WireGuard Bastion：受审批的临时维护通道

RK3568
  ├─ video-ai.service：视频与推理数据面
  ├─ edge-agent.service：命令、状态、OTA 控制面
  ├─ local outbox：断网期间持久化
  ├─ release slots：current / previous / staging
  └─ HealthSupervisor + watchdog
```

建议把远程 agent 与视频主进程拆成两个服务。agent 崩溃不影响视频，视频重启也不会丢失命令
执行记录和 OTA 状态。

## 12. 远程运维可实施能力

### 12.1 设备身份与安全接入

每台设备出厂写入：

- 唯一 `device_id`；
- 独立客户端证书和私钥；
- OTA 发布公钥；
- 设备批次、硬件版本和站点信息。

实施：

1. Mosquitto 禁止匿名；
2. MQTT 使用 TLS 1.2+，每台设备独立证书或凭据；
3. ACL 限制设备只能发布自己的上行 Topic、订阅自己的下行 Topic；
4. Web/API 使用 HTTPS、MFA、RBAC；
5. 私钥存放在 root/agent 专属目录，权限 `0600`；
6. 高危命令增加审批、短时有效期和审计。

命令消息：

```json
{
  "cmd_id": "uuid",
  "device_id": "rk3568_node_001",
  "type": "model_switch",
  "issued_at_ms": 1784851200000,
  "expires_at_ms": 1784851260000,
  "nonce": "128-bit-random",
  "payload": {},
  "signing_key_id": "ops-2026-01",
  "signature": "base64..."
}
```

设备先验证签名、device_id、有效期和 nonce，再以 `cmd_id` 查询本地 SQLite 命令表。相同命令
返回原结果，不重复执行。

### 12.2 遥测、日志和告警

30 秒健康上报：

```json
{
  "device_id": "rk3568_node_001",
  "boot_id": "...",
  "app_version": "1.0.0",
  "uptime_sec": 12345,
  "temperature_c": 62.5,
  "cpu_percent": 42.0,
  "memory_percent": 55.0,
  "disk_free_mb": 2048,
  "streams": {
    "camera1": {"online": true, "fps": 30, "frame_age_ms": 83},
    "imx415": {"online": true, "fps": 30, "frame_age_ms": 42}
  },
  "inference": {
    "npu_percent": 68,
    "queue_depth": 2,
    "deadline_miss_total": 0
  },
  "output": {"fps": 30, "render_estimate_ms": 145}
}
```

告警至少覆盖：

- 摄像头断流、重复重连；
- 输出 FPS/帧龄超限；
- NPU timeout、deadline miss、容量不足；
- 过温、内存增长、磁盘不足；
- SQLite 损坏、MQTT outbox 堆积；
- 服务重启风暴、watchdog 复位；
- OTA/模型切换失败、签名验证失败；
- 证书即将过期。

日志按 `boot_id + service + stream_id + trace_id` 关联。默认上传结构化摘要，完整 journal 和诊断
包按需上传，避免日志反向占满链路。

### 12.3 远程诊断

扩展现有 `DiagnosticsCollector`，诊断包包含：

- 最近 30 分钟关键日志；
- 当前生效配置和脱敏后的差异；
- 应用/模型/标签 manifest 与 SHA256；
- RKNN Runtime、driver、MPP、RGA、内核版本；
- 每路 FPS、帧龄、队列、重连和丢弃统计；
- p50/p95/p99 延迟和推理耗时；
- CPU/内存/温度/磁盘/网络/文件描述符；
- 最近重启原因、watchdog 状态、core dump 索引；
- V4L2 和 MediaMTX 状态。

诊断包在本地加密或通过 HTTPS/mTLS 上传；配置、URL、用户名、Token 和证书私钥必须脱敏。

### 12.4 配置管理

配置下发采用：

```text
schema 校验
 -> 语义校验
 -> dry-run
 -> 生成差异
 -> 备份
 -> 原子替换
 -> reload/restart
 -> 60～300 s 健康观察
 -> 成功确认或自动回滚
```

配置分层：

```text
factory defaults
< fleet profile
< site profile
< device override
```

每次状态上报包含最终生效配置 hash，平台持续检查期望状态和实际状态是否漂移。

### 12.5 模型 OTA

模型更新支持：

- 分别更新 person 或 PPE 模型并保持六路路由一致；
- 多路批量修改但逐台/逐路生效；
- shadow/warm-up 后原子切换；
- 记录模型版本对应的告警和误报率；
- 一键回滚到 previous；
- 灰度设备 1% → 10% → 50% → 100%；
- 每一阶段以崩溃率、温度、NPU 利用率、deadline miss 和业务指标作为自动暂停条件。

### 12.6 应用与系统 OTA

应用层采用版本目录：

```text
/userdata/rk3568_inspection_terminal/releases/<version>
/userdata/rk3568_inspection_terminal/current -> releases/<version>
/userdata/rk3568_inspection_terminal/previous -> releases/<old>
```

流程：

```text
签名包下载到 staging
 -> 解包到新版本目录
 -> 离线校验和自检
 -> 原子切换 current
 -> 重启服务
 -> 健康门控
 -> 成功固化 previous
 -> 失败自动切回 previous
```

完整 rootfs/内核升级建议使用 RAUC/SWUpdate 一类 A/B 方案，并与 bootloader bootcount/rollback
配合。应用版本目录不能替代内核/rootfs 的断电安全 A/B。

### 12.7 受控远程访问

常态运维不暴露 SSH 到公网。设备主动建立 WireGuard 到堡垒机：

- 默认无维护路由或只允许平台探针；
- 工单审批后临时放通指定人员、指定设备、指定时长；
- 记录登录、命令和文件传输审计；
- 到期自动撤销；
- 禁止把 RTSP、MQTT、Web 管理口直接映射到公网。

### 12.8 备份、恢复与灾难演练

备份对象：

- 工厂身份和公钥；
- 当前/上一版本应用、配置、模型 manifest；
- 必要的事件元数据；
- 平台设备清单、命令和审计数据库。

录像按业务要求决定是否上云。每季度执行：

- 单设备恢复；
- Broker/平台中断；
- OTA 中途断电；
- 错误模型回滚；
- 磁盘损坏/SQLite 恢复；
- 证书轮换；
- 堡垒机不可用。

## 13. MQTT Topic 与命令状态机

建议 Topic：

```text
devices/{device_id}/status
devices/{device_id}/telemetry
devices/{device_id}/events
devices/{device_id}/commands
devices/{device_id}/commands/{cmd_id}/progress
devices/{device_id}/commands/{cmd_id}/result
devices/{device_id}/ota/progress
devices/{device_id}/diagnostics
```

命令状态必须持久化：

```text
RECEIVED
 -> VERIFIED
 -> RUNNING
 -> VERIFYING
 -> SUCCEEDED
              \-> FAILED
              \-> ROLLED_BACK
```

设备重启后从 SQLite 恢复非终态命令。危险命令不能仅靠 MQTT QoS 1 保证一次执行，必须依赖
`cmd_id` 幂等。

## 14. 分阶段实施计划

### Phase 0：基线与纠错，2～3 天

- 关闭 `external_reuse_enable`；
- README 和配置明确六路独立结果；
- 增加六路各自 `inference_count`，确认 camera2～camera5 真的执行；
- 建立 T0～T6 分段测量；
- 分别测试 WebRTC、低缓存 ffplay、业务客户端；
- 保存当前 330/220/110 ms 基线和 24 小时资源曲线。

验收：六路计数都增长，跨路结果复制计数为 0。

### Phase 1：六路路由与中央调度，1～2 周

- 引入六路 `stream_id`；
- 实现 ModelRegistry、ResultStore、InferenceScheduler；
- 配置六路 person/PPE 路由，并解析六个默认关闭的 Specific 占位及周期；
- 完成容量准入、过期取消、公平性和指标；
- 删除跨源结果复用；
- 完成 24/72 小时压力测试。

验收：

```text
六路基础任务最低服务率达标
六路 PPE 任务最低服务率达标
只对 enable=true 且验证通过的逐路 Specific 任务执行
Specific 失败不影响该路及其他路的 person/PPE
任一路断流不影响其他路
结果 stream_id/model_version 不串路
NPU 正常利用率 <= 70%
推理队列不会随时间增长
```

### Phase 2：低延迟，3～5 天

- 先切 WebRTC/业务播放器低延迟；
- 输出队列 4→2、包队列 8→3 分步 A/B；
- Windows `rtbufsize` 4M→3M→2M 分步 A/B；
- 实现 latest 与 source_timestamp 两种同步模式；
- 记录 p50/p95/p99，不用单点最小值验收。

阶段目标而非承诺值：

| 指标 | 当前 | 第一目标 |
|---|---:|---:|
| RTSP→现实 p50 | 330 ms | ≤250 ms |
| IMX415→现实 p50 | 220 ms | ≤160 ms |
| 两路真实时间差 p50 | 110 ms | ≤80 ms |
| 输出 FPS | 30 | 30 |
| 分辨率/码率 | 当前值 | 不降低 |

达到目标后再决定是否继续冲击 RTSP 200 ms、IMX415 120 ms；未分段定位前不承诺该档位。

### Phase 3：远程 agent 与安全闭环，2～3 周

- 拆分 `edge-agent.service`；
- 修复 Topic 发布、接入 RemoteManager 和活动 InferenceService；
- mTLS、ACL、签名、防重放、幂等和审计；
- 配置/模型更新健康门控和自动回滚；
- HealthSupervisor + systemd watchdog；
- 平台告警和诊断包上传。

### Phase 4：应用 A/B、灰度与规模运维，2～4 周

- 版本目录原子切换或 RAUC/SWUpdate；
- 灰度发布和自动暂停；
- WireGuard 堡垒接入；
- 证书轮换、备份恢复和灾难演练；
- 100 台级断线重连、命令风暴和 Broker 故障测试。

### Phase 5：batch 可行性实验，可选 3～5 天

- 只针对 COCO 导出 batch=2/4；
- 修改 RGA 输入拼接和后处理拆分；
- 比较 batch=1/2/4 的吞吐、p95/p99、温度、内存和精度；
- 不满足第 7.3 节门槛则删除实验开关，保持 batch=1。

## 15. 验收与故障注入

### 15.1 视频与推理

- 六路连续运行 72 小时；
- 逐路断开/恢复 RTSP；
- IMX415 断开、RKAIQ 重启；
- MediaMTX 重启、网络抖动、TCP 断连；
- NPU 模型推理超时和加载失败；
- RGA/MPP 错误回退；
- 六路 person/PPE 模型版本切换；
- 温度进入轻/中/重度阈值；
- 确认视频仍为 1080p30/12 Mbps，且无跨路框。

### 15.2 远程运维

- Broker 断开 1 小时后恢复；
- 重复投递相同 `cmd_id`；
- 过期命令、错误签名、重放 nonce；
- 下载中断、SHA256 错误、签名错误；
- OTA 解包中断电、启动失败、健康检查失败；
- 磁盘满、只读文件系统、SQLite WAL 损坏；
- 证书过期和轮换；
- 设备时间漂移；
- 平台向 100 台设备分批下发并随机离线 20%。

### 15.3 发布门槛

```text
无跨路结果复用
无未界定队列
72 h 无持续内存/FD增长
服务重启可恢复
OTA 失败自动回滚
命令重复不重复执行
高危命令全部有审计
p95 延迟与最低推理服务率达标
温控降载不降低视频分辨率、帧率和码率
```

## 16. 风险与决策点

1. 六路“每帧 person+PPE 双模型”与 RK3568 1 TOPS 单 NPU 的容量存在根本冲突；先明确每路所需检测 FPS。
2. 当前只需 COCO 与 PPE 两个常驻模型上下文；后续新增模型时仍要实测内存，不能在每帧之间加载/卸载模型。
3. 严格物理同步和最低端到端延迟是相互冲突的目标，需要分别提供预览模式与分析模式。
4. TCP 稳定但拥塞时有队头阻塞；UDP 延迟低但丢包会损坏画面，必须按网络质量选择。
5. batch 可能提高吞吐，也可能增加凑批延迟和内存；不应在缺少板端 A/B 数据时进入生产。
6. 远程管理代码“存在”不等于“已量产接入”；安全、幂等、健康门控和回滚缺一不可。

## 17. 外部参考

- Rockchip RKNN Model Zoo：<https://github.com/airockchip/rknn_model_zoo>
- MediaMTX WebRTC 读取：<https://mediamtx.org/docs/read/webrtc>
- MediaMTX 配置参考：<https://mediamtx.org/docs/references/configuration-file>
- Mosquitto TLS：<https://mosquitto.org/man/mosquitto-tls-7.html>
- systemd watchdog：<https://www.freedesktop.org/software/systemd/man/latest/systemd.service.html>
- RAUC 更新框架：<https://rauc.readthedocs.io/>
- WireGuard Quick Start：<https://www.wireguard.com/quickstart/>
