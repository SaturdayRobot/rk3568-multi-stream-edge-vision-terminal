# RK3568 DMA-BUF 使用指南

本文档详细描述了项目中 DMA-BUF（Direct Memory Access Buffer）的使用方式、处理方法和数据流架构。

---

## 1. 概述

DMA-BUF 是 Linux 内核提供的一种机制，用于在不同硬件模块和进程之间实现**零拷贝（Zero-Copy）**的缓冲区共享。在 RK3568 平台上，DMA-BUF 允许 MPP 解码器、RGA 图像处理器、NPU 推理引擎等硬件直接共享内存，无需 CPU 参与数据拷贝。

### 1.1 项目中的核心优势

| 优势 | 说明 |
|------|------|
| **零拷贝** | 视频帧在不同硬件模块间传递时，无需 CPU 复制数据 |
| **跨模块共享** | 解码器 → RGA → 编码器/NPU 可共享同一块物理内存 |
| **降低延迟** | 减少内存拷贝带来的端到端延迟 |
| **节省带宽** | 避免 DDR 带宽浪费，降低功耗 |

---

## 2. 系统数据流架构

### 2.1 完整 Pipeline 数据流图

```mermaid
flowchart TB
    subgraph Input["📥 输入层"]
        RTSP["RTSP/RTMP 流"]
        Camera["V4L2 摄像头"]
    end

    subgraph Decode["🔄 解码层 (MPP Decoder)"]
        MPP_DEC["VDPU 硬件解码器"]
        DRM_BUF["DRM 缓冲区组\n(MPP_BUFFER_TYPE_DRM)"]
        DMA_FD["mpp_buffer_get_fd\n导出 DMA-BUF fd"]
    end

    subgraph Preprocess["🎨 预处理层 (RGA)"]
        RGA_IMPORT["importbuffer_fd\n导入 DMA-BUF"]
        RGA_PROCESS["图像处理\n缩放/旋转/颜色转换"]
    end

    subgraph Inference["🧠 推理层 (NPU/RKNN)"]
        NPU_INPUT["NPU 输入缓冲区\n(RGB888)"]
        RKNN["RKNN 推理引擎"]
    end

    subgraph Encode["📤 编码层 (MPP Encoder)"]
        VENC["VEPU 硬件编码器"]
        ENC_BUF["编码器输入缓冲区"]
    end

    subgraph Output["📺 输出层"]
        Mosaic["马赛克合成"]
        Display["DRM 显示"]
        Stream["RTSP 推流"]
    end

    RTSP --> MPP_DEC
    Camera --> MPP_DEC
    MPP_DEC --> DRM_BUF
    DRM_BUF --> DMA_FD
    DMA_FD --> RGA_IMPORT
    RGA_IMPORT --> RGA_PROCESS
    RGA_PROCESS --> NPU_INPUT
    RGA_PROCESS --> ENC_BUF
    NPU_INPUT --> RKNN
    ENC_BUF --> VENC
    RGA_PROCESS --> Mosaic
    Mosaic --> Display
    VENC --> Stream
```

### 2.2 关键数据传递路径

```mermaid
sequenceDiagram
    participant DEC as 解码器<br/>(mpp_decoder.cpp)
    participant BUF as DRM 缓冲区组
    participant RGA as RGA 处理器<br/>(rga_dma_operations.cpp)
    participant NPU as NPU 推理引擎
    participant ENC as 编码器<br/>(mpp_encoder.cpp)

    Note over DEC,BUF: 1. 创建 DRM 缓冲区组<br/>MPP_BUFFER_TYPE_DRM

    DEC->>BUF: 2. 解码输出帧<br/>mpp_buffer_get_fd() 获取 fd
    BUF-->>DEC: 返回 DMA-BUF fd

    Note over DEC,RGA: 3. 通过回调传递 fd 给应用层

    RGA->>RGA: 4. importbuffer_fd(fd)<br/>导入 DMA-BUF
    RGA->>RGA: 5. 缩放/旋转/格式转换<br/>improcess()
    RGA->>NPU: 6. 输出到 NPU 输入缓冲区<br/>零拷贝

    RGA->>ENC: 7. 编码器输入<br/>mpp_buffer_get_fd() 获取 fd
    ENC->>ENC: 8. encode_put_frame()<br/>硬件编码
```

