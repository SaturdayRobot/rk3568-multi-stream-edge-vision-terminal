# V4L2/IMX415 管线学习文档

> 模块范围：本地 IMX415 摄像头采集链路。  
> 主要源码：`include/video/input/v4l2_camera_pipeline.h`、`src/video/input/v4l2_camera_pipeline.cpp`。  
> 主要配置：`config/sensors.ini` 中 `video_source_imx415`。

## 第一部分：实现与数据流

### 1. 模块定位

V4L2/IMX415 管线负责接入板端本地摄像头 `/dev/video0`。它与 RTSP 管线最终都输出 `FrameHub::DmaFrame`，但输入方式完全不同：

- RTSP 管线从网络收 packet，再经过 MPP 解码得到 DMA-BUF。
- V4L2 管线直接从摄像头驱动取 buffer，并通过 `VIDIOC_EXPBUF` 导出 DMA-BUF。

本模块的核心目标是保持本地摄像头低延迟、零拷贝或少拷贝进入后续 RGA/编码/推理链路。

### 2. 配置入口

`config/sensors.ini` 中 IMX415 配置类似：

```ini
[video_source_imx415]
id=6
enabled=true
type=v4l2
device=/dev/video0
width=1920
height=1080
fps=30
pixel_format=NV12
color_space=bt601_full
rotation=270
inference_interval_ms=150
```

关键点：

- `id=6` 对应 `StreamId::Imx415`。
- `device` 指定 V4L2 节点。
- `pixel_format=NV12` 是当前直接 DMA 链路的主路径。
- `rotation=270` 表示本地相机画面在合成/推理前需要按逻辑方向处理。
- `inference_interval_ms` 控制本路推理采样频率。

### 3. 总体数据流

```text
IMX415 Sensor
  -> V4L2 driver /dev/video0
  -> open(O_NONBLOCK)
  -> VIDIOC_QUERYCAP
  -> VIDIOC_S_FMT / VIDIOC_G_FMT
  -> VIDIOC_REQBUFS(MMAP)
  -> mmap + VIDIOC_EXPBUF
  -> captureLoop: poll + VIDIOC_DQBUF
  -> latest buffer mailbox
  -> processingLoop
  -> V4l2BufferLease
  -> FrameHub::DmaFrame
      -> FrameHub::updateDma
      -> MosaicStreamPipeline
  -> InferenceJob(Person/PPE)
      -> InferenceScheduler
  -> lease 析构
  -> VIDIOC_QBUF 归还驱动
```

### 4. 设备打开与能力检查

`openDevice()` 会按严格流程初始化摄像头：

1. `open(device, O_RDWR | O_NONBLOCK | O_CLOEXEC)`。
2. `VIDIOC_QUERYCAP` 查询能力。
3. 检查是否支持 capture 和 streaming。
4. 根据配置把字符串像素格式映射为 V4L2 FourCC。
5. `VIDIOC_S_FMT` 设置期望分辨率与格式。
6. `VIDIOC_G_FMT` 读取驱动实际协商结果。
7. `VIDIOC_S_PARM` 请求 FPS。
8. `VIDIOC_G_PARM` 记录实际 FPS。

这一步不能只相信配置，因为摄像头驱动可能会调整分辨率、stride、sizeimage 或 FPS。

### 5. 像素格式策略

当前直接 DMA 主路径只接受单平面 NV12/NV21：

- NV12/NV21 可以直接作为 DMA-BUF 进入 RGA、编码和推理预处理链路。
- packed YUV422 在当前实现中会被拒绝，不会悄悄走临时转换。
- multi-plane 与 single-plane 会先根据设备能力判断，但当前直接路径偏向单平面 DMA buffer。

这样做的好处是：

- 格式边界清晰。
- 后续模块可以依赖稳定的 plane/stride/size 语义。
- 避免在实时路径引入不可控软件转换和大内存分配。

### 6. V4L2 buffer 与 DMA-BUF 导出

初始化阶段会申请一组 MMAP buffer：

```text
VIDIOC_REQBUFS
  -> VIDIOC_QUERYBUF
  -> mmap
  -> VIDIOC_EXPBUF
  -> VIDIOC_QBUF
  -> VIDIOC_STREAMON
```

