# 板端监控与运行统计学习文档

> 模块范围：板端系统指标、业务指标、健康状态、metrics 文件、watchdog 和运行验证。  
> 主要源码：`include/monitoring/runtime_statistics.h`、`include/monitoring/board_status_collector.h`、`src/monitoring/board_status_collector.cpp`、`include/monitoring/health_supervisor.h`、`src/monitoring/health_supervisor.cpp`、`include/monitoring/metrics_collector.h`、`src/monitoring/metrics_collector.cpp`、`include/app/runtime_monitor.h`、`src/app/runtime_monitor.cpp`。  
> 主要配置：`config/sensors.ini` 中 `statistics`、`watchdog`、`storage`、`mqtt`，以及 metrics 文件 `/tmp/rk3568_app_metrics.json`。

## 第一部分：实现与数据流

### 1. 模块定位

板端监控模块的作用是把系统运行状态变成可观测数据，供日志、Qt 上位机、远程运维和验收测试使用。

它覆盖两类指标：

- 系统指标：CPU、内存、温度、磁盘、网络、DMA-BUF、CMA、进程内存等。
- 业务指标：六路帧率、丢帧、推理次数、推理延迟、scheduler 状态、ResultStore 状态、合成/编码延迟等。

监控模块不直接替代实机测试。它提供证据采集能力，但不能凭代码推断宣布板端性能达标。

### 2. 总体数据流

```text
各业务模块统计
  -> RuntimeStats / pipeline stats / worker stats
  -> RuntimeMonitor 主循环
      -> BoardStatusCollector::sample()
      -> HealthSupervisor::update()
      -> MetricsFileWriter / writeBoardMetricsFile
      -> /tmp/rk3568_app_metrics.json
      -> verbose log / SQLite / MQTT uploader
  -> Qt monitor 读取 metrics JSON
  -> 远程诊断/状态上报读取 metrics 或内部状态
```

### 3. `runtime_statistics.h`：基础统计原语

基础统计结构包括：

- `AtomicCounter`：线程安全计数。
- `RateCounter`：窗口化速率，例如 FPS、IFPS。
- `LatencyStats`：延迟样本统计。
- `SuccessRateCounter`：成功率。
- `QueueStats`：队列深度、丢弃、峰值等。

这些结构给视频、推理、输出和监控模块提供统一统计方式。实时路径中应尽量使用轻量原子操作，避免频繁锁和大对象分配。

### 4. `BoardStatusCollector`：系统状态采集

`BoardStatusCollector` 本身不创建后台线程，而是由 runtime monitor 周期调用 `sample()`。

#### 4.1 温度

从 `/sys/class/thermal/thermal_zone*/temp` 读取温度，取最大值作为关键温度参考。NPU 温度或板端 SoC 温度超过阈值时会进入健康告警。

#### 4.2 CPU

从 `/proc/stat` 读取累计 tick，通过相邻两次采样差值计算 CPU 使用率。它不是读一次就得到瞬时值，而是依赖 delta。

#### 4.3 内存

从 `/proc/meminfo` 读取：

- `MemTotal`
- `MemAvailable`
- CMA 相关字段

同时读取进程内存：

- `/proc/self/status`
- `/proc/self/smaps_rollup`

这样可以区分系统可用内存、进程 RSS/PSS 和 CMA/DMA 资源。

#### 4.4 allocator/heap

如果环境支持 jemalloc，会尝试通过 `mallctl` 读取分配器统计；否则使用 glibc 的 `mallinfo2` 或兼容接口。统计中会注意 overflow 风险。

项目约束强调：不能只看 RSS 判断泄漏。DMA-BUF、CMA、MPP/V4L2 buffer 和对象池占用也必须纳入。

#### 4.5 DMA-BUF

DMA-BUF 信息可能来自：

- `/sys/kernel/dmabuf/buffers`
- `/sys/kernel/debug/dma_buf/bufinfo`

DMA-BUF 对视频系统很重要，因为帧 buffer、RGA、MPP 编码/解码都可能占用这类资源。RSS 不一定能反映 DMA-BUF 泄漏。

#### 4.6 磁盘与网络

磁盘通过 `statvfs("/")` 读取容量和可用空间。网络通过 `/sys/class/net/*/operstate` 以及 rx/tx 统计读取接口状态和流量。

### 5. 业务状态采集

`RuntimeMonitor` 会整合多个模块的运行统计：

- RTSP/V4L2 每路 online、FPS、decode queue、drop count。
- FrameHub/Mosaic 延迟和帧统计。
- EncodedMediaService 编码帧数、RTSP packet queue。
- `NpuInferenceWorker` 每路每任务 attempts/success/fail/published。
- `InferenceScheduler` accepted/replaced/taken/expired/rejected/depth/utilization。
- `ResultStore` publish/reject/evict/latest 状态。