---

## 3. 核心模块使用详解

### 3.1 MPP 解码器 (MppDecoder)

**文件**: [src/video/codec/mpp_decoder.cpp](src/video/codec/mpp_decoder.cpp)

#### 3.1.1 缓冲区组创建

```cpp
// 创建 DRM 类型的帧缓冲区组
// 优势：支持 dma-buf 导出，可在 RGA/DRM/GPU 间零拷贝共享
ret = mpp_buffer_group_get_internal(&data->frm_grp, MPP_BUFFER_TYPE_DRM);
```

**关键参数**:
- `MPP_BUFFER_TYPE_DRM`: 使用 DRM（Direct Rendering Manager）分配器
- 物理连续内存分配，满足 VDPU 硬件 DMA 的对齐要求

#### 3.1.2 DMA-BUF 导出

```cpp
// 获取帧的 MppBuffer 句柄
MppBuffer frame_buf = mpp_frame_get_buffer(frame);

// 导出 dma-buf 文件描述符，用于零拷贝跨模块传递
// 典型场景：解码器 → RGA（resize/color convert）→ 编码器，全程无 CPU 拷贝
int dma_fd = frame_buf ? mpp_buffer_get_fd(frame_buf) : -1;

// 获取缓冲区的虚拟地址（内核 DRM 映射到用户空间）
// 通过 VA 可直接 CPU 读写，但大分辨率下应优先使用 DMA-fd 避免 CPU 拷贝
char *data_vir = frame_buf ? (char *)mpp_buffer_get_ptr(frame_buf) : NULL;

// 获取缓冲区总大小
size_t dma_size = frame_buf ? mpp_buffer_get_size(frame_buf) : 0;
```

#### 3.1.3 通过回调传递帧数据

```cpp
// 调用回调函数，传递帧的所有必要信息
callback(this->userdata,        // 用户数据指针（透传）
         hor_stride,            // 水平步长
         ver_stride,            // 垂直步长
         hor_width,             // 实际宽度
         ver_height,            // 实际高度
         format,                // 像素格式
         dma_fd,                // DMA-BUF fd（-1=不可用）
         data_vir,              // 虚拟地址（NULL=仅可通过fd访问）
         dma_size,              // 缓冲区大小
         frame_pts_us,           // 输入码流PTS（微秒）
         this->id,              // 解码器ID
         frame_hold_token);     // 帧生命周期令牌
```

---

### 3.2 MPP 编码器 (MppH264Encoder)

**文件**: [src/video/codec/mpp_encoder.cpp](src/video/codec/mpp_encoder.cpp)

#### 3.2.1 缓冲区组创建

```cpp
// 使用 DRM 缓冲区组，支持 dma-buf 导出
if (mpp_buffer_group_get_internal(&group_, MPP_BUFFER_TYPE_DRM) != MPP_OK ||
    mpp_buffer_get(group_, &frame_buffer_, frame_size) != MPP_OK) {
    // 错误处理
}
```

#### 3.2.2 获取输入缓冲区 FD

```cpp
// 获取输入帧缓冲区的 DMA 文件描述符
// mpp_buffer_get_fd：导出 DRM 缓冲区的 dma-buf 文件描述符
// 外部模块（如 RGA、DRM 显示）可通过该 fd 进行零拷贝硬件加速操作
int MppH264Encoder::inputFd() const {
    return frame_buffer_ ? mpp_buffer_get_fd(frame_buffer_) : -1;
}

// 获取输入帧缓冲区的虚拟地址
uint8_t* MppH264Encoder::inputData() const {
    return frame_buffer_ ? static_cast<uint8_t*>(mpp_buffer_get_ptr(frame_buffer_)) : nullptr;
}
```

#### 3.2.3 CPU Cache 同步

由于 DMA-BUF 缓冲区可能被 CPU 和硬件同时访问，需要同步 Cache 数据：