当前实现使用 12 个 V4L2 buffer。注释中提到，8 个 buffer 在 lease 持有时间较长时可能导致 30fps 降到约 25fps，因此增加到 12 个缓冲以提高驱动侧周转余量。

每个 buffer 记录：

- V4L2 index。
- mmap 地址和长度。
- DMA-BUF fd。
- bytesused、timestamp 等运行时字段。

### 7. buffer lease：生命周期控制核心

V4L2 buffer 的归还方式和普通内存不同。驱动通过 `VIDIOC_DQBUF` 把 buffer 交给用户态，用户态处理完后必须用 `VIDIOC_QBUF` 归还。

但本项目中一个 buffer 可能被多个下游同时使用：

- FrameHub/mosaic 合成。
- RGA。
- 推理预处理。
- 可能的统计或调试逻辑。

因此代码使用 `V4l2BufferLease`：

```text
processingLoop 拿到 buffer index
  -> 创建 shared_ptr<V4l2BufferLease>
  -> DmaFrame.lease = lease
  -> InferenceFrameRef.lease = lease
  -> 下游使用期间引用计数增加
  -> 最后一个引用释放
  -> lease 析构
  -> VIDIOC_QBUF 归还 buffer
```

这避免了两类严重问题：

- 过早 QBUF：驱动重写 buffer，而 RGA/推理仍在读。
- 忘记 QBUF：buffer 被耗尽，摄像头采集停顿。

### 8. capture thread：只保留最新帧

`captureLoop` 负责从 V4L2 驱动取帧：

1. `poll()` 等待设备可读。
2. `VIDIOC_DQBUF` 取出最新 buffer。
3. 如果上一个 latest buffer 还没有被 processingLoop 消费，则直接归还旧 buffer 并计入 dropped。
4. 把当前 buffer index、bytesused、timestamp 写入 latest mailbox。
5. 通知 processing thread。

这里没有无界队列。IMX415 是实时摄像头，旧帧积压会直接变成端到端延迟，因此策略是“保最新，丢过期”。

### 9. processing thread：分发到视频链和推理链

`processingLoop` 从 latest mailbox 取 buffer，创建 lease，然后做两件事。

#### 9.1 输出到 FrameHub

构造 `FrameHub::DmaFrame`：

- `fd`：由 `VIDIOC_EXPBUF` 导出的 DMA-BUF。
- `width`、`height`、`stride`、`buffer_size`：来自 V4L2 协商结果。
- `format`：NV12 或 NV21。
- `color_space`：来自配置，例如 `bt601_full`。
- `rotation=270`：用于合成和推理预处理。
- `lease`：V4L2 buffer 生命周期对象。

随后调用 frame callback，通常接入 `FrameHub::updateDma(StreamId::Imx415, frame)`。

#### 9.2 提交推理任务

按 `inference_interval_ms` 周期提交 Person 和 PPE 两个任务：

```text
InferenceJob(Person)
InferenceJob(PPE)
```

两类任务都携带 `StreamId::Imx415`，因此结果在 `ResultStore` 中与 RTSP camera1-5 完全隔离。

### 10. 时间戳与延迟统计

V4L2 buffer 通常带有驱动 timestamp。代码会优先使用 V4L2 的 monotonic timestamp；如果不可用，再使用当前单调时钟。

关键时间：

- buffer timestamp：摄像头/驱动采集时间。
- processing ready time：用户态拿到并处理的时间。
- FrameHub T0/T1/T2/T3/T4：后续用于端到端延迟统计。

对本地摄像头来说，时间戳质量比 RTSP 更可控，因为没有网络传输和解复用 jitter。

### 11. 与 RTSP 管线的差异

| 对比项 | RTSP 管线 | V4L2/IMX415 管线 |
|---|---|---|
| 输入来源 | 网络 RTSP | 本地 `/dev/video0` |
| 解码 | FFmpeg + MPP | 摄像头直接输出 NV12/NV21 |
| buffer 来源 | MPP decoder output | V4L2 MMAP buffer |
| DMA-BUF 生命周期 | MPP frame hold | V4L2 buffer lease |
| 常见风险 | 网络抖动、重连、码流格式 | buffer 归还、格式协商、驱动 FPS |
| 丢帧策略 | ready queue 保最新 | latest mailbox 保最新 |