这让 Qt 和远程状态不仅看到“系统负载”，还能看到“业务是否真的在跑”。

### 6. `HealthSupervisor`：健康门控

`HealthSupervisor` 根据阈值判断健康级别。默认阈值包括：

- NPU 温度 warning 60，critical 75。
- 内存 warning 80%，critical 95%。
- 队列占用 warning 0.7，critical 0.9。
- 推理延迟 warning 200ms，critical 500ms。
- 成功率 warning 0.8，critical 0.5。

它会检查：

- 温度。
- 内存。
- 平均推理延迟。
- 推理成功率。
- 各流队列深度和丢弃。
- 六路 Person/PPE 是否有完成记录。

告警回调通常只在级别升级时触发，恢复健康后重置。

### 7. `RuntimeMonitor` 主循环

`runRuntimeMonitor()` 是板端运行监控主循环，典型周期：

- 每 200ms 处理 watchdog、systemd notify、停止信号等。
- 每 1s 采集系统与业务 metrics。
- 每 5s 输出 verbose log、写入存储、触发 MQTT 上传等。

它还处理：

- SIGINT/SIGTERM 停止。
- systemd watchdog 通知。
- `watchdog.enable` 配置。
- `[Verifier]` 和 `[RuntimeStats]` 日志。
- 六路 Person/PPE 完成情况验证。

### 8. metrics JSON

`writeBoardMetricsFile()` 会把监控数据写到：

```text
/tmp/rk3568_app_metrics.json
```

写入方式是先写临时文件再 rename，避免 Qt 读取到半截 JSON。

JSON 中包含的典型字段：

- timestamp。
- 模型 latency、counts、fps、success rate。
- NPU worker stats。
- scheduler stats。
- result_store stats。
- frames、CPU、memory、disk、process。
- dmabuf、cma、network。
- latency metrics。
- decode queues。
- descriptor stats。
- mpp buffer。
- mosaic stats。
- health。
- stream_1 到 stream_6 的状态和延迟。

Qt 上位机主要消费这个文件，远程诊断也可以把它作为证据之一。

### 9. 存储与远程上报

配置中有 SQLite 存储和 MQTT 相关开关。runtime monitor 在 verbose 周期可以：

- 写板端状态到 SQLite。
- 触发 MQTT uploader 上报 telemetry。
- 为诊断包提供最新 metrics。

这些操作应保持在监控/上报链路中，不能阻塞视频主链。

### 10. 常见问题定位

| 现象 | 优先检查 |
|---|---|
| Qt 显示 stale | `/tmp/rk3568_app_metrics.json` 修改时间、RuntimeMonitor 是否运行、写文件权限 |
| 内存持续增长 | RSS/PSS、DMA-BUF、CMA、MPP/V4L2 buffer、对象池、队列深度 |
| NPU 温度告警 | thermal zone、NPU worker 负载、散热、模型频率 |
| 某路显示在线但无推理 | 每路 frame count、Person/PPE completions、scheduler reject |
| metrics JSON 解析失败 | 原子写是否成功、磁盘空间、JSON 字段类型 |
| watchdog 重启 | 主循环是否卡住、systemd watchdog interval、长阻塞调用 |

### 11. 源码走读路线

建议这样读监控模块：

1. `include/monitoring/runtime_statistics.h`  
   看基础计数器和延迟统计怎么抽象。

2. `include/monitoring/board_status_collector.h` 与 `.cpp`  
   看系统指标从哪些 `/proc`、`/sys` 路径采集。

3. `include/monitoring/health_supervisor.h` 与 `.cpp`  
   看健康阈值、告警级别和回调触发条件。

4. `include/monitoring/metrics_collector.h` 与 `.cpp`  
   看 metrics 文件写入方式和 JSON 组织。

5. `src/app/runtime_monitor.cpp`  
   这是整合点。重点读主循环、1s 采样、5s verbose、watchdog/systemd notify、六路 verifier。

6. `qt_monitor/monitor_metrics.cpp`  
   反向看 Qt 读了哪些字段，能帮助理解 metrics JSON 的外部契约。

### 12. metrics JSON 字段分层

可以按五层理解 `/tmp/rk3568_app_metrics.json`：

| 层级 | 代表字段 | 作用 |
|---|---|---|
| 时间层 | `timestamp`、stale 相关 | 判断数据是否新鲜 |
| 系统层 | CPU、memory、disk、temperature、network | 判断板端资源 |
| 视频层 | per-stream FPS、drop、stale、mosaic stats | 判断输入和输出链 |
| 推理层 | model latency、NPU worker、scheduler、result_store | 判断 AI 任务是否真实运行 |
| 健康层 | health level、warnings、critical flags | 给 Qt/远程运维做摘要 |

