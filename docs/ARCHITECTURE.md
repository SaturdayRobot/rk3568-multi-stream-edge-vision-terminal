# 系统架构详解

本文档详细说明 RK3568 六路视频 AI 巡检终端的架构设计、端到端数据流、各组件实现逻辑和设计决策。是本项目最重要的学习文档。

## 1. 系统概览

### 1.1 项目背景与目标

本项目是一个运行在 Rockchip RK3568 边缘设备上的六路视频 AI 巡检终端，主要解决以下问题：

| 问题 | 解决方案 |
|------|----------|
| 六路视频同步采集 | FrameHub 统一同步，25ms 时间窗匹配 |
| 低延迟端到端传输 | DMA-BUF 零拷贝，T0~T4 五点打点追踪 |
| NPU 并行推理 | EDF+DRR 调度，中央调度器统一分配 |
| 画面合成 | RGA 硬件批量合成，2×3 马赛克布局 |
| 事件录像 | 预录/后录环形缓冲，自动容量管理 |
| 远程运维 | MQTT 命令通道，配置/模型 OTA |

### 1.2 硬件平台

```
┌─────────────────────────────────────────────────────────────────┐
│                         RK3568 SoC                              │
├─────────────────────────────────────────────────────────────────┤
│                                                                 │
│   ┌─────────────┐    ┌─────────────┐    ┌─────────────┐        │
│   │  4×A55     │    │    NPU     │    │    RGA      │        │
│   │  Cortex    │    │   1.0 TOPS  │    │  (2D加速)   │        │
│   └─────────────┘    └─────────────┘    └─────────────┘        │
│                                                                 │
│   ┌─────────────┐    ┌─────────────┐    ┌─────────────┐        │
│   │    VPU     │    │   ISP      │    │   Video    │        │
│   │  (H.264)   │    │  (3A处理)   │    │   DRM      │        │
│   └─────────────┘    └─────────────┘    └─────────────┘        │
│                                                                 │
└─────────────────────────────────────────────────────────────────┘
```

- **CPU**: 4× Cortex-A55 @ 1.8GHz
- **NPU**: 1.0 TOPS，支持 INT8/FP16 推理
- **RGA**: 硬件 2D 图像处理（缩放、旋转、格式转换）
- **VPU**: 硬件 H.264/H.265 编解码
- **ISP**: 硬件图像信号处理，支持 3A（自动曝光、自动白平衡、自动对焦）

### 1.3 软件栈

```
┌─────────────────────────────────────────────────────────────────┐
│                        应用层 (C++)                              │
│  ┌──────────────┐ ┌──────────────┐ ┌──────────────┐           │
│  │ StreamLoader │ │  FrameHub    │ │MosaicPipeline│           │
│  └──────────────┘ └──────────────┘ └──────────────┘           │
├─────────────────────────────────────────────────────────────────┤
│                     硬件抽象层                                   │
│  ┌────────┐ ┌────────┐ ┌────────┐ ┌────────┐ ┌────────┐       │
│  │ RKNN   │ │  MPP   │ │  RGA   │ │  V4L2  │ │ Mosquitto│     │
│  │ Runtime│ │(编解码)│ │(2D加速)│ │(摄像头)│ │ (MQTT) │       │
│  └────────┘ └────────┘ └────────┘ └────────┘ └────────┘       │
├─────────────────────────────────────────────────────────────────┤
│                      Linux 5.10 Kernel                          │
│  ┌─────────────┐ ┌─────────────┐ ┌─────────────┐              │
│  │ DMA-BUF     │ │ V4L2        │ │  Rockchip   │              │
│  │ (内存共享)   │ │ (视频驱动)   │ │  RGA 驱动   │              │
│  └─────────────┘ └─────────────┘ └─────────────┘              │
├─────────────────────────────────────────────────────────────────┤
│                     Debian 11 (aarch64)                         │
└─────────────────────────────────────────────────────────────────┘
```

## 2. 端到端数据流详解

### 2.1 数据流全景图

```
┌─────────────────────────────────────────────────────────────────────────────────────┐
│                               端到端数据流                                            │
│  ════════════════════════════════════════════════════════════════════════════════  │
│                                                                                      │
│   Windows 相机              RK3568 板端                          WSL/用户             │
│  ══════════                ════════════                         ══════════           │
│        │                       │                                   │                   │
│        ▼                       │                                   │                   │
│  ┌─────────┐                   │                                   │                   │
│  │ Camera  │  USB/CSI         │                                   │                   │
│  │ (CMOS)  │ ────────────────►│                                   │                   │
│  └─────────┘                   │                                   │                   │
│        │                       │                                   │                   │
│        ▼                       │                                   │                   │
│  ┌─────────┐                   │                                   │                   │
│  │ ISP/3A  │  自动曝光         │                                   │                   │
│  │ 采集    │ ────────────────►│                                   │                   │
│  └─────────┘                   │                                   │                   │
│        │                       │                                   │                   │
│        ▼                       │                                   │                   │
│  ┌─────────┐                   │                                   │                   │
│  │ H.264   │  FFmpeg          │                                   │                   │
│  │ 编码    │ ────────────────►│                                   │                   │
│  └─────────┘                   │                                   │                   │
│        │                       │                                   │                   │
│        ▼                       ▼                                   │                   │
│  ┌─────────────────────────────────────────────────────────────────┐                 │
│  │                     RTSP 流传输 (TCP)                          │                 │
│  └─────────────────────────────────────────────────────────────────┘                 │
│        │                       │                                   │                   │
│        │                       ▼                                   │                   │
│        │                 ┌─────────────┐                             │                   │
│        │                 │ RTSP 拉流  │                             │                   │
│        │                 │ (FFmpeg)   │                             │                   │
│        │                 └─────────────┘                             │                   │
│        │                       │                                   │                   │
│        │                       ▼                                   │                   │
│        │                 ┌─────────────┐                             │                   │
│        │                 │ H.264 硬解  │                             │                   │
│        │                 │ (MPP)       │                             │                   │
│        │                 └─────────────┘                             │                   │
│        │                       │                                   │                   │
│        │                       ▼                                   │                   │
│        │                 ┌─────────────┐                             │                   │
│        │                 │ RGA 预处理  │  NV12→RGB, 缩放             │                   │
│        │                 │ (可选)      │                             │                   │
│        │                 └─────────────┘                             │                   │
│        │                       │                                   │                   │
│        │                       ▼                                   │                   │
│        │                 ┌─────────────┐                             │                   │
│        │                 │ NPU 推理    │  YOLOv8, 检测框输出         │                   │
│        │                 │ (RKNN)     │                             │                   │
│        │                 └─────────────┘                             │                   │
│        │                       │                                   │                   │
│        │                       ▼                                   │                   │
│        │                 ┌─────────────┐                             │                   │
│        │                 │ FrameHub    │  帧同步中枢                 │                   │
│        │                 │ 同步        │                             │                   │
│        │                 └─────────────┘                             │                   │
│        │                       │                                   │                   │
│        │                       ▼                                   │                   │
│        │                 ┌─────────────┐                             │                   │
│        │                 │ RGA 合成    │  2×3 马赛克布局              │                   │
│        │                 │ + OSD       │                             │                   │
│        │                 └─────────────┘                             │                   │
│        │                       │                                   │                   │
│        │                       ▼                                   │                   │
│        │                 ┌─────────────┐                             │                   │
│        │                 │ H.264 硬编码│                             │                   │
│        │                 │ (MPP)      │                             │                   │
│        │                 └─────────────┘                             │                   │
│        │                       │                                   │                   │
│        │                       ├───────────────────────────────────┤                   │
│        │                       │                                   │                   │
│        │                       ▼                                   ▼                   │
│        │                 ┌─────────────┐                   ┌─────────────┐              │
│        │                 │ RTSP 推流   │                   │ 录像存储    │              │
│        │                 └─────────────┘                   └─────────────┘              │
│        │                       │                                   │                   │
│        └───────────────────────┼───────────────────────────────────┘                   │
│                                │                                                   │
│                                ▼                                                   │
│                    ┌─────────────────────┐                                         │
│                    │  MediaMTX           │                                         │
│                    │  (RTSP/WebRTC)     │                                         │
│                    └─────────────────────┘                                         │
│                                │                                                   │
└────────────────────────────────┼────────────────────────────────────────────────────┘
                                 │
                                 ▼
                    ┌─────────────────────┐
                    │  用户浏览器/播放器    │
                    └─────────────────────┘
```