### 12. 常见问题定位

| 现象 | 优先检查 |
|---|---|
| `/dev/video0` 打不开 | 设备节点、权限、驱动是否加载、是否被其他进程占用 |
| `VIDIOC_S_FMT` 后格式不对 | 驱动支持格式、配置 pixel_format、实际 `G_FMT` 日志 |
| 采集 FPS 不足 | buffer 数量、是否及时 QBUF、下游 lease 持有时间、CPU/RGA/NPU 负载 |
| 画面方向不对 | `rotation=270`、mosaic 逻辑宽高、推理预处理 rotation |
| buffer 耗尽 | lease 泄漏、下游引用未释放、异常路径未归还 |
| 检测结果不更新 | scheduler reject、模型 ready、推理 interval、ResultStore key |

### 13. 源码走读路线

推荐按下面路径读：

1. `include/video/input/v4l2_camera_pipeline.h`  
   看配置结构、统计结构、启动/停止接口、回调类型和类成员。

2. `src/video/input/v4l2_camera_pipeline.cpp` 的初始化部分  
   重点看 `openDevice()`：设备打开、能力检查、格式设置、FPS 设置、buffer 申请、DMA-BUF 导出。

3. capture loop  
   找 `poll()`、`VIDIOC_DQBUF`、latest mailbox 更新、旧 buffer 归还和 dropped 统计。

4. processing loop  
   看如何拿 latest index、创建 `V4l2BufferLease`、构造 `FrameHub::DmaFrame`、提交 Person/PPE job。

5. lease 析构路径  
   这是本模块最重要的资源释放路径，必须确认最后一个引用释放后会走 `VIDIOC_QBUF`。

6. 与 `FrameHub`、`InferenceJob` 对照  
   确认 `fd`、stride、format、rotation、color space 和 `StreamId::Imx415` 是否传递完整。

### 14. V4L2 ioctl 走读详解

| ioctl | 作用 | 出错影响 | 学习重点 |
|---|---|---|---|
| `VIDIOC_QUERYCAP` | 查询设备能力 | 不支持 capture/streaming 则不能启动 | 不要假设所有 `/dev/video*` 都可用 |
| `VIDIOC_S_FMT` | 设置目标格式 | 驱动可能拒绝或调整 | 只能作为请求，不是最终事实 |
| `VIDIOC_G_FMT` | 获取实际格式 | 不读会误判 stride/size | 后续 DMA 几何必须以实际值为准 |
| `VIDIOC_S_PARM` | 请求 FPS | 驱动可能无法满足 | 需要日志记录请求值 |
| `VIDIOC_G_PARM` | 获取实际 FPS | 不读会误报采集能力 | 验收应看实际协商结果 |
| `VIDIOC_REQBUFS` | 申请 buffer | 失败则无法 streaming | buffer 数量影响吞吐和延迟 |
| `VIDIOC_QUERYBUF` | 查询 mmap 信息 | mmap 需要 offset/length | 每个 index 都要记录 |
| `VIDIOC_EXPBUF` | 导出 DMA-BUF fd | 不能进入 DMA 主链 | 失败不应静默软件降级 |
| `VIDIOC_QBUF` | 把 buffer 交给驱动 | 不归还会耗尽 buffer | 与 lease 析构强相关 |
| `VIDIOC_DQBUF` | 取出已采集帧 | 失败需处理 EAGAIN/错误 | capture loop 核心 |
| `VIDIOC_STREAMON` | 开始采集 | 失败则无帧 | 所有 buffer 入队后再开 |
| `VIDIOC_STREAMOFF` | 停止采集 | 退出时必须清理 | 防止设备状态残留 |

### 15. latest mailbox 的细节

V4L2 capture thread 不把每帧都排队，而是维护一个 latest 槽：

```text
capture thread:
  DQBUF new_index
  if old_latest_not_consumed:
      QBUF old_index
      dropped++
  latest = new_index
  notify processing thread

processing thread:
  wait latest
  take latest index
  latest = empty
  create lease
  send downstream
```

