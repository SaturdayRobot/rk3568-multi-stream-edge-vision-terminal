# AI 推理调度与结果隔离学习文档

> 模块范围：六路 Person/COCO、PPE 和 Specific 占位任务的调度、执行和结果隔离。  
> 主要源码：`include/core/stream_identity.h`、`include/inference/scheduling/inference_job.h`、`include/inference/scheduling/inference_scheduler.h`、`src/inference/scheduling/inference_scheduler.cpp`、`include/inference/scheduling/npu_inference_worker.h`、`src/inference/scheduling/npu_inference_worker.cpp`、`include/inference/runtime/inference_service.h`、`src/inference/runtime/inference_service.cpp`、`include/inference/results/result_store.h`、`src/inference/results/result_store.cpp`。  
> 主要配置：`config/sensors.ini` 中 `visible_inference`、各 `specific_task_*`、模型路径与策略相关配置。

## 第一部分：实现与数据流

### 1. 模块定位

推理模块负责把视频输入管线提交的 DMA 帧变成检测结果。它不直接控制视频输出节奏，而是异步执行 NPU 推理，并把结果发布到 `ResultStore`。视频管线需要叠加检测框时，再按精确身份查询最近结果。

本模块要同时满足几个约束：

- 六路都要独立执行 Person/COCO 和 PPE。
- camera2 到 camera5 不能复用 camera1 的结果。
- COCO 和 PPE 使用不同模型任务，不能混入同一 batch。
- Specific 是每路独立占位任务，默认关闭。
- 单 NPU worker 是 RK3568 当前生产默认方案。
- 过期任务不能进入 NPU。

### 2. 流身份：`StreamId`

`include/core/stream_identity.h` 定义六路逻辑身份：

```text
Camera1 = 1
Camera2 = 2
Camera3 = 3
Camera4 = 4
Camera5 = 5
Imx415  = 6
```

项目后续所有推理、结果、OSD、统计都应使用这个身份，而不是简单区分“RTSP 槽位”和“IMX415 槽位”。

常用辅助函数包括：

- `streamIndex(StreamId)`：映射到数组索引。
- `inferencePolicyIndex(StreamId)`：映射到推理策略索引。
- `streamName(StreamId)`：输出日志可读名称。

### 3. 总体数据流

```text
VisibleRtspPipeline / V4l2CameraPipeline
  -> 当前 DMA 帧
  -> InferenceJob(Person)
  -> InferenceJob(PPE)
  -> NpuInferenceWorker::submit
  -> InferenceScheduler::submit
      -> validate
      -> mailbox replace / capacity check / utilization check
  -> NpuInferenceWorker::workerLoop
      -> InferenceScheduler::tryTake
      -> InferenceService::executeJob
      -> RKNN/RGA prepare + NPU infer
  -> ResultStore::publish
  -> 视频管线 ResultStore::latest(...)
  -> overlay 检测框
```

### 4. `InferenceJob`：推理任务的完整身份

`InferenceJob` 是推理系统的核心数据结构。一个 job 至少包含：

- `stream_id`：六路之一。
- `frame_id`：对应输入流的帧号。
- `capture_mono_ns`：采集或解码时间。
- `model_handle`：模型注册表中的 handle。
- `model_generation`：模型代际，热更新时用于隔离旧结果。
- `task_class`：Person、Ppe、Specific 或 Maintenance。
- `release_mono_ns`：最早可执行时间。
- `deadline_mono_ns`：调度截止时间。
- `expire_mono_ns`：过期时间。
- `estimated_cost_us`：调度估计成本。
- `InferenceFrameRef`：推理输入帧引用。

`InferenceFrameRef` 支持 DMA fd 或已映射数据，关键字段包括：

- `dma_fd`
- `width`、`height`
- `hor_stride`、`ver_stride`
- `pixel_format`
- `rotation`
- `lease`

校验会拒绝 invalid stream、invalid frame、无效时间、无效模型、无效任务、无效成本或无效帧引用。

### 5. 调度器：有界 mailbox + EDF + DRR

`InferenceScheduler` 不是普通 FIFO 队列。它的设计目标是：

- 保证固定任务 Person/PPE 的优先级。
- 每路每类任务只保留最新候选。
- 避免某一路或某类任务长期饿死。
- 过载时拒绝或替换，而不是无限积压。

#### 5.1 容量上限

默认最大容量来自：

```text
kStreamCount * kInferenceTaskClassesPerStream
```