### 2.2 数据类型转换过程

视频数据在管线中经历多次格式转换，理解这些转换对于优化性能至关重要：

```
┌─────────────────────────────────────────────────────────────────────────────────────┐
│                           格式转换链路                                              │
├─────────────────────────────────────────────────────────────────────────────────────┤
│                                                                                      │
│  【Windows 端】                                                                      │
│                                                                                      │
│  Camera Raw ( Bayer RGGB )                                                           │
│       │                                                                              │
│       ▼ [ISP 硬件]                                                                   │
│  NV12/YUV420 ( 1280×720, 30fps )                                                    │
│       │                                                                              │
│       ▼ [FFmpeg libx264]                                                            │
│  H.264 Baseline/Main/High Profile                                                   │
│       │                                                                              │
│       ▼ [RTSP over TCP]                                                             │
│                                                                                      │
│  【RK3568 板端】                                                                     │
│                                                                                      │
│  H.264 NAL Unit                                                                      │
│       │                                                                              │
│       ▼ [MPP 硬件解码]                                                               │
│  NV12 ( 1280×720 )                     ← DMA-BUF 零拷贝                            │
│       │                                                                              │
│       ├──────────────────┬──────────────────────────────────┐                       │
│       │                 │                                  │                       │
│       ▼                 ▼                                  ▼                       │
│  ┌─────────┐      ┌─────────────┐                     ┌─────────────┐                 │
│  │ RGA     │      │ RKNN       │                     │ RGA         │                 │
│  │ NV12→RGB│      │ 输入: NV12 │                     │ 缩放到      │                 │
│  │ 缩放    │      │ (可直接推理)│                     │ 输出尺寸    │                 │
│  └────┬────┘      └──────┬──────┘                     └──────┬──────┘                 │
│       │                 │                                  │                       │
│       ▼                 ▼                                  ▼                       │
│  RGB (W×H)         detect_result_t                      画布区域                    │
│       │                 │                                  │                       │
│       ▼                 ▼                                  ▼                       │
│  ┌─────────────────────────────────────────────────────────────────────┐           │
│  │                         OSD 叠加                                     │           │
│  │   - 检测框 ( RGB 绘制 )                                              │           │
│  │   - 标签文字                                                        │           │
│  │   - 时间戳                                                          │           │
│  └─────────────────────────────────────────────────────────────────────┘           │
│       │                                                                        │
│       ▼                                                                        │
│  RGB 合成画面 ( 1920×1080 )                                                      │
│       │                                                                        │
│       ▼ [MPP 硬件编码]                                                           │
│  H.264 ( 1920×1080, 30fps, 12Mbps )                                            │
│       │                                                                        │
│       ▼ [RTSP 推流]                                                             │
│                                                                                      │
│  【用户端】                                                                        │
│                                                                                      │
│  H.264 → FFmpeg/浏览器解码 → RGB 渲染                                            │
│                                                                                      │
└─────────────────────────────────────────────────────────────────────────────────────┘
```

### 2.3 内存布局与 DMA-BUF 零拷贝

DMA-BUF 是实现零拷贝的关键技术，它允许不同硬件设备共享同一块物理内存：

```
┌─────────────────────────────────────────────────────────────────────────────────────┐
│                         DMA-BUF 零拷贝路径                                          │
├─────────────────────────────────────────────────────────────────────────────────────┤
│                                                                                      │
│    ┌──────────────┐         ┌──────────────┐         ┌──────────────┐               │
│    │   V4L2       │         │    RGA      │         │    RKNN      │               │
│    │   驱动       │         │   驱动       │         │   Runtime    │               │
│    └──────┬───────┘         └──────┬───────┘         └──────┬───────┘               │
│           │                        │                        │                       │
│           │ export                 │ import                  │ input                │
│           │ fd                     │ fd                      │ buffer              │
│           ▼                        ▼                        ▼                       │
│    ══════════════════════════════════════════════════════════════════════          │
│    │                         物理内存页 (连续)                                    │   │
│    │                                                                         │   │
│    │   ┌───────────────────────────────────────────────────────────────┐   │   │
│    │   │  Frame Buffer (NV12: Y[1280×720] + UV[640×360])              │   │   │
│    │   │  物理地址: 0x10000000                                        │   │   │
│    │   │  导出 fd: 23                                                 │   │   │
│    │   └───────────────────────────────────────────────────────────────┘   │   │
│    │                                                                         │   │
│    ══════════════════════════════════════════════════════════════════════          │
│                                                                                      │
│  【关键优势】                                                                       │
│  - 避免 CPU 拷贝：V4L2 → RGA → RKNN 全程无需 CPU 访问像素数据                      │
│  - 低延迟：减少内存带宽占用                                                         │
│  - 低功耗：减少 CPU 参与                                                            │
│                                                                                      │
│  【实现要点】                                                                       │
│  1. V4L2 驱动导出 DMA-BUF fd                                                      │
│  2. dup() fd 传递给 FrameHub（复制引用，共享底层内存）                             │
│  3. RGA 通过 importfd() 导入                                                       │
│  4. RKNN 复用 V4L2 的 buffer 布局（NV12 直接推理）                                  │
│                                                                                      │
└─────────────────────────────────────────────────────────────────────────────────────┘
```

## 3. 核心组件实现详解

### 3.1 StreamLoader - RTSP 拉流组件

**职责**：从远程 RTSP 服务器拉取视频流，负责网络连接管理和数据解复用。

**设计决策**：
- 为什么用 FFmpeg 而不是原生 RTSP？
  - FFmpeg 封装了 RTSP 协议的复杂状态机（PLAY/PAUSE/TEARDOWN）
  - 支持多种传输模式（TCP/UDP/UDP-Multicast）
  - 内置重连和错误恢复机制
  - 社区成熟，bug 少

- 为什么用 MPP 硬解而不是 FFmpeg 软件解码？
  - RK3568 VPU 硬件解码每帧仅需 ~1ms
  - 软件解码需要 10-50ms（取决于分辨率）
  - NPU 推理本身就占用 CPU，软解会严重拖慢整体延迟

**实现逻辑**：