这相当于“单槽有界队列”。好处是没有历史帧积压，坏处是过载时会丢帧。对实时监控来说，这是可接受且可观测的策略。

### 16. V4L2 buffer lease 的异常路径

学习时要重点问：任何异常路径会不会漏 QBUF？

常见路径：

- 构造 `DmaFrame` 失败。
- FrameHub 回调失败。
- 推理 job 构造失败。
- scheduler 拒绝 job。
- stop 正在发生。
- downstream 抛弃帧。

正确思路是：只要 lease 对象创建成功，buffer 归还就交给 lease 析构；中间不要散落多个手工 QBUF，否则容易重复归还或漏归还。

### 17. 色彩、stride 与 rotation

IMX415 配置里有三个容易被忽略的字段：

- `pixel_format=NV12`：决定 Y/UV 平面布局。
- `color_space=bt601_full`：影响颜色转换，否则可能偏灰、偏蓝或对比异常。
- `rotation=270`：影响逻辑宽高、tile 映射和推理坐标映射。

stride 也不能简单等于 width。RGA、MPP 和推理预处理都应使用驱动协商的 stride。如果把 stride 当 width，轻则画面错位，重则越界读写。

### 18. 手工排障实验

1. 格式协商实验  
   修改配置请求不支持格式，观察程序是否启动失败并给出清晰日志。

2. buffer lease 压测  
   人为增加下游处理耗时，观察 in-use buffer 是否升高、FPS 是否下降、是否仍能恢复。

3. rotation 验证  
   放置方向明确的测试图或标志物，确认马赛克显示和检测框坐标一致。

4. QBUF 配对观察  
   增加统计或日志，确认 DQBUF 和最终 QBUF 数量长期接近。

5. stale 验证  
   拔掉或禁用 `/dev/video0` 输入，确认 IMX415 tile stale，但五路 RTSP 继续输出。

### 19. 模块验收检查表

- 能读取 `/dev/video0` 并打印实际格式和 FPS。
- 不支持格式时清晰失败，不静默降低质量。
- 所有 buffer 都能成功 mmap 和 EXPBUF。
- DQBUF/QBUF 长期配对，无 buffer 泄漏。
- latest mailbox 无无界增长。
- IMX415 输出到 FrameHub 的 source 和 `StreamId` 正确。
- Person/PPE job 都携带 `StreamId::Imx415`。
- rotation、color space、stride 在合成和推理中一致传递。
- stop 后 STREAMOFF、munmap、close 路径完整。

## 第二部分：笔试与面试题

### 笔试题

1. V4L2/IMX415 管线从 sensor 到 FrameHub 的主要 ioctl 调用顺序是什么？  
   参考要点：QUERYCAP、S_FMT/G_FMT、S_PARM/G_PARM、REQBUFS、QUERYBUF、mmap、EXPBUF、QBUF、STREAMON、DQBUF。

2. 为什么当前实现倾向只接受 NV12/NV21？  
   参考要点：DMA 直通链路稳定；RGA/编码/推理预处理易接入；避免实时路径软件转换。

3. `VIDIOC_EXPBUF` 的作用是什么？  
   参考要点：把 V4L2 buffer 导出成 DMA-BUF fd，供 RGA、MPP 编码和推理预处理跨模块使用。

4. 为什么 V4L2 buffer 不能在 DQBUF 后立刻 QBUF？  
   参考要点：下游可能仍在读 DMA-BUF；过早归还会被驱动复用覆盖。

5. `V4l2BufferLease` 如何解决 buffer 生命周期问题？  
   参考要点：使用 shared_ptr 持有；最后一个引用析构时 QBUF；保证使用完成后归还。

6. latest mailbox 相比普通队列有什么优势？  
   参考要点：不积压旧帧；端到端延迟稳定；过载时丢弃过期帧。

7. IMX415 的 `rotation=270` 应该在哪些环节被考虑？  
   参考要点：FrameHub 逻辑尺寸、mosaic tile 映射、RGA 旋转、推理预处理。

8. 为什么初始化后要读取 `VIDIOC_G_FMT` 而不是只相信配置？  
   参考要点：驱动可能调整格式、stride、sizeimage 或分辨率。