当前六路，每路若按 Person、PPE、Specific、Maintenance 类别考虑，就是有限槽位。调度器内部还有 6x3 的 mailbox，用于 Person/PPE/Specific 等流内任务替换。

#### 5.2 submit 阶段

`submit()` 大致经过：

1. 校验 job。
2. 检查是否已经过期。
3. 检查是否比已有高水位还旧。
4. 如果同一路同一任务已有未执行 job，则替换旧 job。
5. 检查容量。
6. 检查利用率。
7. 插入候选并更新统计。

这意味着同一路 Person 如果连续提交多帧，而 NPU 来不及处理，旧 Person job 会被新 job 替换。

#### 5.3 优先级

优先级大致为：

```text
Person/PPE 固定任务
  > Specific
  > Maintenance
```

Specific 默认关闭，容量不足时应优先降频或暂停 Specific，不能影响 Person/PPE 固定任务。

#### 5.4 EDF 与 DRR

调度选择时同时考虑：

- 固定任务公平：Person/PPE 先进入同一个最高优先级候选池，不能因为 Person deadline 更早而让 PPE 长期饿死。
- DRR：每路每任务维护 deficit 和最近服务时间，按估计成本扣减，避免高频流长期占用 NPU。
- EDF：已过 deadline 的任务先抢救；普通候选中 deadline 作为公平性之后的平局条件。
- tie-break：老服务时间、stream id 等稳定规则。

可以理解为：固定任务先看公平性，只有紧急或平局时再看截止时间。

#### 5.5 过期任务处理

`tryTake()` 会清理过期任务。过期任务不能进入 NPU，因为推理完也只能得到已经没有实时价值的结果。

### 6. `NpuInferenceWorker`：单 worker 执行

`NpuInferenceWorker` 是实际消费 scheduler 的线程。当前生产默认是单 NPU worker：

```text
workerLoop
  -> scheduler->tryTake()
  -> 如果没有 ready job，按 next_release 或 idle wait 等待
  -> execute(job)
  -> publish result
```

执行成功后会更新：

- 每流每任务 attempts/success/failure。
- 最近执行耗时。
- 发布结果数量。
- scheduler 执行耗时统计。

单 worker 的好处是 NPU 访问路径更清晰，避免多个线程争抢同一 NPU 锁来制造“并行假象”。

### 7. `InferenceService`：模型加载与 RKNN 执行

`InferenceService` 管理模型生命周期和实际推理。

#### 7.1 模型槽位

当前可管理的模型槽位包括：

- COCO
- Fire
- PPE
- Spare

当前核心固定任务要求 COCO 和 PPE 可用。Fire 或 Specific 相关模型可以作为扩展，但不能影响固定任务。

#### 7.2 初始化流程

初始化会：

1. 在 `ModelRegistry` 注册模型。
2. 加载 `rknn_lite` context。
3. 复制输入/输出 tensor 属性。
4. 使用 dummy 640x640 BGR 做 warm-up。
5. 标记模型 ready。
6. 如果核心模型加载失败，回滚已加载资源。

#### 7.3 `executeJob()` 主路径

实际 worker 调用的是 `InferenceService::executeJob()`：

```text
job
  -> 检查 service 初始化状态
  -> 检查 thermal skip
  -> 根据 model_handle 找模型槽位
  -> 检查模型 generation 和策略
  -> 从 DMA fd 准备输入
      -> RGA 裁剪/缩放/旋转/格式转换
  -> 释放 job.frame.lease
  -> model->inferPrepared(output, npu_mutex)
  -> 按 task_class 过滤检测类别
  -> 返回 detections
```

注意：job 的 frame lease 在 RGA 预处理完成后即可释放，不需要一直持有到 NPU 输出后。这样可以缩短 V4L2/MPP buffer 占用时间。

### 8. `ResultStore`：结果隔离与最新结果查询

`ResultStore` 是一个固定容量结果缓存，当前容量为 64。它保存 `InferenceResultRecord`：

- `stream_id`
- `task_class`
- `model_handle`
- `model_entry`
- `model_generation`
- `frame_id`
- `capture_mono_ns`
- `completed_mono_ns`
- `detections`
- `modelId`
- `modelVersion`

#### 8.1 publish 规则

发布时会：

1. 校验完整身份。
2. 如果结果完成时间超过 job expire，拒绝发布。
3. 对同一 flow 做新旧判断。
4. 如果比已有结果旧，拒绝。
5. 如果容量满，淘汰最旧记录。

同一 flow 的定义包含：