```
StreamLoader 状态机:
                                        
    ┌──────────┐  connect()   ┌──────────┐ 读数据包    ┌──────────┐
    │  IDLE    │ ──────────► │ CONNECTED│ ─────────► │  READY   │
    └──────────┘              └──────────┘             └──────────┘
         ▲                        │                        │
         │                        │                        │
         │                        │ error/disconnect      │ eof/timeout
         │                        │                        │
         │                        ▼                        ▼
         │                   ┌──────────┐           ┌──────────┐
         └───────────────────│RECONNECT │◄──────────│  ERROR   │
                             └──────────┘  retry()   └──────────┘
                                    │
                                    │ backoff
                                    │ (1s, 2s, 4s, ... max 60s)
                                    ▼
```

**关键实现代码流程**：

```cpp
// 1. 打开 RTSP 输入（FFmpeg 自动处理认证、重定向、TCP/UDP 选择）
avformat_open_input(&ctx, url, nullptr, &opts);

// 2. 查找视频流
avformat_find_stream_info(ctx, nullptr);
int video_stream_idx = av_find_best_stream(ctx, AVMEDIA_TYPE_VIDEO, ...);

// 3. 创建解码器上下文
AVCodecContext* dec_ctx = avcodec_alloc_context3(avcodec_find_decoder(codec_id));
avcodec_parameters_to_context(dec_ctx, ctx->streams[video_stream_idx]->codecpar);

// 4. 打开 MPP 解码器（外挂方式）
mpp_decoder.init(dec_ctx);  // 解码器使用 MPP，FFmpeg 只负责解复用

// 5. 读取数据包并发送给 MPP
while (running) {
    AVPacket* pkt = av_packet_alloc();
    int ret = av_read_frame(ctx, pkt);
    
    if (ret == 0 && pkt->stream_index == video_stream_idx) {
        // 发送给 MPP 解码器，获取 NV12 帧
        mpp_decoder.decode(pkt, output_frame);
        
        // 获取帧时间戳
        frame_timestamp = output_frame->pts;  // 用于 T0 打点
    }
    av_packet_free(&pkt);
}
```

**重连机制**：

```cpp
class ReconnectStrategy {
    int attempt = 0;
    const int max_attempts = 10;
    const int base_delay_ms = 1000;
    const int max_delay_ms = 60000;
    
    int getDelayMs() {
        // 指数退避: 1s, 2s, 4s, 8s, ... 60s
        int delay = std::min(base_delay_ms * (1 << attempt), max_delay_ms);
        attempt++;
        return delay;
    }
    
    bool shouldRetry() {
        return attempt < max_attempts;
    }
    
    void reset() {
        attempt = 0;
    }
};
```

### 3.2 V4L2CameraPipeline - IMX415 采集组件

**职责**：从 IMX415 摄像头采集视频帧，处理 3A 参数，导出 DMA-BUF。

**IMX415 传感器特性**：
- 分辨率：3840×2160（4K）或 1920×1080（1080P）
- 实际使用：1280×720 @ 30fps（通过 ISP 下采样）
- 输出格式：BAYER RGGB → ISP 处理 → NV12
- 接口：MIPI CSI-2

**3A 处理流程**：

```
┌─────────────────────────────────────────────────────────────────┐
│                      RKAIQ 3A 处理流程                           │
├─────────────────────────────────────────────────────────────────┤
│                                                                  │
│  Raw Bayer (RGGB)                                               │
│       │                                                         │
│       ▼                                                         │
│  ┌─────────┐                                                    │
│  │ AEC     │  自动曝光控制                                      │
│  │ AE      │  - 目标亮度                                        │
│  └────┬────┘  - 曝光时间                                       │
│       │      - 模拟/数字增益                                    │
│       ▼                                                         │
│  ┌─────────┐                                                    │
│  │ AWB     │  自动白平衡                                        │
│  │ AWB     │  - R/G/B 增益                                      │
│  └────┬────┘                                                    │
│       │                                                         │
│       ▼                                                         │
│  ┌─────────┐                                                    │
│  │ AF      │  自动对焦 (不使用，本项目固定焦距)                   │
│  └────┬────┘                                                    │
│       │                                                         │
│       ▼                                                         │
│  ┌─────────┐                                                    │
│  │ Demosaic│  去马赛克                                          │
│  └────┬────┘                                                    │
│       │                                                         │
│       ▼                                                         │
│  ┌─────────┐                                                    │
│  │ Gamma   │  伽马校正                                          │
│  └────┬────┘                                                    │
│       │                                                         │
│       ▼                                                         │
│  ┌─────────┐                                                    │
│  │ Color   │  色彩空间转换                                      │
│  │ Convert │                                                    │
│  └────┬────┘                                                    │
│       │                                                         │
│       ▼                                                         │
│  NV12 (1280×720)                                               │
│                                                                  │
└─────────────────────────────────────────────────────────────────┘
```

**V4L2 采集流程**：

```cpp
// 1. 打开设备
int fd = open("/dev/video0", O_RDWR);

// 2. 查询设备能力
struct v4l2_capability cap;
ioctl(fd, VIDIOC_QUERYCAP, &cap);
// 期望: V4L2_CAP_VIDEO_CAPTURE_MPLANE | V4L2_CAP_STREAMING

// 3. 设置格式 (NV12, 1280×720)
struct v4l2_format fmt = {};
fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
fmt.fmt.pix_mp.width = 1280;
fmt.fmt.pix_mp.height = 720;
fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
ioctl(fd, VIDIOC_S_FMT, &fmt);

// 4. 请求 DMA-BUF 缓冲区
struct v4l2_requestbuffers req = {};
req.count = 4;  // 4 个缓冲区
req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
req.memory = V4L2_MEMORY_DMABUF;
ioctl(fd, VIDIOC_REQBUFS, &req);

// 5. 导出 DMA-BUF fd
for (int i = 0; i < req.count; i++) {
    struct v4l2_buffer buf = {};
    struct v4l2_plane planes[2] = {};
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_DMABUF;
    buf.index = i;
    buf.m.planes = planes;
    ioctl(fd, VIDIOC_QUERYBUF, &buf);
    
    // 获取 DMA-BUF fd
    int dma_fd = buf.m.planes[0].m.fd;  // Y plane
    // 保存 fd 用于后续传递
}

// 6. 入队并开始采集
ioctl(fd, VIDIOC_STREAMON, &type);

// 7. 循环: Qbuf → DQBUF → 处理 → Qbuf
while (running) {
    struct v4l2_buffer buf = {};
    struct v4l2_plane planes[2] = {};
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    buf.memory = V4L2_MEMORY_DMABUF;
    buf.m.planes = planes;
    ioctl(fd, VIDIOC_DQBUF, &buf);
    
    // 获取时间戳
    struct timeval tv = buf.timestamp;
    int64_t timestamp_ns = (int64_t)tv.tv_sec * 1000000000LL + tv.tv_usec * 1000;
    
    // 处理帧 (通过 DMA-BUF fd)
    process_frame(buf.m.planes[0].m.fd, timestamp_ns);
    
    ioctl(fd, VIDIOC_QBUF, &buf);
}
```

### 3.3 FrameHub - 帧同步中枢

**职责**：统一管理六路视频帧的同步，提供统一的帧组访问接口。

**为什么需要 FrameHub？**

```
问题：六路视频来自不同源，到达时间不同步

camera1: ──┬──●────●────●────●────●────●──→ 时间
camera2: ─────●────●────●────●────●────●──→ (到达延迟不同)
camera3: ────●────●────●────●────●────●──→
IMX415:  ──────●────●────●────●────●────●──→

需求：合成的每一帧应该是同一时刻的六路画面

解决方案：时间窗同步
```

