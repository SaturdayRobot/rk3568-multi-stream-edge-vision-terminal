/**
 * @file rga_dma_operations.cpp
 * @brief Rockchip RGA 硬件加速器 DMA-BUF 操作实现
 *
 * RGA (Rockchip Graphics Accelerator) 是 RK3568 芯片内置的硬件图形加速器，
 * 用于高效的图像格式转换和缩放操作。本文件实现：
 *
 * 1. FD-to-FD Letterbox 模式：
 *    - 从解码器 DMA-BUF（NV12/NV21）读取源帧
 *    - 执行缩放 + 旋转 + 颜色空间转换
 *    - 直接写入 RKNN 输入 DMA-BUF（RGB888）
 *    - 零拷贝路径，减少 CPU 参与
 *
 * 2. DMA 合成操作：
 *    - 多路源 DMA-BUF 合成到单一输出
 *    - 支持独立的源/目标区域裁剪
 *    - 用于马赛克拼接画面合成
 *
 * 关键特性：
 * - 同步执行（IM_SYNC），阻塞直到完成
 * - 自动处理 stride 对齐要求
 * - 支持 0/90/180/270 度旋转
 * - 支持 BT.601/BT.709 色彩空间
 */

#include "platform/rockchip/rga_preprocessor.h"  // RGA 预处理器类定义

#include <array>                    // std::array 容器
#include <atomic>                   // std::atomic 原子操作
#include <cstdint>                  // 固定宽度整数类型
#include <iostream>                 // 标准错误输出
#include <limits>                   // 数值极限

#include "RgaUtils.h"               // RGA 工具函数（importbuffer_fd 等）
#include "im2d.h"                   // RGA 2D 图像处理 API
#include "rga.h"                    // RGA 底层定义