```text
stream_id + task_class + model_handle + model_generation
```

#### 8.2 latest 规则

查询必须提供：

```text
latest(stream_id, task_class, model_handle, generation)
```

只有完全匹配的结果才会返回。这是防止串路和模型热更新旧结果污染新画面的关键。

### 9. Specific 任务占位

配置中存在六路 Specific 任务占位，默认关闭。工程含义：

- 后续可以给每一路配置不同模型。
- Specific 失败不能影响 Person/PPE。
- 过载时 Specific 应比固定任务更早降级。
- 结果也必须使用独立 task class 和 model generation 隔离。

### 10. 常见问题定位

| 现象 | 优先检查 |
|---|---|
| 某路 Person 没结果 | job 是否提交、scheduler reject、模型 ready、worker stats、ResultStore publish |
| PPE 延迟高 | PPE estimated cost、deadline、NPU worker 执行时间、模型输入预处理耗时 |
| 检测框串路 | `stream_id`、ResultStore latest 参数、model generation、配置 reuse |
| NPU 忙但结果少 | 过期任务、thermal skip、模型失败、ResultStore 拒绝旧结果 |
| Specific 影响固定任务 | scheduler priority/utilization、Specific 是否错误提升优先级 |
| 模型更新后结果异常 | generation 是否递增、旧结果是否被隔离、模型 registry handle 是否正确 |

### 11. 源码走读路线

推理模块建议按“身份 -> 任务 -> 调度 -> 执行 -> 结果”的顺序读：

1. `include/core/stream_identity.h`  
   先确认六路 `StreamId`、索引映射和名称输出。

2. `include/inference/scheduling/inference_job.h`  
   读 `InferenceJob` 和 `InferenceFrameRef`，理解一个推理任务为什么需要那么多身份字段。

3. `include/inference/scheduling/inference_scheduler.h`  
   看调度器对外接口、submit result、take result、统计字段。

4. `src/inference/scheduling/inference_scheduler.cpp`  
   重点看 submit 决策树、同 flow 替换、过期清理、EDF/DRR 选择。

5. `include/inference/scheduling/npu_inference_worker.h` 与 `.cpp`  
   看 worker 如何等待 scheduler、执行 job、记录统计和发布结果。

6. `include/inference/runtime/inference_service.h` 与 `.cpp`  
   看模型初始化、warm-up、`executeJob()`、RGA 预处理、RKNN 执行和后处理过滤。

7. `include/inference/results/result_store.h` 与 `.cpp`  
   看 publish/latest 的 key、容量、旧结果拒绝和过期拒绝。

### 12. submit 决策树

可以把 `InferenceScheduler::submit()` 理解为下面的决策树：

```text
收到 job
  -> job 是否有效？
      否：RejectInvalid
  -> 是否已经超过 expire？
      是：RejectExpired
  -> 是否比该 flow 高水位还旧？
      是：RejectStale
  -> 是否存在同 stream + task 的未执行 job？
      是：ReplaceOld
  -> 总容量是否已满？
      是：RejectCapacity
  -> projected utilization 是否超过任务类别门槛？
      是：RejectUtilization
  -> 接收 job
```

这个树体现了实时推理的基本策略：

- 旧任务不要排队等死。
- 同一路同类任务保最新。
- 先保固定任务，再考虑 Specific/Maintenance。
- 过载必须可见，不能无限堆积。

### 13. tryTake 选择逻辑

`tryTake()` 的目标是从候选任务中挑一个“现在最该进 NPU”的 job：

```text
tryTake(now)
  -> purge expired jobs
  -> collect release_time <= now 的 ready jobs
  -> 如果没有 ready，返回 NotReady 和下一个 release time
  -> 按任务层级筛选
  -> 固定任务层收集所有 Person/PPE ready jobs
  -> DRR/最久未服务看各 stream + task flow
  -> 已过 deadline 或平局时看 EDF
  -> tie-break 保持稳定
  -> 返回 selected job
```

学习时要把 EDF 和 DRR 分开理解：

- DRR 防止某一路或某一任务类因提交频率高而长期占用 NPU。
- EDF 让已经紧急的任务优先，并在公平性相同的时候给出稳定排序。

### 14. ResultStore key 示例

下面是几个不同结果，不能互相覆盖或查询混用：

| stream | task | model | generation | 是否同一 flow |
|---|---|---|---:|---|
| camera1 | Person | COCO | 3 | A |
| camera1 | PPE | PPE | 3 | B |
| camera2 | Person | COCO | 3 | C |
| camera1 | Person | COCO | 4 | D |