**同步策略设计**：

```
┌─────────────────────────────────────────────────────────────────────────────────────┐
│                           FrameHub 同步算法                                          │
├─────────────────────────────────────────────────────────────────────────────────────┤
│                                                                                      │
│  时间轴: ──────┼─────┼─────┼─────┼─────┼─────┼─────┼─────┼─────►                  │
│              T-50  T-25   T0   T+25  T+50  T+75  T+100                            │
│                                                                                      │
│  同步窗口:   ┌─────────────────────────────────┐                                   │
│              │←─────  threshold_ms = 25ms ────→│                                  │
│              └─────────────────────────────────┘                                   │
│                    ↑                            ↑                                  │
│                  窗口左边界                   窗口右边界                             │
│                                                                                      │
│  同步规则:                                                                        │
│  1. 当前时刻 T0，窗口 [T0-25ms, T0]                                              │
│  2. 取各路在窗口内最新的帧                                                         │
│  3. 如果某路在窗口内没有帧，取历史队列中最近的帧                                    │
│  4. 如果某路超过 500ms 没有新帧，标记为 OFFLINE                                    │
│                                                                                      │
│  示例:                                                                            │
│  camera1 队列: [T-20ms, T-5ms]  → 取 T-5ms                                        │
│  camera2 队列: [T-15ms, T-2ms]  → 取 T-2ms                                        │
│  camera3 队列: [T-22ms]          → 取 T-22ms                                       │
│  IMX415 队列: [T-8ms]            → 取 T-8ms                                        │
│                                                                                      │
│  结果: 同步组 {camera1:T-5ms, camera2:T-2ms, camera3:T-22ms, IMX415:T-8ms}          │
│                                                                                      │
└─────────────────────────────────────────────────────────────────────────────────────┘
```

**Slot 数据结构**：

```cpp
struct Slot {
    std::mutex mutex;                    // 每个 slot 独立锁，减少竞争
    uint32_t slot_id;                    // 0-5 对应六路
    bool has_frame = false;              // 是否有可用帧
    FrameMetadata latest;                // 最新帧元数据
    
    // 关键设计：历史队列用于同步匹配
    // 当当前时刻找不到同步帧时，可以回退到历史帧
    std::deque<FrameMetadata> history;   // 同步历史队列
    static constexpr size_t MAX_HISTORY = 4;  // 保留最近 4 帧
    
    // 元数据
    struct FrameMetadata {
        int dma_fd;                      // DMA-BUF fd（零拷贝关键）
        int64_t timestamp_ns;            // 单调时钟时间戳
        int width, height;               // 帧尺寸
        int64_t capture_timestamp_ns;   // 实际采集时间戳（从硬件获取）
        detect_result_t* detection;     // 推理结果（可选）
        int ref_count;                   // 引用计数
    };
};
```

**takeSynchronizedGroup() 实现逻辑**：

```cpp
class FrameHub {
    std::array<Slot, 6> slots_;         // 六路独立槽位
    int64_t threshold_ns_ = 25'000'000;  // 25ms 同步窗口
    
public:
    struct SyncGroup {
        std::array<FrameMetadata, 6> frames;  // 六路帧
        int64_t sync_timestamp_ns;              // 同步组时间戳
        int frame_count;                        // 有效帧数
    };
    
    // 更新某路的最新帧
    void updateFrame(int slot_id, FrameMetadata meta) {
        std::lock_guard<std::mutex> lock(slots_[slot_id].mutex);
        
        // 更新最新帧
        slots_[slot_id].latest = meta;
        slots_[slot_id].has_frame = true;
        
        // 追加到历史队列
        slots_[slot_id].history.push_back(meta);
        
        // 清理过期历史帧（超过阈值 + 一定余量）
        int64_t cutoff = meta.timestamp_ns - threshold_ns_ * 2;
        while (!slots_[slot_id].history.empty() && 
               slots_[slot_id].history.front().timestamp_ns < cutoff) {
            slots_[slot_id].history.pop_front();
        }
        
        // 限制历史队列长度
        while (slots_[slot_id].history.size() > Slot::MAX_HISTORY) {
            slots_[slot_id].history.pop_front();
        }
    }
    
    // 获取同步帧组（核心方法）
    SyncGroup takeSynchronizedGroup() {
        int64_t now = getMonotonicTimeNs();
        int64_t window_start = now - threshold_ns_;
        
        SyncGroup group;
        group.sync_timestamp_ns = now;
        group.frame_count = 0;
        
        for (int i = 0; i < 6; i++) {
            std::lock_guard<std::mutex> lock(slots_[i].mutex);
            
            if (!slots_[i].has_frame) {
                continue;
            }
            
            // 首先尝试在窗口内找到帧
            bool found_in_window = false;
            for (auto it = slots_[i].history.rbegin(); it != slots_[i].history.rend(); ++it) {
                if (it->timestamp_ns >= window_start) {
                    group.frames[i] = *it;
                    group.frame_count++;
                    found_in_window = true;
                    break;
                }
            }
            
            // 找不到则使用最新帧（允许一定时间差）
            if (!found_in_window) {
                if (slots_[i].latest.timestamp_ns < now - 500'000'000) {  // 500ms 超时
                    // 标记为 OFFLINE（不计入 frame_count）
                    continue;
                }
                group.frames[i] = slots_[i].latest;
                group.frame_count++;
            }
        }
        
        return group;
    }
};
```

### 3.4 MosaicStreamPipeline - 画面合成组件

**职责**：将六路视频帧合成为 2×3 马赛克画面，叠加 OSD 后编码输出。

**2×3 布局设计**：

```
┌─────────────────────────────────────────────────────────────────────────────┐
│                          1920×1080 输出画布                                   │
├─────────────────────┬─────────────────────┬─────────────────────────────────┤
│                     │                     │                                  │
│    camera1          │     camera2          │      camera3                    │
│    (640×360)        │     (640×360)        │      (640×360)                  │
│                     │                     │                                  │
├─────────────────────┼─────────────────────┼─────────────────────────────────┤
│                     │                     │                                  │
│    camera4          │     camera5          │      IMX415                     │
│    (640×360)        │     (640×360)        │      (640×360)                  │
│                     │                     │                                  │
└─────────────────────┴─────────────────────┴─────────────────────────────────┘
     ↑                         ↑                         ↑
  X: 0, Y: 0             X: 640, Y: 0             X: 1280, Y: 0
  W: 640, H: 360         W: 640, H: 360           W: 640, H: 360

  camera4: X: 0, Y: 540, W: 640, H: 360
  camera5: X: 640, Y: 540, W: 640, H: 360
  IMX415:  X: 1280, Y: 540, W: 640, H: 360
```

**RGA 批量合成流程**：