9. buffer 数量过少会导致什么问题？  
   参考要点：下游 lease 持有时驱动无空闲 buffer，采集 FPS 下降或停顿。

10. V4L2 时间戳在延迟统计中有什么价值？  
    参考要点：接近本地采集时刻，比用户态处理时间更适合做端到端延迟起点。

### 相关八股题

1. V4L2 常见的采集 ioctl 流程是什么？  
   参考要点：QUERYCAP、S_FMT/G_FMT、REQBUFS、QUERYBUF、mmap、QBUF、STREAMON、DQBUF。

2. MMAP、USERPTR、DMABUF 三种 V4L2 buffer 模式有什么区别？  
   参考要点：MMAP 由驱动分配并映射；USERPTR 用用户内存；DMABUF 便于跨设备共享。

3. `VIDIOC_DQBUF` 和 `VIDIOC_QBUF` 分别做什么？  
   参考要点：DQBUF 取出已填充 buffer；QBUF 把 buffer 归还驱动继续采集。

4. stride、width、height、sizeimage 为什么不能混用？  
   参考要点：stride 包含硬件对齐；sizeimage 是实际 buffer 容量；图像有效尺寸不等于内存布局。

5. NV12 和 RGB 在内存布局上有什么区别？  
   参考要点：NV12 是 Y 平面加 UV 交错半分辨率平面；RGB 是每像素连续颜色分量。

6. 为什么 YUV 420 裁剪和缩放常要求偶数对齐？  
   参考要点：UV 以 2x2 采样共享，奇数坐标会造成色度错位。

7. 单调时间戳和硬件时间戳在采集系统里各有什么价值？  
   参考要点：硬件时间更贴近曝光/采集；单调时间适合跨线程耗时和同步。

8. 相机实际帧率为什么可能和配置帧率不同？  
   参考要点：驱动协商、曝光时间、总线带宽、buffer 周转、下游归还速度都会影响。

9. 什么情况下会出现 V4L2 buffer starvation？  
   参考要点：下游长期持有 buffer、QBUF 不及时、buffer 数太少或处理线程阻塞。

10. poll/select/阻塞 DQBUF 在采集循环中各解决什么问题？  
    参考要点：等待设备可读、避免忙等、支持超时和退出控制。

### 面试题

1. 如果 IMX415 画面 FPS 从 30 降到 25，你会如何排查？  
   参考要点：实际 G_PARM、DQBUF 间隔、buffer 数量、QBUF 是否及时、lease 持有时间、RGA/编码/NPU 负载。

2. 如果驱动只输出 YUYV，你会如何设计改造？  
   参考要点：评估 RGA 转换路径、明确额外延迟和内存、配置显式开启、增加指标和回滚，不默认悄悄降质。

3. 如何验证 V4L2 buffer 没有泄漏？  
   参考要点：统计 DQBUF/QBUF 配对、lease 引用释放、长时间 buffer in-use 数量、异常路径归还。

4. V4L2 管线为什么可以比 RTSP 管线更低延迟？  
   参考要点：没有网络、解复用和码流解码 jitter；直接拿本地 DMA buffer。

5. 如果画面方向正确但检测框方向错误，可能是什么原因？  
   参考要点：合成链处理了 rotation，但推理预处理或 detection 坐标映射没有一致处理。

6. 如何在不影响视频主链的情况下调整 IMX415 推理频率？  
   参考要点：只调整 `inference_interval_ms` 或 scheduler 策略；视频帧仍每帧进入 FrameHub。

7. 为什么不能用无界队列保存所有 V4L2 帧？  
   参考要点：实时性下降、内存无界增长、旧帧无业务价值、延迟不可控。

8. 如果 `VIDIOC_EXPBUF` 失败，你会怎么处理？  
   参考要点：当前直接 DMA 链路应启动失败并清晰报错；不要无提示切到高成本软件路径。

9. V4L2 管线和 RTSP 管线如何在后续模块中统一？  
   参考要点：都输出 `FrameHub::DmaFrame` 和 `InferenceJob`，用 `StreamId` 区分来源。

10. 你会给本模块设计哪些单元或集成测试？  
    参考要点：mock ioctl、格式协商、buffer lease 析构 QBUF、latest 替换丢弃、stop 唤醒、推理任务身份。