解释：

- A 和 B：同一路但任务不同，不能混。
- A 和 C：同任务但流不同，不能混。
- A 和 D：同流同任务但模型 generation 不同，不能混。

所以 overlay 查询必须精确到：

```text
latest(camera1, Person, coco_handle, generation=3)
```

### 15. 模型策略与类别过滤

Person/COCO 和 PPE 的关系容易误解：

- COCO 模型可以输出多类目标，但固定任务里通常只使用 person 相关类别。
- PPE 模型输出安全装备相关类别。
- 两者是不同模型、不同任务类别。
- 即使来自同一帧，也应作为两个 job 进入 scheduler。

`executeJob()` 后处理完成后，会按 `task_class` 和模型策略过滤类别，避免 PPE 结果出现在 Person 槽，或 COCO 非 person 类别污染 person 统计。

### 16. 推理时间字段

每个 job 有多个时间字段：

| 字段 | 含义 | 决策作用 |
|---|---|---|
| `capture_mono_ns` | 帧采集/输入时间 | 结果年龄、延迟统计 |
| `release_mono_ns` | 最早可执行时间 | 支持限频或未来任务 |
| `deadline_mono_ns` | 希望完成前的时间 | EDF 排序 |
| `expire_mono_ns` | 过期后无价值 | submit/tryTake/publish 拒绝 |
| `completed_mono_ns` | 推理完成时间 | ResultStore publish 和监控 |

如果这些字段混用，可能出现“旧帧被当新帧”“过期结果还叠加”“延迟统计虚低”等问题。

### 17. RKNN 执行路径细节

当前主路径可拆成：

```text
原始 DMA-BUF
  -> RGA preprocess
      -> 裁剪/缩放
      -> rotation
      -> NV12/NV21/NV16 到模型输入格式
  -> RKNN input tensor
  -> rknn_run
  -> output tensors
  -> 后处理 decode boxes/classes/scores
  -> NMS
  -> task_class filter
```

重要原则：

- 不要在逐帧路径大量 new 大 vector 或 Mat。
- 模型输入尺寸和量化精度不能为了速度悄悄降低。
- COCO/PPE 不能混入同一 batch。
- 输出 tensor 最好预分配，避免内存抖动。

### 18. 手工排障实验

1. 六路差异画面实验  
   六路放不同物体或遮挡，确认每路 Person/PPE 计数独立变化。

2. NPU 过载实验  
   降低 `inference_interval_ms`，观察 scheduler reject、expired、replacement 是否增长，视频 FPS 是否保持。

3. generation 隔离实验  
   模拟模型 generation 改变，确认旧 generation 结果不会被 latest 返回。

4. Specific 降级实验  
   打开某路 Specific 占位后模拟过载，确认 Person/PPE completion 不下降。

5. thermal skip 实验  
   在测试环境模拟温度告警，确认推理跳过有统计和日志，不伪装成功。

### 19. 模块验收检查表

- 六路 Person/PPE job 都能提交。
- Scheduler 容量固定，过载可统计。
- 同 flow 旧 job 会被新 job 替换。
- 过期 job 不进入 NPU。
- 单 NPU worker 执行路径清晰。
- `InferenceService` 加载 COCO/PPE 并 warm-up。
- `ResultStore` publish/latest 使用完整 key。
- 结果不会跨路、跨任务、跨 generation。
- Specific 失败或过载不影响固定任务。
- 推理链任何失败都有统计，不静默降质。

## 第二部分：笔试与面试题

### 笔试题

1. `InferenceJob` 为什么必须携带 `stream_id`、`task_class` 和 `model_generation`？  
   参考要点：保证结果可追踪、跨路隔离、跨模型版本隔离。

2. 调度器为什么不使用普通 FIFO？  
   参考要点：FIFO 会积压旧帧、无法保证固定任务优先级和六路公平性。

3. 同一路同一任务新 job 替换旧 job 的意义是什么？  
   参考要点：实时系统中旧帧价值低；替换可以控制延迟和容量。

4. EDF 和 DRR 分别解决什么问题？  
   参考要点：DRR 关注固定任务公平，避免饿死；EDF 关注已过截止期的紧急任务和平局排序。

5. 为什么过期 job 不能进入 NPU？  
   参考要点：消耗 NPU 却产生无实时价值结果，还会拖慢后续新任务。