```cpp
// RGA 合成配置
struct RgaConfig {
    // 画布
    int canvas_width = 1920;
    int canvas_height = 1080;
    int canvas_format = RK_FORMAT_YCrCb_420_SP;  // NV12
    
    // 六路输入配置
    struct InputConfig {
        int x, y, w, h;        // 目标区域
        int fd;                // DMA-BUF fd
        int src_width, src_height;  // 源尺寸
        int src_format;        // 源格式
    } inputs[6];
};

// 合成流程
class MosaicStreamPipeline {
    rga_context_t* rga_ctx_;
    int canvas_fd_;            // 输出画布 DMA-BUF
    std::vector<uint8_t> canvas_buffer_;  // 画布内存备份（用于 OSD）
    
    void composeFrame(const FrameHub::SyncGroup& group) {
        // 1. 清空画布（填充黑色）
        RgaContext::fill(rga_ctx_, canvas_fd_, 0, 0, 0);  // 黑色
        
        // 2. 逐路 RGA 拷贝到画布对应区域
        for (int i = 0; i < 6; i++) {
            if (group.frame_count > i && group.frames[i].fd >= 0) {
                RgaContext::blit(rga_ctx_,
                    group.frames[i].fd,    // 源 DMA-BUF
                    canvas_fd_,             // 目标画布
                    group.frames[i].src_width,
                    group.frames[i].src_height,
                    group.frames[i].src_format,
                    dst_regions[i].x,
                    dst_regions[i].y,
                    dst_regions[i].w,
                    dst_regions[i].h
                );
            }
        }
        
        // 3. 叠加 OSD（检测框、标签等）
        drawOSD(canvas_buffer_, group);
        
        // 4. 交给编码器编码
        encoder_->encode(canvas_fd_);
    }
    
    void drawOSD(std::vector<uint8_t>& buffer, const FrameHub::SyncGroup& group) {
        // OSD 绘制在 CPU 端完成（使用 canvas_buffer_）
        // 因为 OSD 内容是规则矩形和文字，RGA 效率不高
        
        for (int i = 0; i < 6; i++) {
            if (group.frames[i].detection) {
                auto& det = *group.frames[i].detection;
                for (auto& box : det.boxes) {
                    // 绘制检测框（根据映射关系转换坐标）
                    drawRect(buffer, 
                        mapToCanvas(box, i),  // 坐标映射
                        COLOR_GREEN);
                    
                    // 绘制标签
                    drawText(buffer,
                        box.label.c_str(),
                        box.x, box.y - 20,
                        COLOR_GREEN);
                }
            }
        }
        
        // 时间戳
        char timestamp[64];
        formatTimestamp(timestamp, sizeof(timestamp));
        drawText(buffer, timestamp, 10, 30, COLOR_WHITE);
    }
};
```

**坐标映射算法**：

```cpp
// 将原始检测框坐标映射到画布上的位置
struct Rect {
    float x, y, w, h;  // 归一化坐标 [0, 1]
};

Rect mapToCanvas(const Rect& box, int camera_index) {
    // 目标区域
    int dst_x = dst_regions[camera_index].x;
    int dst_y = dst_regions[camera_index].y;
    int dst_w = dst_regions[camera_index].w;
    int dst_h = dst_regions[camera_index].h;
    
    // 映射到画布坐标
    return Rect{
        .x = dst_x + box.x * dst_w,
        .y = dst_y + box.y * dst_h,
        .w = box.w * dst_w,
        .h = box.h * dst_h
    };
}
```

### 3.5 InferenceService & InferenceScheduler - 推理服务

**职责**：管理 RKNN 模型，执行目标检测推理，中央调度分配 NPU 资源。

**RKNN 模型管理**：

```
┌─────────────────────────────────────────────────────────────────────────────────────┐
│                           RKNN 模型管理架构                                          │
├─────────────────────────────────────────────────────────────────────────────────────┤
│                                                                                      │
│   模型文件 (.rknn)                                                                  │
│        │                                                                            │
│        ▼                                                                            │
│   ┌─────────────┐                                                                   │
│   │ RKNN Model │  模型加载到 NPU                                                    │
│   │ Context    │  - 分配输入/输出 Tensor                                            │
│   └──────┬──────┘  - 初始化推理上下文                                               │
│          │                                                                         │
│          ├────────────────────────────────────────┐                                │
│          │                                        │                                │
│          ▼                                        ▼                                │
│   ┌─────────────┐                          ┌─────────────┐                          │
│   │ coco       │                          │ ppe         │                          │
│   │ (YOLOv8)   │                          │ (YOLOv8)    │                          │
│   │ Person检测 │                          │ 安全帽/安全服│                          │
│   └─────────────┘                          └─────────────┘                          │
│                                                                                      │
│   模型复用策略:                                                                      │
│   - 同一帧可以同时运行多个模型                                                        │
│   - 不同帧可以复用同一模型上下文                                                      │
│   - 模型切换时需要重新 prepare（通过 rknn_inputs_set）                               │
│                                                                                      │
└─────────────────────────────────────────────────────────────────────────────────────┘
```

**EDF+DRR 调度算法**：

```cpp
// 任务描述符
struct InferenceTask {
    int stream_id;           // 哪一路 (0-5)
    std::string model_type;   // 模型类型 "coco" 或 "ppe"
    int64_t submit_time;     // 提交时间
    int64_t deadline;        // 截止时间（用于 EDF）
    int priority;            // 优先级（用于 DRR）
    int fd;                  // 输入 DMA-BUF fd
};

// 中央调度器
class InferenceScheduler {
    // EDF: 按截止时间排序，最早截止时间优先
    // DRR: 同优先级轮询，保证带宽公平分配
    
    std::deque<InferenceTask> queue_coco_;   // coco 任务队列
    std::deque<InferenceTask> queue_ppe_;    // ppe 任务队列
    
    // DRR 状态
    int deficit_counter_coco_ = 0;
    int deficit_counter_ppe_ = 0;
    const int quantum_ = 1;  // 每次轮询允许执行的任务数
    
    InferenceTask nextTask() {
        // 1. 检查是否需要降级
        auto level = checkLoadLevel();
        if (level == LoadLevel::CRITICAL) {
            // 只保留安全检测
            return getNextSafeTask();
        }
        
        // 2. DRR 轮询选择队列
        bool pick_coco = (deficit_counter_coco_ <= deficit_counter_ppe_);
        
        // 3. 从选中的队列取 EDF 最优任务
        if (pick_coco && !queue_coco_.empty()) {
            auto task = extractEarliestDeadline(queue_coco_);
            deficit_counter_coco_ += quantum_;
            return task;
        } else if (!queue_ppe_.empty()) {
            auto task = extractEarliestDeadline(queue_ppe_);
            deficit_counter_ppe_ += quantum_;
            return task;
        }
        
        // 4. 回退到另一队列
        // ...
    }
    
    InferenceTask extractEarliestDeadline(std::deque<InferenceTask>& queue) {
        // 找截止时间最早的任务
        auto it = std::min_element(queue.begin(), queue.end(),
            [](const InferenceTask& a, const InferenceTask& b) {
                return a.deadline < b.deadline;
            });
        
        InferenceTask task = *it;
        queue.erase(it);
        return task;
    }
};

// 负载等级与降级策略
enum class LoadLevel {
    NORMAL,     // ρ ≤ 70%
    WARNING,     // 70% < ρ ≤ 80%
    CRITICAL,   // 80% < ρ ≤ 90%
    EMERGENCY   // ρ > 90%
};
```

**NPU 推理执行**：