namespace pipeline {
namespace {

// ============================================================================
// toRgaFullColorSpace: 将颜色空间枚举转换为 RGA 内部常量
// @param color_space 颜色空间枚举值
// @return RGA 颜色空间模式常量
//
// 支持的色彩空间：
// - Bt601Full: BT.601 全范围（0-255）
// - Bt601Limited: BT.601 限制范围（16-235）
// - 其他: BT.709 限制范围（视频标准）
// ============================================================================
int toRgaFullColorSpace(RgaColorSpace color_space) {
    if (color_space == RgaColorSpace::Bt601Full) {
        return IM_YUV_BT601_FULL_RANGE;      // BT.601 全范围
    }
    if (color_space == RgaColorSpace::Bt601Limited) {
        return IM_YUV_BT601_LIMIT_RANGE;     // BT.601 限制范围
    }
    return IM_YUV_BT709_LIMIT_RANGE;         // BT.709 限制范围（默认）
}

}  // anonymous namespace

// ============================================================================
// RgaPreprocessor::processRgaFdToFdLetterbox: DMA-BUF 零拷贝 Letterbox 缩放
// @param src_fd 源 DMA-BUF 文件描述符（来自 MPP 解码器）
// @param src_width 源帧宽度（像素）
// @param src_height 源帧高度（像素）
// @param src_stride 源帧跨度（每行字节数，可能大于 width）
// @param src_height_stride 源帧高度跨度（行间距）
// @param src_buffer_size 源缓冲区大小（字节）
// @param src_format 源像素格式（仅支持 NV12/NV21/NV16）
// @param dst_fd 目标 DMA-BUF 文件描述符（RKNN 输入缓冲）
// @param dst_width 目标帧宽度
// @param dst_height 目标帧高度
// @param dst_stride 目标帧跨度
// @param dst_height_stride 目标帧高度跨度
// @param dst_buffer_size 目标缓冲区大小
// @param resized_width 缩放后内容宽度
// @param resized_height 缩放后内容高度
// @param offset_x 内容在目标帧中的 X 偏移（Letterbox 左边距）
// @param offset_y 内容在目标帧中的 Y 偏移（Letterbox 上边距）
// @param clear_padding 是否清除 Letterbox 填充区域
// @param padding_value 填充颜色值（0-255 灰度）
// @param rotation 旋转角度（0/90/180/270）
// @param color_space 颜色空间模式
// @return true=成功, false=失败
//
// Letterbox 模式说明：
// - 保持原始宽高比，将内容缩放后放入目标帧中心
// - 不足区域用 padding_value 填充（通常为黑色 0）
// - 支持旋转，可以在缩放的同时进行旋转
//
// 数据流：
// 解码器 DMA-BUF (NV12) → RGA → RKNN 输入 DMA-BUF (RGB888)
// ============================================================================
bool RgaPreprocessor::processRgaFdToFdLetterbox(
    int src_fd, int src_width, int src_height,         // 源 DMA-BUF 参数
    int src_stride, int src_height_stride,             // 源 stride 参数
    size_t src_buffer_size,                            // 源缓冲区大小
    RgaPixelFormat src_format,                         // 源格式（NV12/NV21/NV16）
    int dst_fd, int dst_width, int dst_height,         // 目标 DMA-BUF 参数
    int dst_stride, int dst_height_stride,             // 目标 stride 参数
    size_t dst_buffer_size,                            // 目标缓冲区大小
    int resized_width, int resized_height,             // 缩放后内容尺寸
    int offset_x, int offset_y,                        // Letterbox 偏移
    bool clear_padding,                                // 是否清除填充
    uint8_t padding_value,                             // 填充颜色
    int rotation,                                      // 旋转角度
    RgaColorSpace color_space) {                       // 颜色空间
    // ---- 1. RGA 运行时健康检查 ----
    if (!rgaRuntimeHealthy()) return false;

    // ---- 2. 参数合法性校验 ----
    // 支持的源格式：NV12/NV21（YUV420）或 NV16（YUV422）
    if ((src_format != RgaPixelFormat::NV12 &&
         src_format != RgaPixelFormat::NV21 &&
         src_format != RgaPixelFormat::NV16) ||
        config_.dst_format != RgaPixelFormat::RGB888 ||  // 目标必须为 RGB888
        dst_width != config_.target_width ||              // 尺寸必须匹配配置
        dst_height != config_.target_height ||
        src_width <= 0 || src_height <= 0 ||              // 尺寸必须为正
        dst_width <= 0 || dst_height <= 0 ||
        resized_width <= 0 || resized_height <= 0 ||      // 缩放尺寸必须为正
        offset_x < 0 || offset_y < 0 ||                   // 偏移必须非负
        offset_x + resized_width > dst_width ||           // 内容不能超出目标
        offset_y + resized_height > dst_height ||
        (rotation != 0 && rotation != 90 &&               // 仅支持特定旋转角度
         rotation != 180 && rotation != 270)) {
        return false;
    }

    // ---- 3. 计算有效 stride ----
    // stride 可能为 0（使用 width）或大于 width（存在对齐填充）
    const int source_wstride =
        src_stride > 0 ? src_stride : src_width;
    const int source_hstride =
        src_height_stride > 0 ? src_height_stride : src_height;
    const int target_wstride =
        dst_stride > 0 ? dst_stride : dst_width;
    const int target_hstride =
        dst_height_stride > 0 ? dst_height_stride : dst_height;

    // ---- 4. stride 和尺寸范围校验 ----
    // RGA 要求 stride >= width，且所有值必须为偶数（YUV 格式要求）
    if (source_wstride < src_width ||
        source_hstride < src_height ||
        target_wstride < dst_width ||
        target_hstride < dst_height ||
        (src_width & 1) != 0 ||                      // 宽度必须为偶数
        (src_height & 1) != 0 ||                     // 高度必须为偶数
        (source_wstride & 1) != 0 ||                 // stride 必须为偶数
        (source_hstride & 1) != 0 ||
        source_wstride > 8192 ||                     // RGA 最大 stride 限制
        source_hstride > 8192 ||
        target_wstride > 8192) {
        return false;
    }

    // ---- 5. 缓冲区大小校验 ----
    // 计算最小所需缓冲区大小
    const int64_t minimum_source_size =
        static_cast<int64_t>(source_wstride) *
        source_hstride *
        (src_format == RgaPixelFormat::NV16 ? 2 : 3) /   // NV16: 2 bytes/pixel
        (src_format == RgaPixelFormat::NV16 ? 1 : 2);    // NV12/NV21: 1.5 bytes/pixel
    const int64_t source_size = src_buffer_size > 0
        ? static_cast<int64_t>(src_buffer_size)
        : minimum_source_size;
    const int64_t minimum_target_size =
        static_cast<int64_t>(target_wstride) *
        target_hstride * 3;                           // RGB888: 3 bytes/pixel
    const int64_t target_size = dst_buffer_size > 0
        ? static_cast<int64_t>(dst_buffer_size)
        : minimum_target_size;
    // 校验缓冲区足够且不超过 int 范围（RGA API 限制）
    if (source_size < minimum_source_size ||
        target_size < minimum_target_size ||
        source_size > std::numeric_limits<int>::max() ||
        target_size > std::numeric_limits<int>::max()) {
        return false;
    }

    // ---- 6. 分配 RGA 作业 ----
    RgaSubmissionGuard rga_guard;                      // RAII 作业管理
    if (!rgaRuntimeHealthy()) return false;

    // ---- 7. 导入 DMA-BUF 到 RGA ----
    // 将文件描述符转换为 RGA 可用的句柄
    rga_buffer_handle_t src_handle =
        importbuffer_fd(src_fd, static_cast<int>(source_size));
    if (src_handle == 0) {
        std::cerr
            << "[RgaPreprocessor] import source DMA-BUF failed"
            << std::endl;
        return false;
    }
    rga_buffer_handle_t dst_handle =
        importbuffer_fd(dst_fd, static_cast<int>(target_size));
    if (dst_handle == 0) {
        releasebuffer_handle(src_handle);             // 清理已导入的句柄
        std::cerr
            << "[RgaPreprocessor] import RKNN input DMA-BUF failed"
            << std::endl;
        return false;
    }

    // ---- 8. 构建 RGA 缓冲区描述符 ----
    // 源缓冲区：YUV 格式
    rga_buffer_t rga_src = wrapbuffer_handle(
        src_handle, src_width, src_height,
        src_format == RgaPixelFormat::NV16
            ? RK_FORMAT_YCbCr_422_SP              // YUV422: 每像素 2 字节
            : src_format == RgaPixelFormat::NV21
                ? RK_FORMAT_YCrCb_420_SP          // NV21: YCrCb 顺序
                : RK_FORMAT_YCbCr_420_SP,         // NV12: YCbCr 顺序（最常用）
        source_wstride, source_hstride);
    // 目标缓冲区：RGB888
    rga_buffer_t rga_dst = wrapbuffer_handle(
        dst_handle, dst_width, dst_height, RK_FORMAT_RGB_888,
        target_wstride, target_hstride);
    // 设置颜色空间模式
    rga_src.color_space_mode = toRgaFullColorSpace(color_space);
    rga_dst.color_space_mode = IM_RGB_FULL;

    // ---- 9. Letterbox 填充 ----
    // 如果启用，先用填充色清空整个目标区域（Letterbox 背景）
    const im_rect full_target{0, 0, dst_width, dst_height};  // 整个目标区域
    const int padding_color =                          // 灰度填充色（R=0, G=0, B=0）
        (static_cast<int>(padding_value) << 16) |
        (static_cast<int>(padding_value) << 8) |
        static_cast<int>(padding_value);
    IM_STATUS status = clear_padding
        ? imfill(rga_dst, full_target, padding_color, 1)  // 填充背景
        : IM_STATUS_SUCCESS;

    // ---- 10. 执行 RGA 变换 ----
    if (status == IM_STATUS_SUCCESS) {
        const im_rect source_rect{0, 0, src_width, src_height};    // 源全区域
        const im_rect target_rect{                                // 目标内容区域（Letterbox）
            offset_x, offset_y, resized_width, resized_height};
        int usage = IM_SYNC;                                      // 同步执行模式
        // 添加旋转标志
        if (rotation == 90) usage |= IM_HAL_TRANSFORM_ROT_90;
        else if (rotation == 180) usage |= IM_HAL_TRANSFORM_ROT_180;
        else if (rotation == 270) usage |= IM_HAL_TRANSFORM_ROT_270;
        // 执行缩放 + 旋转 + 颜色空间转换
        status = improcess(
            rga_src, rga_dst, {},            // 源、目标缓冲区
            source_rect, target_rect, {},    // 源区域、目标区域
            usage);                          // 操作标志
    }

    // ---- 11. 释放资源 ----
    releasebuffer_handle(dst_handle);       // 释放目标句柄
    releasebuffer_handle(src_handle);       // 释放源句柄

    // ---- 12. 结果检查 ----
    if (status != IM_STATUS_SUCCESS) {
        std::cerr
            << "[RgaPreprocessor] FD-to-RKNN letterbox failed: "
            << imStrError(status) << std::endl;
        return false;
    }
    reportRgaResult(true);                   // 报告成功（用于统计）
    return true;
}

// ============================================================================
// RgaPreprocessor::composeDmaToFdNv12: 多源 DMA-BUF 合成到 NV12 输出
// @param tasks 合成任务数组（每个任务描述一个源及其放置位置）
// @param task_count 任务数量
// @param dst_fd 目标 DMA-BUF 文件描述符
// @param dst_width 目标宽度
// @param dst_height 目标高度
// @param dst_stride 目标跨度
// @param dst_height_stride 目标高度跨度
// @param dst_buffer_size 目标缓冲区大小
// @return true=成功, false=失败
//
// 合成模式说明：
// - 将多个源 DMA-BUF 区域拼接到单一目标画面
// - 每个源可以有不同的源区域裁剪和目标放置位置
// - 支持独立旋转，适用于多角度画面合成
// - 用于马赛克画面合成（6 路视频 → 1 路输出）
//
// 限制：
// - 目标格式必须为 NV12（YUV420）
// - 目标坐标必须 2 像素对齐（RGA 要求）
// ============================================================================
bool RgaPreprocessor::composeDmaToFdNv12(
    const RgaDmaComposeTaskArray& tasks,     // 合成任务数组
    size_t task_count,                        // 任务数量
    int dst_fd, int dst_width, int dst_height, // 目标 DMA-BUF 参数
    int dst_stride, int dst_height_stride,    // 目标 stride
    size_t dst_buffer_size) {                // 目标缓冲区大小
    // ---- 1. 基础参数检查 ----
    if (!initialized_ || !rga_available_ ||            // RGA 未初始化
        !rgaRuntimeHealthy() ||                         // RGA 运行时异常
        task_count == 0 || task_count > tasks.size() || // 无效任务数
        dst_fd < 0 || dst_width <= 0 || dst_height <= 0) {
        return false;
    }

    // ---- 2. 计算 stride 和大小 ----
    const int target_wstride =
        dst_stride > 0 ? dst_stride : dst_width;
    const int target_hstride =
        dst_height_stride > 0 ? dst_height_stride : dst_height;
    const int64_t minimum_target_size =
        static_cast<int64_t>(target_wstride) *
        target_hstride * 3 / 2;               // NV12: 1.5 bytes/pixel
    const int64_t target_size = dst_buffer_size > 0
        ? static_cast<int64_t>(dst_buffer_size)
        : minimum_target_size;

    // ---- 3. 目标参数校验 ----
    if (target_wstride < dst_width ||
        target_hstride < dst_height ||
        (target_wstride & 1) ||               // stride 必须偶数
        (target_hstride & 1) ||
        target_size < minimum_target_size ||
        target_size > std::numeric_limits<int>::max()) {
        return false;
    }

    // ---- 4. 分配 RGA 作业 ----
    RgaSubmissionGuard rga_guard;
    if (!rgaRuntimeHealthy()) return false;

    // ---- 5. 导入目标 DMA-BUF ----
    rga_buffer_handle_t dst_handle =
        importbuffer_fd(dst_fd, static_cast<int>(target_size));
    if (dst_handle == 0) return false;
    rga_buffer_t rga_dst = wrapbuffer_handle(
        dst_handle, dst_width, dst_height,
        RK_FORMAT_YCbCr_420_SP,                // NV12 格式
        target_wstride, target_hstride);
    rga_dst.color_space_mode = IM_YUV_BT709_LIMIT_RANGE;  // BT.709 色彩空间

    // ---- 6. 清空目标缓冲区 ----
    const im_rect full_target{0, 0, dst_width, dst_height};
    const IM_STATUS clear_status =
        imfill(rga_dst, full_target, 0x000000, 1);  // 黑色填充
    if (clear_status != IM_STATUS_SUCCESS) {
        releasebuffer_handle(dst_handle);
        return false;
    }

    // ---- 7. 准备作业内存 ----
    // 使用栈上数组避免动态内存分配
    std::array<rga_buffer_handle_t, kMaxRgaDmaComposeTasks> source_handles{};
    std::array<rga_buffer_t, kMaxRgaDmaComposeTasks> source_buffers{};
    std::array<im_rect, kMaxRgaDmaComposeTasks> source_rects{};
    std::array<im_rect, kMaxRgaDmaComposeTasks> target_rects{};
    std::array<int, kMaxRgaDmaComposeTasks> usages{};
    size_t imported_count = 0;

    // RAII 清理函数
    auto release_handles = [&]() {
        for (size_t i = 0; i < imported_count; ++i) {
            if (source_handles[i] != 0) {
                releasebuffer_handle(source_handles[i]);
            }
        }
        releasebuffer_handle(dst_handle);
    };

    // ---- 8. 开始 RGA 作业 ----
    im_job_handle_t job = imbeginJob(0);
    if (job == 0) {
        release_handles();
        return false;
    }

    // ---- 9. 处理每个合成任务 ----
    bool inputs_ok = true;                    // 输入参数检查
    bool task_api_ok = true;                  // 作业 API 调用检查

    for (size_t task_index = 0;
         task_index < task_count; ++task_index) {
        const auto& task = tasks[task_index]; // 当前任务

        // 计算源 stride
        const int source_wstride =
            task.src_width_stride > 0
                ? task.src_width_stride
                : task.src_width;
        const int source_hstride =
            task.src_height_stride > 0
                ? task.src_height_stride
                : task.src_height;

        // 计算源缓冲区大小
        const int64_t minimum_source_size =
            static_cast<int64_t>(source_wstride) *
            source_hstride *
            (task.src_format == RgaPixelFormat::NV16 ? 2 : 3) /
            (task.src_format == RgaPixelFormat::NV16 ? 1 : 2);
        const int64_t source_size =
            task.src_buffer_size > 0
                ? static_cast<int64_t>(task.src_buffer_size)
                : minimum_source_size;

        // 区域边界检查
        const cv::Rect source_bounds(0, 0, task.src_width, task.src_height);
        const cv::Rect target_bounds(0, 0, dst_width, dst_height);
        const bool rotation_valid =
            task.rotation == 0 || task.rotation == 90 ||
            task.rotation == 180 || task.rotation == 270;

        // ---- 输入参数校验 ----
        if (task.src_fd < 0 || !task.lease ||                  // FD/租约无效
            task.src_width <= 0 || task.src_height <= 0 ||     // 尺寸无效
            source_wstride < task.src_width ||
            source_hstride < task.src_height ||
            source_size < minimum_source_size ||               // 缓冲区太小
            source_size > std::numeric_limits<int>::max() ||   // 缓冲区太大
            !rotation_valid ||                                 // 旋转角度无效
            task.source_rect.area() <= 0 ||                    // 源区域为空
            (task.source_rect & source_bounds) != task.source_rect ||  // 源区域越界
            task.destination_rect.area() <= 0 ||               // 目标区域为空
            (task.destination_rect & target_bounds) != task.destination_rect ||  // 目标区域越界
            (task.destination_rect.x & 1) ||                   // 坐标必须 2 对齐
            (task.destination_rect.y & 1) ||
            (task.destination_rect.width & 1) ||
            (task.destination_rect.height & 1)) {
            inputs_ok = false;
            break;
        }

        // ---- 导入源 DMA-BUF ----
        const int source_format =
            task.src_format == RgaPixelFormat::NV21
                ? RK_FORMAT_YCrCb_420_SP
                : task.src_format == RgaPixelFormat::NV16
                    ? RK_FORMAT_YCbCr_422_SP
                    : RK_FORMAT_YCbCr_420_SP;
        rga_buffer_handle_t src_handle = importbuffer_fd(
            task.src_fd, static_cast<int>(source_size));
        if (src_handle == 0) {
            inputs_ok = false;
            break;
        }
        source_handles[imported_count] = src_handle;

        // 构建源缓冲区描述符
        rga_buffer_t rga_src = wrapbuffer_handle(
            src_handle,
            task.src_width, task.src_height, source_format,
            source_wstride, source_hstride);
        rga_src.color_space_mode =
            toRgaFullColorSpace(task.color_space);

        // 计算操作标志
        int usage = IM_SYNC;
        if (task.rotation == 90) {
            usage |= IM_HAL_TRANSFORM_ROT_90;
        } else if (task.rotation == 180) {
            usage |= IM_HAL_TRANSFORM_ROT_180;
        } else if (task.rotation == 270) {
            usage |= IM_HAL_TRANSFORM_ROT_270;
        }

        // 记录区域信息
        const im_rect source_rect{
            task.source_rect.x,
            task.source_rect.y,
            task.source_rect.width,
            task.source_rect.height};
        const im_rect target_rect{
            task.destination_rect.x,
            task.destination_rect.y,
            task.destination_rect.width,
            task.destination_rect.height};
        source_buffers[imported_count] = rga_src;
        source_rects[imported_count] = source_rect;
        target_rects[imported_count] = target_rect;
        usages[imported_count] = usage;
        ++imported_count;

        // 添加到作业（批量处理模式）
        if (task_api_ok &&
            improcessTask(
                job, rga_src, rga_dst, {},
                source_rect, target_rect, {},
                nullptr, usage) != IM_STATUS_SUCCESS) {
            task_api_ok = false;
        }
    }

    // ---- 10. 执行作业 ----
    IM_STATUS status = IM_STATUS_FAILED;
    if (inputs_ok && task_api_ok) {
        // 批量执行
        status = imendJob(job, IM_SYNC, 0, nullptr);
    } else {
        imcancelJob(job);                    // 取消失败的作业
    }

    // ---- 11. 降级处理：如果批量失败，尝试逐个执行 ----
    if (inputs_ok &&
        status != IM_STATUS_SUCCESS &&
        imported_count == task_count) {
        status = IM_STATUS_SUCCESS;
        for (size_t i = 0; i < imported_count; ++i) {
            const IM_STATUS one = improcess(
                source_buffers[i], rga_dst, {},
                source_rects[i], target_rects[i], {},
                usages[i]);
            if (one != IM_STATUS_SUCCESS) {
                status = one;                // 记录失败状态
                break;
            }
        }
    }

    // ---- 12. 清理并返回 ----
    release_handles();
    if (!inputs_ok || status != IM_STATUS_SUCCESS) {
        // 限流错误日志（避免刷屏）
        static std::atomic<uint64_t> failure_count{0};
        const uint64_t count = failure_count.fetch_add(
            1, std::memory_order_relaxed) + 1;
        if (count == 1 || count % 100 == 0) {  // 首次或每 100 次打印一次
            std::cerr
                << "[RgaPreprocessor] direct DMA mosaic failed: "
                << imStrError(status)
                << " count=" << count << std::endl;
        }
        return false;
    }
    reportRgaResult(true);
    return true;
}

}  // namespace pipeline