字段设计要稳定。Qt、云端和测试脚本都是消费者，字段改名会造成观测断裂。

### 13. 采样频率与成本

当前 runtime monitor 大致有三个节奏：

```text
200ms: watchdog/systemd/stop signal 等轻量循环
1s:   系统和业务 metrics 采样
5s:   verbose log、SQLite、MQTT 上报等较重动作
```

采样频率不是越高越好：

- 频繁扫描 `/proc/self/smaps_rollup` 成本较高。
- debugfs 读取可能阻塞或权限受限。
- JSON 太大或写太频繁会增加 I/O。
- 远程上报太频繁会影响网络和云端压力。

因此监控要在“足够观测”和“不干扰主链”之间平衡。

### 14. 健康告警分级

可以把健康状态理解为：

```text
Healthy
  -> Warning
  -> Critical
```

典型 Warning：

- 温度接近高位但未到保护。
- 队列深度持续偏高。
- 推理延迟超过 warning 阈值。
- 成功率下降但未完全失败。

典型 Critical：

- 温度达到 critical。
- 内存接近耗尽。
- Person/PPE 固定任务停止。
- 队列长期满载。
- 视频关键链路持续无输出。

告警应该有维度，例如 stream id、task class、队列名、模块名。只有一句“系统异常”对排障价值很低。

### 15. 稳定性测试证据模板

如果要用监控数据支撑 24/72 小时测试，至少记录：

```yaml
run_id: stability-YYYYMMDD-NNN
device_id: ""
commit_sha: ""
binary_sha256: ""
config_sha256: ""
model_sha256:
  coco: ""
  ppe: ""
start_time: ""
planned_end_time: ""
metrics_file: /tmp/rk3568_app_metrics.json
sampling_interval_sec: 300
hourly_summary:
  - hour: 1
    max_temp_c: 0
    max_pss_mb: 0
    max_dmabuf_mb: 0
    person_ppe_all_streams_alive: true
    rtsp_reconnects: 0
    dropped_frames: 0
```

注意：这个模板只是学习和测试记录格式。没有真实板端运行数据时，不能填假数。

### 16. 常用派生指标

原始计数需要转成派生指标才容易看：

- 每路 FPS = 帧计数窗口增量 / 时间窗口。
- 每任务 IFPS = 推理完成数窗口增量 / 时间窗口。
- 推理成功率 = success / attempts。
- scheduler 丢弃率 = rejects / submitted。
- queue 占用率 = depth / capacity。
- 端到端延迟 = T4 - T0。
- 结果年龄 = 当前时间 - result.capture_mono_ns。
- DMA-BUF 增长率 = 当前 dmabuf - 基线 dmabuf。

面试中经常会追问“你怎么看这个指标”，不要只背字段名，要能说出分子、分母和单位。

### 17. 手工排障实验

1. metrics stale 实验  
   暂停主程序写 metrics，确认 Qt stale 和远程状态都能反映。

2. 队列过载实验  
   提高输入压力或降低编码能力，观察 queue ratio、drop count 和 health warning。

3. NPU 固定任务验证  
   观察六路 Person/PPE completion 是否在窗口内增长。

4. 内存趋势实验  
   记录 RSS、PSS、DMA-BUF、CMA 四条曲线，检查是否只有某一类增长。

5. watchdog 卡死实验  
   在非生产测试环境模拟主循环卡住，确认 systemd/watchdog 行为和日志。

### 18. 模块验收检查表

- metrics 文件按周期原子更新。
- Qt 能读取并识别 stale。
- 六路视频和 Person/PPE 统计都有维度。
- scheduler、worker、result_store 统计可见。
- RSS/PSS/DMA-BUF/CMA 不混为一个指标。
- HealthSupervisor 能区分 warning 和 critical。
- watchdog/systemd notify 不阻塞主循环。
- SQLite/MQTT 上报失败不影响视频主链。
- 监控日志不输出密码、token、私钥。
- 稳定性结论必须有真实采样记录支撑。

## 第二部分：笔试与面试题

### 笔试题

1. 为什么不能只用 RSS 判断视频系统是否内存泄漏？  
   参考要点：DMA-BUF、CMA、MPP/V4L2 buffer 可能不完全体现在 RSS 中。

2. `BoardStatusCollector` 为什么通过两次 `/proc/stat` 差值计算 CPU 使用率？  
   参考要点：CPU tick 是累计值，瞬时使用率需要时间窗口。

3. metrics JSON 为什么要用临时文件加 rename 写入？  
   参考要点：避免读者看到半写入文件，保证 JSON 原子更新。