```cpp
class NpuInferenceWorker {
    rknn_context ctx_;
    int capacity_threshold_ = 7;  // NPU 最大并发容量
    
    int execute(const InferenceTask& task) {
        // 1. 设置输入（复用 V4L2 的 DMA-BUF，无需拷贝）
        rknn_input inputs[1] = {};
        inputs[0].index = 0;
        inputs[0].buf = nullptr;  // 使用 fd 模式
        inputs[0].size = 0;
        inputs[0].pass_tensor = false;
        inputs[0].type = RKNN_TENSOR_TYPE_UINT8;
        inputs[0].fmt = RKNN_TENSOR_FORMAT_NHWC;
        inputs[0].fd = task.fd;  // DMA-BUF fd
        
        rknn_inputs_set(ctx_, task.model_id_, 1, inputs);
        
        // 2. 执行推理
        rknn_run(ctx_, nullptr);
        
        // 3. 获取输出
        rknn_output outputs[1] = {};
        outputs[0].want_float = false;  // INT8 量化输出
        rknn_outputs_get(ctx_, 1, outputs, nullptr);
        
        // 4. 后处理（CPU 端）
        auto result = postprocessYolov8(outputs[0].buf, outputs[0].size);
        
        // 5. 发布结果
        result_store_.publish(task.stream_id_, task.model_type_, result);
        
        rknn_outputs_release(ctx_, 1, outputs);
        
        return 0;
    }
};
```

### 3.6 EncodedMediaService - RTSP 推流组件

**职责**：将编码后的 H.264 视频流封装为 RTSP 并推送给 MediaMTX。

**RTSP 推流协议**：

```
┌─────────────────────────────────────────────────────────────────────────────────────┐
│                           RTSP 推流流程                                              │
├─────────────────────────────────────────────────────────────────────────────────────┤
│                                                                                      │
│   推流端 (板端)                                     服务端 (MediaMTX)               │
│   ═══════════                                      ════════════════                │
│                                                                                      │
│   1. OPTIONS rtsp://.../result RTSP/1.0                    │                        │
│      ───────────────────────────────────────────────────►│                        │
│      ◄─────────────────────────────────────────────────── │ RTSP/1.0 200 OK        │
│                                                         │                        │
│   2. ANNOUNCE (发送 SDP 描述)                           │                        │
│      ───────────────────────────────────────────────────►│                        │
│      ◄─────────────────────────────────────────────────── │ RTSP/1.0 200 OK        │
│                                                         │                        │
│   3. SETUP (建立 RTP 通道)                              │                        │
│      ───────────────────────────────────────────────────►│                        │
│      ◄─────────────────────────────────────────────────── │ RTSP/1.0 200 OK        │
│                                                         │                        │
│   4. RECORD (开始录制/推流)                             │                        │
│      ───────────────────────────────────────────────────►│                        │
│      ◄─────────────────────────────────────────────────── │ RTSP/1.0 200 OK        │
│                                                         │                        │
│   5. RTP 数据包传输 ◄════════════════════════════════════ │                        │
│      ┌─────────┐                                          │                        │
│      │ RTP     │                                          │                        │
│      │ H.264   │────────────────────────────────────────►│                        │
│      │ NALU    │                                          │                        │
│      └─────────┘                                          │                        │
│                                                         │                        │
│   6. TEARDOWN (结束推流)                                │                        │
│      ───────────────────────────────────────────────────►│                        │
│                                                                                      │
└─────────────────────────────────────────────────────────────────────────────────────┘
```

**RTP 打包策略**：

```cpp
// H.264 NAL Unit 打包为 RTP
class RtpPacketizer {
    // NALU 类型判断
    enum class NaluType {
        NON_IDR = 1,      // P/B 帧
        IDR = 5,          // I 帧（关键帧）
        SPS = 7,          // 序列参数集
        PPS = 8,          // 图像参数集
        SEI = 6           // 补充增强信息
    };
    
    // 打包模式：Single NALU / FU-A 分片
    void packetize(const uint8_t* nalu, size_t size, uint16_t seq) {
        // MTU 通常 1400 字节
        if (size <= RTP_MAX_PAYLOAD) {
            // Single NALU 模式
            sendRtpPacket(nalu, size, seq, true, getNaluType(nalu[0]));
        } else {
            // FU-A 分片模式（大 I 帧）
            sendFuAFragments(nalu, size, seq);
        }
    }
    
    void sendFuAFragments(const uint8_t* nalu, size_t size, uint16_t seq) {
        uint8_t nal_header = nalu[0];
        uint8_t nal_type = nal_header & 0x1F;
        
        size_t offset = 1;  // 跳过 NAL 头
        uint8_t marker = 0;
        
        while (offset < size) {
            size_t fragment_size = std::min(RTP_MAX_PAYLOAD - 2, size - offset);
            
            // FU indicator
            uint8_t fu_indicator = (nal_header & 0xE0) | 28;  // FU-A type
            
            // FU header
            uint8_t fu_header = nal_type;
            if (offset == 1) fu_header |= 0x80;  // start bit
            if (offset + fragment_size >= size) fu_header |= 0x40;  // end bit
            
            // 发送分片
            sendRtpPacket({fu_indicator, fu_header}, 2, seq, marker, 0);
            sendRtpPacket(nalu + offset, fragment_size, seq, marker, 0);
            
            offset += fragment_size;
            seq++;
        }
    }
};
```

### 3.7 EventRecorder - 事件录像组件

**职责**：在检测到事件（如人员闯入、未佩戴安全设备）时，自动录制事件前后的视频。

**预录/后录机制**：

```
┌─────────────────────────────────────────────────────────────────────────────────────┐
│                         预录/后录 环形缓冲机制                                       │
├─────────────────────────────────────────────────────────────────────────────────────┤
│                                                                                      │
│  时间轴: ──────┬─────┬─────┬─────┬─────┬─────┬─────┬─────┬─────►                    │
│              T-30 T-25 T-20 T-15 T-10  T-5   T0   T+5   T+10                      │
│                      ↑                   ↑                                            │
│                 pre_seconds=3        trigger T0                                      │
│                      │                   │                                            │
│                      ◄─────────────────►│                                            │
│                        3秒预录           │                                            │
│                                         │                                            │
│                                         ├──────────────────────►                     │
│                                         │       post_seconds=3                       │
│                                         │                                             │
│  环形缓冲:                                                                       │
│  ┌─────┬─────┬─────┬─────┬─────┬─────┬─────┬─────┬─────┬─────┐                    │
│  │ -30 │ -25 │ -20 │ -15 │ -10 │ -5  │  0  │ +5  │ +10 │     │  ◄─ 写入指针       │
│  └─────┴─────┴─────┴─────┴─────┴─────┴─────┴─────┴─────┴─────┘                    │
│                                                                                      │
│  事件触发后:                                                                       │
│  1. 停止写入到环形缓冲                                                              │
│  2. 取出 [T0-3s, T0+3s] 的所有帧                                                   │
│  3. 写入 MP4 文件                                                                  │
│  4. 恢复写入到环形缓冲                                                              │
│                                                                                      │
└─────────────────────────────────────────────────────────────────────────────────────┘
```

**环形缓冲实现**：