```cpp
// DMA-BUF 同步标志定义
constexpr std::uint64_t kDmaBufSyncRead = 1ULL << 0;
constexpr std::uint64_t kDmaBufSyncWrite = 2ULL << 0;
constexpr std::uint64_t kDmaBufSyncRw = kDmaBufSyncRead | kDmaBufSyncWrite;
constexpr std::uint64_t kDmaBufSyncStart = 0ULL << 2;  // 同步开始
constexpr std::uint64_t kDmaBufSyncEnd = 1ULL << 2;   // 同步结束

// 使用 ioctl 进行 CPU Cache 同步
bool syncDmaBufferForCpu(int fd, std::uint64_t flags, const char* phase) {
    if (fd < 0) return false;
    
    RkDmaBufSync sync{flags};
    if (::ioctl(fd, RK_DMA_BUF_IOCTL_SYNC, &sync) == 0) return true;
    
    // 错误处理...
}

// 在 CPU 访问前同步
bool MppH264Encoder::beginInputCpuAccess() {
    return frame_buffer_ &&
           syncDmaBufferForCpu(
               inputFd(), kDmaBufSyncStart | kDmaBufSyncRw, "begin");
}

// 在 CPU 访问后同步
bool MppH264Encoder::endInputCpuAccess() {
    return frame_buffer_ &&
           syncDmaBufferForCpu(
               inputFd(), kDmaBufSyncEnd | kDmaBufSyncRw, "end");
}
```

---

### 3.3 RGA 图像处理器 (RgaPreprocessor)

**文件**: [src/platform/rockchip/rga_dma_operations.cpp](src/platform/rockchip/rga_dma_operations.cpp)

RGA 是 Rockchip 芯片内置的硬件图形加速器，用于高效的图像格式转换和缩放操作。

#### 3.3.1 FD-to-FD Letterbox 模式

从解码器 DMA-BUF 读取源帧，执行缩放/旋转/颜色空间转换后，直接写入 RKNN 输入 DMA-BUF：

```cpp
bool RgaPreprocessor::processRgaFdToFdLetterbox(
    int src_fd,                    // 源 DMA-BUF fd（来自 MPP 解码器）
    int src_width, int src_height, // 源帧尺寸
    RgaPixelFormat src_format,     // 源格式（NV12/NV21/NV16）
    int dst_fd,                    // 目标 DMA-BUF fd（RKNN 输入缓冲）
    int dst_width, int dst_height, // 目标帧尺寸
    int resized_width,             // 缩放后内容宽度
    int resized_height,            // 缩放后内容高度
    int offset_x, int offset_y,   // Letterbox 偏移
    int rotation,                  // 旋转角度（0/90/180/270）
    RgaColorSpace color_space) {   // 颜色空间模式
    
    // 1. 导入源 DMA-BUF 到 RGA
    rga_buffer_handle_t src_handle = importbuffer_fd(src_fd, source_size);
    
    // 2. 导入目标 DMA-BUF 到 RGA
    rga_buffer_handle_t dst_handle = importbuffer_fd(dst_fd, target_size);
    
    // 3. 构建 RGA 缓冲区描述符
    rga_buffer_t rga_src = wrapbuffer_handle(
        src_handle, src_width, src_height,
        RK_FORMAT_YCbCr_420_SP,  // NV12 格式
        source_wstride, source_hstride);
    
    rga_buffer_t rga_dst = wrapbuffer_handle(
        dst_handle, dst_width, dst_height, RK_FORMAT_RGB_888,
        target_wstride, target_hstride);
    
    // 4. 设置颜色空间
    rga_src.color_space_mode = toRgaFullColorSpace(color_space);
    rga_dst.color_space_mode = IM_RGB_FULL;
    
    // 5. 执行 Letterbox 填充
    if (clear_padding) {
        imfill(rga_dst, full_target, padding_color, 1);
    }
    
    // 6. 执行 RGA 变换（缩放+旋转+颜色转换）
    int usage = IM_SYNC;
    if (rotation == 90) usage |= IM_HAL_TRANSFORM_ROT_90;
    else if (rotation == 180) usage |= IM_HAL_TRANSFORM_ROT_180;
    else if (rotation == 270) usage |= IM_HAL_TRANSFORM_ROT_270;
    
    status = improcess(rga_src, rga_dst, {},
                       source_rect, target_rect, {},
                       usage);
    
    // 7. 释放 RGA 句柄
    releasebuffer_handle(dst_handle);
    releasebuffer_handle(src_handle);
    
    return status == IM_STATUS_SUCCESS;
}
```