4. HealthSupervisor 检查六路 Person/PPE 完成记录有什么意义？  
   参考要点：确认业务固定任务真的运行，而不只是视频有画面。

5. DMA-BUF 统计在本项目中为什么重要？  
   参考要点：视频帧、RGA、MPP、V4L2 都依赖 DMA-BUF，泄漏会影响系统稳定。

6. watchdog 和普通日志监控有什么区别？  
   参考要点：watchdog 用于自动恢复卡死进程；日志用于观测和定位。

7. 队列占用率告警能提前发现什么问题？  
   参考要点：处理速度低于输入速度、延迟即将增长、过载或下游阻塞。

8. 为什么监控模块不应在视频主链中做阻塞上报？  
   参考要点：网络/磁盘阻塞会拖慢实时视频，监控应异步或低优先级。

9. `source_stale` 与 stream online 指标有什么区别？  
   参考要点：stale 关注最近帧年龄；online 可能来自连接或帧计数增长。

10. 监控数据如何支撑 24/72 小时稳定性测试？  
    参考要点：周期采集、趋势、告警、重启/断流记录、资源增长证据。

### 相关八股题

1. RSS、PSS、VSS 分别表示什么？  
   参考要点：RSS 是常驻物理页；PSS 按比例分摊共享页；VSS 是虚拟地址空间大小。

2. `/proc/stat` 的 CPU tick 为什么要用差分计算使用率？  
   参考要点：内核暴露的是累计 tick，单次读数不是瞬时百分比。

3. load average 和 CPU usage 有什么区别？  
   参考要点：load 反映可运行/不可中断任务压力；CPU usage 反映 CPU 时间占用比例。

4. CMA 和 DMA-BUF 为什么对视频系统重要？  
   参考要点：硬件编解码、RGA、显示和相机常依赖连续内存或共享 buffer。

5. 看门狗 watchdog 的软件喂狗和硬件复位分别解决什么问题？  
   参考要点：周期心跳证明主循环活着；超时由硬件或系统恢复卡死状态。

6. p95/p99 延迟统计为什么需要足够样本数？  
   参考要点：样本太少分位数不稳定，容易误判长尾。

7. 什么是 hysteresis 滞回？告警系统为什么需要它？  
   参考要点：升降阈值或恢复窗口不同，避免状态在临界点频繁抖动。

8. 原子写文件常用的 temp + rename 为什么有效？  
   参考要点：同文件系统 rename 原子替换，读者不会看到半写内容。

9. 监控采样为什么也可能影响被监控系统？  
   参考要点：频繁读 smaps/debugfs、写磁盘、压缩日志会带来 CPU/I/O 开销。

10. 为什么排查内存泄漏不能只看 RSS？  
    参考要点：共享页、allocator 缓存、DMA-BUF、CMA、文件缓存和对象池都会影响现象。

### 面试题

1. 如果运行 8 小时后系统卡顿，你会看哪些监控指标？  
   参考要点：PSS/RSS、DMA-BUF/CMA、队列深度、RGA/MPP/NPU 延迟、温度、丢帧。

2. 如何设计“某一路推理停止”的告警？  
   参考要点：按 stream_id+task_class 统计 completions；窗口内无增长触发；排除该路离线。

3. metrics 文件 stale 但主程序还在运行，可能是什么问题？  
   参考要点：RuntimeMonitor 卡住、写文件失败、磁盘满、权限、主循环异常。

4. 如果 CPU 不高但画面延迟高，你会看什么？  
   参考要点：RGA/NPU/MPP、RTSP queue、FrameHub sync 等待、DMA-BUF/CMA、网络输出。

5. 如何避免监控采集本身影响实时性能？  
   参考要点：降低采样频率、缓存 fd/路径、避免大文件频繁扫描、异步写入、限制 JSON 大小。

6. 如果 HealthSupervisor 频繁 warning/healthy 抖动，你会怎么改？  
   参考要点：滞回、连续窗口、冷却时间、分级阈值，避免降低真实告警敏感度。

7. 如何证明 glibc 基线稳定后再做 jemalloc A/B？  
   参考要点：记录同版本程序/配置/模型，长时间 PSS/DMA/CMA/队列趋势，再切 allocator 对比并可回滚。

8. 远程运维要读取板端状态，为什么不应该直接读所有内部对象？  
   参考要点：需要窄接口、线程安全、权限和审计，避免破坏运行时状态。

9. 如果 Qt 显示某路 packet loss 高，板端该查哪里？  
   参考要点：输入 decode drop、FrameHub drop、scheduler reject、RTSP packet queue overflow、网络接口统计。

10. 你会如何定义“证据等级 L3/L4/L5”的监控材料？  
    参考要点：L3 自动化测试；L4 板端功能记录；L5 性能/资源门槛和实测指标。