```cpp
class RingBuffer {
    static constexpr size_t MAX_DURATION_SEC = 60;  // 最大保留 60 秒
    static constexpr size_t BUFFER_SIZE = MAX_DURATION_SEC * 30;  // @30fps
    
    std::deque<EncodedPacket> buffer_;
    std::mutex mutex_;
    
    // 条件变量用于事件触发
    std::condition_variable cv_;
    bool event_triggered_ = false;
    
public:
    // 写入新帧
    void push(const EncodedPacket& pkt) {
        std::lock_guard<std::mutex> lock(mutex_);
        
        buffer_.push_back(pkt);
        
        // 容量管理：超出时间限制则丢弃旧帧
        while (buffer_.size() > BUFFER_SIZE) {
            buffer_.pop_front();
        }
    }
    
    // 事件触发：录制前后片段
    void triggerEvent(EventRecorder& recorder) {
        std::vector<EncodedPacket> clip;
        
        {
            std::lock_guard<std::mutex> lock(mutex_);
            
            // 复制前后片段
            int pre_count = config_.pre_seconds * 30;  // @30fps
            int post_count = config_.post_seconds * 30;
            
            size_t start_idx = buffer_.size() > pre_count ? 
                               buffer_.size() - pre_count : 0;
            
            for (size_t i = start_idx; i < buffer_.size(); i++) {
                clip.push_back(buffer_[i]);
            }
        }
        
        // 异步写入文件（不阻塞主循环）
        std::thread writer([this, clip]() {
            writeMp4(clip, generateFilename());
        });
        writer.detach();
    }
};
```

**MP4 封装**：

```cpp
class Mp4Writer {
    AVFormatContext* ctx_ = nullptr;
    AVStream* video_st_ = nullptr;
    
public:
    void open(const std::string& path, int width, int height, int fps) {
        avformat_alloc_output_context2(&ctx_, nullptr, "mp4", path.c_str());
        
        // 添加视频流
        video_st_ = avformat_new_stream(ctx_, nullptr);
        video_st_->codecpar->codec_id = AV_CODEC_ID_H264;
        video_st_->codecpar->width = width;
        video_st_->codecpar->height = height;
        video_st_->codecpar->codec_tag = 0;
        
        // 写入 header
        avformat_write_header(ctx_, nullptr);
    }
    
    void writePacket(const EncodedPacket& pkt) {
        AVPacket* avpkt = av_packet_alloc();
        avpkt->data = pkt.data;
        avpkt->size = pkt.size;
        avpkt->pts = pkt.pts;
        avpkt->dts = pkt.dts;
        avpkt->flags = pkt.is_keyframe ? AV_PKT_FLAG_KEY : 0;
        
        av_interleaved_write_frame(ctx_, avpkt);
        av_packet_free(&avpkt);
    }
    
    void close() {
        av_write_trailer(ctx_);
        avformat_free_context(ctx_);
    }
};
```

## 4. 时间戳机制详解

### 4.1 T0~T4 打点原理

系统使用 monotonic 时钟（不含系统休眠时间）进行精确延迟测量：

```
┌─────────────────────────────────────────────────────────────────────────────────────┐
│                              T0~T4 时间戳体系                                        │
├─────────────────────────────────────────────────────────────────────────────────────┤
│                                                                                      │
│  Windows 相机端                          RK3568 板端                                 │
│  ═══════════════                        ════════════════                            │
│                                                                                      │
│  T0: 传感器曝光时刻                                                                    │
│       │                                                                              │
│       │  传感器曝光 → ADC → ISP 处理                                                   │
│       ▼                                                                              │
│  T1: H.264 编码完成时刻                                                                │
│       │                                                                              │
│       │  封装为 RTP 包                                                                 │
│       │  通过网络传输                                                                  │
│       ▼                                                                              │
│       │  RTP 包到达                                                                      │
│       │  ┌──────────────────────────────┐                                           │
│       │  │ RTCP NTP 时间戳映射          │ ← 可选：如果需要精确跨设备同步              │
│       │  └──────────────────────────────┘                                           │
│       │                                                                              │
│       ▼                                                                              │
│  T2: MPP 硬解码输出时刻                                                                │
│       │                                                                              │
│       │  RGA 预处理（如需要）                                                          │
│       ▼                                                                              │
│  T3: FrameHub 取帧时刻                                                                │
│       │                                                                              │
│       │  RGA 合成 + OSD 叠加                                                          │
│       ▼                                                                              │
│  T4: MPP 编码输出时刻                                                                  │
│       │                                                                              │
│       │  RTSP 封包推流                                                                │
│       ▼                                                                              │
│                                                                                      │
│  延迟计算:                                                                            │
│  - source_enc  = T1 - T0  (源端采集到编码)                                            │
│  - net_dec     = T2 - T1  (网络传输 + 解码)                                           │
│  - dec_select  = T3 - T2  (解码到选帧)                                                │
│  - select_enc  = T4 - T3  (选帧到编码)                                                │
│  - total_e2e   = T4 - T0  (端到端)                                                   │
│                                                                                      │
└─────────────────────────────────────────────────────────────────────────────────────┘
```

### 4.2 时间戳获取方式对比

| 源类型 | T0 获取方式 | 优点 | 缺点 |
|--------|-------------|------|------|
| RTSP (Windows) | FFmpeg 首帧 PTS | 无需修改相机 | 只有相对时间，依赖网络延迟 |
| IMX415 (板端) | V4L2 buf.timestamp | 接近真实采集时刻 | 相机和板端时钟可能有偏差 |

### 4.3 延迟统计结构

```cpp
// 滑动窗口统计
class LatencyStats {
    static constexpr size_t WINDOW_SIZE = 120;  // 保留 120 个样本 (~10分钟@5s间隔)
    
    std::deque<int64_t> samples_;
    
public:
    void add(int64_t latency_us) {
        samples_.push_back(latency_us);
        while (samples_.size() > WINDOW_SIZE) {
            samples_.pop_front();
        }
    }
    
    struct Stats {
        int64_t avg, min, max;
        int64_t p50, p95, p99;
    };
    
    Stats compute() const {
        if (samples_.empty()) return {};
        
        std::vector<int64_t> sorted(samples_.begin(), samples_.end());
        std::sort(sorted.begin(), sorted.end());
        
        return {
            .avg = std::accumulate(samples_, 0LL) / samples_.size(),
            .min = sorted.front(),
            .max = sorted.back(),
            .p50 = sorted[sorted.size() * 0.50],
            .p95 = sorted[sorted.size() * 0.95],
            .p99 = sorted[sorted.size() * 0.99]
        };
    }
};
```

## 5. 可靠性设计

### 5.1 温控降载策略

```
┌─────────────────────────────────────────────────────────────────────────────────────┐
│                              NPU 温控状态机                                         │
├─────────────────────────────────────────────────────────────────────────────────────┤
│                                                                                      │
│  温度传感器: /sys/class/thermal/thermal_zone0/temp                                 │
│                                                                                      │
│     < 60°C     ┌─────────────────────────────────────────►  NORMAL                 │
│                │                                                                    │
│     60-65°C    │  ┌──────────────────────────────────────►  WARNING                  │
│                │  │                                                                 │
│     65-75°C    │  │  ┌─────────────────────────────────►  THROTTLE_1              │
│                │  │  │  推理间隔 ×1.25                                           │
│     75-85°C    │  │  │  ┌──────────────────────────────► THROTTLE_2              │
│                │  │  │  │  推理间隔 ×2.0                                          │
│     > 85°C     │  │  │  │  ┌──────────────────────────► CRITICAL                 │
│                │  │  │  │  │  仅保留 coco 检测                                  │
│     > 90°C     │  │  │  │  │  ┌───────────────────────►  EMERGENCY                │
│                │  │  │  │  │  │  暂停推理，等待冷却                             │
│                │  │  │  │  │  │                                                 │
│                ▼  ▼  ▼  ▼  ▼  ▼                                                  │
│             冷却时温度下降                                                         │
│                                                                                      │
│  温度采样间隔: 1秒                                                                 │
│  状态切换延迟: 5秒防抖（避免频繁切换）                                               │
│                                                                                      │
└─────────────────────────────────────────────────────────────────────────────────────┘
```