#### 3.3.2 多源 DMA-BUF 合成

支持多路源 DMA-BUF 合成到单一输出，用于马赛克画面拼接：

```cpp
bool RgaPreprocessor::composeDmaToFdNv12(
    const RgaDmaComposeTaskArray& tasks,  // 合成任务数组
    size_t task_count,                     // 任务数量
    int dst_fd, int dst_width, int dst_height,  // 目标 DMA-BUF
    ...) {
    
    // 1. 导入目标 DMA-BUF
    rga_buffer_handle_t dst_handle = importbuffer_fd(dst_fd, target_size);
    rga_buffer_t rga_dst = wrapbuffer_handle(
        dst_handle, dst_width, dst_height,
        RK_FORMAT_YCbCr_420_SP, target_wstride, target_hstride);
    
    // 2. 清空目标缓冲区
    imfill(rga_dst, full_target, 0x000000, 1);
    
    // 3. 开始 RGA 作业
    im_job_handle_t job = imbeginJob(0);
    
    // 4. 处理每个合成任务
    for (size_t i = 0; i < task_count; ++i) {
        // 导入源 DMA-BUF
        rga_buffer_handle_t src_handle = importbuffer_fd(tasks[i].src_fd, source_size);
        
        // 构建源缓冲区描述符
        rga_buffer_t rga_src = wrapbuffer_handle(src_handle, ...);
        
        // 添加到作业
        improcessTask(job, rga_src, rga_dst, {},
                      source_rect, target_rect, {},
                      nullptr, usage);
    }
    
    // 5. 批量执行作业
    status = imendJob(job, IM_SYNC, 0, nullptr);
    
    return status == IM_STATUS_SUCCESS;
}
```

---

## 4. 处理方法详解

### 4.1 缓冲区类型选择

| 缓冲区类型 | 适用场景 | 特点 |
|-----------|---------|------|
| `MPP_BUFFER_TYPE_DRM` | 解码器输出、编码器输入、RGA 处理 | 支持 DMA-BUF 导出，零拷贝 |
| `MPP_BUFFER_TYPE_NORMAL` | 仅 CPU 访问 | 不支持 DMA-BUF |

### 4.2 生命周期管理

```mermaid
stateDiagram-v2
    [*] --> Decoder: mpp_buffer_group_get_internal
    
    state Decoder {
        [*] --> Allocating: info-change
        Allocating --> Allocated: 分配帧缓冲区
        Allocated --> Using: 解码输出帧
        Using --> Allocated: 帧释放
    }
    
    Decoder --> RGA: mpp_buffer_get_fd() → importbuffer_fd()
    
    state RGA {
        [*] --> Importing: importbuffer_fd()
        Importing --> Processing: improcess()
        Processing --> Releasing: releasebuffer_handle()
    }
    
    RGA --> NPU: 零拷贝传递 fd
    RGA --> Encoder: mpp_buffer_get_fd()
    
    state Encoder {
        [*] --> InputReady: 设置帧缓冲区
        InputReady --> Encoding: encode_put_frame()
        Encoding --> InputReady: 帧释放
    }
    
    Encoder --> [*]: mpp_buffer_group_put()
```

### 4.3 Cache 同步策略

| 操作阶段 | 同步标志 | 说明 |
|---------|---------|------|
| CPU 写入前 | `kDmaBufSyncStart \| kDmaBufSyncWrite` | 将 CPU Cache 写回内存 |
| CPU 读取后 | `kDmaBufSyncEnd \| kDmaBufSyncRead` | 使 CPU Cache 无效，从内存读取 |
| CPU 读写后 | `kDmaBufSyncEnd \| kDmaBufSyncRw` | 双向同步 |

### 4.4 错误处理

```cpp
// DMA-BUF 操作可能返回的错误
enum class DmaBufError {
    InvalidFd,        // 无效的文件描述符
    ImportFailed,     // 导入 DMA-BUF 失败
    SyncFailed,       // Cache 同步失败
    ProcessFailed,    // RGA 处理失败
    Unsupported       // 平台不支持
};

// 常见错误处理
if (fd < 0) {
    // 降级到 CPU 拷贝路径
    return false;
}

if (ioctl(fd, RK_DMA_BUF_IOCTL_SYNC, &sync) != 0) {
    // 某些平台可能不支持，尝试降级
    if (errno == ENOTTY || errno == ENOSYS) {
        // 平台不支持，绕过同步
        return true;
    }
    return false;
}
```