6. 单 NPU worker 相比多个 worker 抢锁有什么优势？  
   参考要点：执行顺序清晰、调度可控、避免锁竞争和伪并行。

7. `ResultStore` 的 latest 查询为什么不能只按 `stream_id` 查？  
   参考要点：同一路有 Person/PPE/Specific，不同模型和 generation，必须精确匹配。

8. 模型 warm-up 的目的是什么？  
   参考要点：提前初始化 runtime/context/tensor，暴露加载问题，降低首帧异常。

9. `job.frame.lease` 为什么可以在 RGA 预处理完成后释放？  
   参考要点：后续 NPU 使用的是预处理后的输入 tensor，不再读取原始 DMA-BUF。

10. Specific 任务默认关闭的工程原因是什么？  
    参考要点：保留扩展能力，但生产先保证 Person/PPE 固定任务稳定。

### 相关八股题

1. 线程池和单 worker 模型各有什么优缺点？  
   参考要点：线程池并发高但同步复杂；单 worker 顺序清晰，适合单 NPU 资源。

2. EDF 调度算法的核心思想是什么？  
   参考要点：优先执行 deadline 最早的任务，适合有明确截止时间的实时任务。

3. DRR 调度算法解决什么问题？  
   参考要点：用 deficit/quantum 近似公平服务不同 flow，避免某一路长期饿死。

4. 优先级反转是什么？怎么缓解？  
   参考要点：高优先级等待低优先级持有的资源；可用优先级继承、缩短锁区、拆分资源。

5. `std::mutex`、`std::shared_mutex`、`std::atomic` 的典型使用场景是什么？  
   参考要点：互斥写复合状态；读多写少用 shared_mutex；简单计数/标志用 atomic。

6. 什么是 ABA 问题？在哪些无锁结构中需要注意？  
   参考要点：值从 A 变 B 又回 A，CAS 误判未变；栈、队列、对象池中常见。

7. 模型热更新为什么要使用 generation/version？  
   参考要点：区分新旧上下文和结果，避免旧任务发布到新模型语义下。

8. Batch 推理为什么需要保存 batch_index 到原始样本的映射？  
   参考要点：后处理要把每个输出准确还原到 stream/frame/model，防止结果串样本。

9. deadline、timeout、expiry 的区别是什么？  
   参考要点：deadline 是期望完成时刻；timeout 是等待上限；expiry 是结果已无业务价值的时刻。

10. CPU 预处理和 NPU 推理之间为什么要关注内存布局和 cache 同步？  
    参考要点：stride、format、cache coherency 错误会导致输入错误或性能下降。

### 面试题

1. 如果 camera4 PPE 长时间没有结果，你会怎么查？  
   参考要点：pipeline 是否提交 PPE job、scheduler reject 原因、worker 是否执行、模型策略、ResultStore publish 和 latest 查询。

2. 如何证明六路都独立跑了 Person 和 PPE？  
   参考要点：检查每路 job 提交统计、worker per-stream/task completions、ResultStore records、不同输入验证。

3. 如果 NPU 利用率很高但画面检测框不更新，可能有哪些原因？  
   参考要点：任务过期、ResultStore 拒绝旧结果、模型 generation 不匹配、thermal skip、worker 执行失败。

4. 如何设计调度器单元测试？  
   参考要点：容量满、同 flow 替换、过期清理、固定任务优先、Specific 降级、DRR 公平。

5. 如果新增 batch 实验，你会在哪些边界上保持隔离？  
   参考要点：COCO/PPE 不同 batch；保存 batch_index 到 stream/frame 映射；逐样本后处理；默认 batch=1。

6. 如何处理模型热更新期间的新旧结果？  
   参考要点：新 context warm-up、generation 递增、ResultStore latest 带 generation、旧结果不污染新模型。

7. 如果推理预处理耗时很高，你会如何优化而不降低精度？  
   参考要点：RGA DMA 路径、预分配 tensor、减少格式转换、检查 stride/rotation，不能降低输入尺寸或量化精度。

8. 如何避免 Specific 任务把 Person/PPE 挤掉？  
   参考要点：优先级、利用率门限、degradeSpecificTasks、独立统计和告警。

9. 你如何判断“结果复用窗口 700ms”是否合适？  
   参考要点：结合画面 FPS、推理 interval、NPU p95/p99、业务容忍度，实机记录检测滞后。

10. 如果 ResultStore 容量满了，为什么淘汰最旧记录合理？  
    参考要点：实时系统关注最新结果；旧记录不应占用固定缓存；容量上界明确。