### 5.2 RTSP 重连策略

```cpp
class RtspReconnectHandler {
    enum class State { CONNECTED, RECONNECTING, DISCONNECTED };
    
    State state_ = State::DISCONNECTED;
    int reconnectAttempts_ = 0;
    const int MAX_ATTEMPTS = 10;
    const int64_t BASE_DELAY_MS = 1000;
    const int64_t MAX_DELAY_MS = 60000;
    
    int64_t getBackoffDelay() {
        // 指数退避: 1s, 2s, 4s, 8s, 16s, 32s, 60s (capped)
        int64_t delay = BASE_DELAY_MS * (1LL << reconnectAttempts_);
        return std::min(delay, MAX_DELAY_MS);
    }
    
    void onDisconnected() {
        state_ = State::RECONNECTING;
        
        while (reconnectAttempts_ < MAX_ATTEMPTS) {
            int64_t delay = getBackoffDelay();
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            
            if (tryConnect()) {
                state_ = State::CONNECTED;
                reconnectAttempts_ = 0;
                return;
            }
            
            reconnectAttempts_++;
        }
        
        state_ = State::DISCONNECTED;
        LOGE("RTSP reconnect failed after %d attempts", MAX_ATTEMPTS);
    }
};
```

### 5.3 异常检测与恢复

| 异常类型 | 检测方法 | 恢复策略 |
|----------|----------|----------|
| RTSP 断流 | FFmpeg AVERROR_EOF, ETIMEDOUT | 指数退避重连 |
| RTSP 延迟累积 | 队列深度 > 阈值 | 主动丢帧追新 |
| IMX415 断开 | open() 返回 -1 | 标记 OFFLINE |
| NPU 推理超时 | 5s 无心跳 | 重置 RKNN 上下文 |
| NPU 挂起 | 10s 无心跳 | 重启 RKNN Runtime |
| 编码器冻结 | 30 帧无输出 | 重启编码器 |
| 内存泄漏 | RSS > 阈值 | 触发 gcov, 重启服务 |

## 6. 配置参数详解

### 6.1 视频源配置

```ini
# sensors.ini

[video_source_external1]
url = rtsp://192.168.137.1:8555/camera1
fps = 30                    # 期望帧率（用于验证）
enabled = true
decode_queue_depth = 4     # 解码后队列深度

[video_source_external2]
url = rtsp://192.168.137.1:8555/camera2
...

[video_source_imx415]
device = /dev/video0
fps = 30
resolution = 1280x720
rotation = 270            # IMX415 朝向，需要旋转
enabled = true
```

**配置说明**：

| 参数 | 作用 | 调优建议 |
|------|------|----------|
| `url` | RTSP 流地址 | 确保网络可达 |
| `fps` | 期望帧率 | 与相机实际帧率匹配 |
| `decode_queue_depth` | 解码缓冲深度 | 越大延迟越高，太小易丢帧 |
| `rotation` | 图像旋转角度 | 根据实际安装方向调整 |

### 6.2 同步配置

```ini
[sync]
threshold_ms = 25          # 时间窗宽度
queue_depth = 4           # 同步历史深度
source_stale_ms = 500     # 离线判定阈值
```

**调优指南**：

| 场景 | threshold_ms | queue_depth |
|------|--------------|-------------|
| 低延迟优先 | 15 | 2 |
| 平衡模式 | 25 | 4 |
| 稳定性优先 | 40 | 6 |

### 6.3 推理配置

```ini
[visible_inference]
external_models = coco,ppe       # 外接相机模型
imx415_models = coco,ppe         # IMX415 模型
external_models_per_frame = 1   # 每帧推理模型数
imx415_models_per_frame = 1
inference_interval_ms = 150      # 推理间隔
external_reuse_enable = false    # 复用外接相机结果
```

**容量规划**：

假设 6 路 × 2 模型 × 30fps = 360 任务/秒
RK3568 NPU 约 100-200 FPS 推理能力（取决于模型）
→ 实际应设置 `inference_interval_ms` 避免过载

## 7. 性能优化要点

### 7.1 延迟优化

```
┌─────────────────────────────────────────────────────────────────────────────────────┐
│                              延迟优化清单                                            │
├─────────────────────────────────────────────────────────────────────────────────────┤
│                                                                                      │
│  1. 解码队列深度                                                                       │
│     - 目标: 0-1（及时消费）                                                           │
│     - 过深会累积延迟                                                                  │
│                                                                                      │
│  2. 网络 RTBUFSIZE                                                                   │
│     Windows FFmpeg 必须加: -rtbufsize 4M                                            │
│     避免输入缓冲过大                                                                  │
│                                                                                      │
│  3. RTSP over TCP vs UDP                                                             │
│     - TCP: 更稳定，穿透性强                                                          │
│     - UDP: 延迟略低，但可能丢包                                                      │
│     推荐: TCP                                                                     │
│                                                                                      │
│  4. 推理间隔                                                                       │
│     - 150ms 间隔 → ~6.7 FPS 推理                                                    │
│     - 推理不影响视频流帧率                                                            │
│     - 间隔太长可能漏检                                                               │
│                                                                                      │
│  5. DMA-BUF 零拷贝                                                                   │
│     - 避免 CPU 拷贝像素数据                                                          │
│     - V4L2 → RGA → RKNN 全程零拷贝                                                  │
│                                                                                      │
└─────────────────────────────────────────────────────────────────────────────────────┘
```

### 7.2 吞吐优化

| 优化点 | 方法 | 收益 |
|--------|------|------|
| NPU 并行 | 多模型 batch | 2-3x 吞吐 |
| 内存分配 | 预分配 + 对象池 | 减少 malloc 开销 |
| 锁竞争 | per-slot 锁 | 减少等待 |
| 日志开销 | 异步日志 | 减少 IO 阻塞 |

## 8. 调试与诊断

### 8.1 关键日志grep

```bash
# 帧同步状态
grep "FrameSync\|takeSynchronizedGroup" /var/log/rk3568.log

# 解码队列深度
grep "decode_queue\|queue_depth" /var/log/rk3568.log

# 推理延迟
grep "RuntimeStats.*inference\|infer.*latency" /var/log/rk3568.log

# RTSP 重连
grep "reconnect\|RTMP\|stream.*error" /var/log/rk3568.log

# 内存使用
grep "memory\|RSS\|VmRSS" /var/log/rk3568.log
```

### 8.2 诊断脚本

```bash
# 综合状态检查
/userdata/rk3568_inspection_terminal/scripts/board/board_hardware_status.sh

# 输出包括:
# - CPU/RAM/存储/网络
# - NPU/RGA/DDR 状态
# - 温度监控
# - 推理延迟表格
# - T0~T4 管线延迟表格
# - 六路流状态
```

## 9. 相关文档

- [README.md](../README.md) - 项目概述与快速开始
- [DEPLOYMENT.md](DEPLOYMENT.md) - 完整部署手册
- [OPERATION.md](OPERATION.md) - 运维与监控
- [REMOTE_MANAGEMENT.md](REMOTE_MANAGEMENT.md) - 远程 OTA 与运维
- [learning/04_inference_scheduler_result_store.md](learning/04_inference_scheduler_result_store.md) - 六路推理调度与结果隔离现状
- [learning/07_remote_ops_ota.md](learning/07_remote_ops_ota.md) - 远程运维与 OTA 现状