---

## 5. 典型使用场景

### 场景 1: 解码 → RGA → NPU 推理

```cpp
// 1. 解码器输出帧（获取 fd）
void onDecodedFrame(..., int dma_fd, ...) {
    if (dma_fd < 0) return;
    
    // 2. RGA 缩放到 NPU 输入尺寸
    rga_.processRgaFdToFdLetterbox(
        dma_fd, src_w, src_h, NV12,
        npu_fd, target_w, target_h,
        resized_w, resized_h, offset_x, offset_y,
        0, RgaColorSpace::Bt601Limited);
    
    // 3. NPU 推理（直接使用 fd）
    rknn_input inputs[1];
    inputs[0].index = 0;
    inputs[0].type = RKNN_INPUT_TYPE_DMA;
    inputs[0].fmt = RKNN_INPUT_FORMAT_RGB888;
    inputs[0].fd = npu_fd;
    rknn_inputs_set(ctx, 0, inputs);
    
    rknn_run(ctx, nullptr);
}
```

### 场景 2: 解码 → RGA 合成 → 编码

```cpp
// 1. 准备多个源的 DMA-BUF fd
std::array<RgaDmaComposeTask, 6> tasks;
for (int i = 0; i < 6; ++i) {
    tasks[i].src_fd = source_fds[i];
    tasks[i].destination_rect = mosaic_positions[i];
    tasks[i].rotation = 0;
}

// 2. RGA 合成到目标缓冲区
rga_.composeDmaToFdNv12(tasks, 6, mosaic_fd, mosaic_w, mosaic_h, ...);

// 3. 编码器使用合成结果
encoder_.encode(pts, output, key_frame);
```

---

## 6. 性能优化建议

| 优化项 | 说明 |
|-------|------|
| **优先使用 FD** | 大分辨率（>1080p）场景下，优先使用 DMA-BUF fd 避免 CPU 拷贝 |
| **批量处理** | RGA 支持批量作业（imbeginJob/imendJob），可合并多个操作 |
| **同步最小化** | 仅在 CPU 访问时调用 Cache 同步，纯硬件路径可跳过 |
| **缓冲区复用** | 编码器预分配帧缓冲区，复用而非每帧分配 |
| **对齐要求** | 确保 stride/尺寸为 16/2 的倍数，满足 RGA 硬件要求 |

---

## 7. 调试方法

### 7.1 查看 DMA-BUF 导出

```bash
# 查看进程使用的 DMA-BUF 文件描述符
ls -la /proc/<pid>/fd | grep dmabuf

# 查看 DRM 缓冲区信息
cat /sys/kernel/debug/dri/0/state
```

### 7.2 性能追踪

```bash
# 跟踪 DMA-BUF 操作
perf record -g -e dma_fence:signaled ./your_app

# 查看 RGA 使用统计
cat /sys/kernel/debug/rga/usage
```

---

## 8. 相关文件索引

| 文件路径 | 功能描述 |
|---------|---------|
| [src/video/codec/mpp_decoder.cpp](src/video/codec/mpp_decoder.cpp) | MPP 解码器实现，DMA-BUF 导出 |
| [src/video/codec/mpp_encoder.cpp](src/video/codec/mpp_encoder.cpp) | MPP 编码器实现，DMA-BUF 导入 + Cache 同步 |
| [src/platform/rockchip/rga_dma_operations.cpp](src/platform/rockchip/rga_dma_operations.cpp) | RGA 零拷贝图像处理 |
| [include/video/codec/mpp_decoder.h](include/video/codec/mpp_decoder.h) | 解码器头文件，帧回调定义 |
| [include/video/codec/mpp_encoder.h](include/video/codec/mpp_encoder.h) | 编码器头文件 |
| [lib/mpp/include/mpp_buffer.h](lib/mpp/include/mpp_buffer.h) | MPP 缓冲区 API |

---

*文档版本: 1.0*  
*最后更新: 2026-07-29*
