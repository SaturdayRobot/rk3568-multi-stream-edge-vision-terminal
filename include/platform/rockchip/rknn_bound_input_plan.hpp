#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "rknn_api.h"

namespace utils {

/**
 * Multiplies two unsigned sizes for tensor planning.
 *
 * The input planner treats every descriptor mismatch as a hard failure. A
 * wrapped byte count would make rknn_create_mem() allocate too little memory
 * and let the RGA/RKNN path write past the bound input buffer, so overflow and
 * zero-sized products both fail closed.
 */
inline bool checkedMultiplyU64(
        std::uint64_t left,
        std::uint64_t right,
        std::uint64_t& output) noexcept {
    if (left == 0 || right == 0 ||
        left > std::numeric_limits<std::uint64_t>::max() / right) {
        output = 0;
        return false;
    }
    output = left * right;
    return true;
}

/**
 * Fixed memory layout selected for the model input tensor bound by
 * rknn_set_io_mem().
 *
 * logical_bytes is the compact H*W*C tensor size used by the model contract.
 * required_bytes is the minimum bytes the frame writer may touch after RKNN
 * stride alignment is applied. allocation_bytes is the actual RKNN memory size
 * to allocate and bind; it must cover both logical and strided requirements.
 */
struct RknnBoundInputPlan {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t channels = 0;
    std::uint32_t width_stride = 0;
    std::uint32_t height_stride = 0;
    std::uint32_t logical_bytes = 0;
    std::uint32_t required_bytes = 0;
    std::uint32_t allocation_bytes = 0;
};

/**
 * 为 pass_through=0、UINT8/NHWC 的固定输入绑定计算一次性内存计划。
 *
 * 查询得到的 size 与 size_with_stride 都只作为容量事实使用；模型尺寸和
 * w_stride/h_stride 决定调用方实际会写入的最小字节数。任何不一致均 fail-closed。
 *
 * The caller still owns semantic checks such as tensor type/format. This helper
 * only reconciles the RKNN descriptor with the application image geometry and
 * returns a stable allocation plan for model initialization. The per-frame path
 * then reuses that bound memory instead of allocating or resizing it.
 */
inline bool makeRknnBoundInputPlan(
        const rknn_tensor_attr& attribute,
        int width,
        int height,
        int channels,
        RknnBoundInputPlan& output,
        std::size_t maximum_bytes = 128U * 1024U * 1024U) noexcept {
    output = {};
    if (width <= 0 || height <= 0 || channels <= 0 || maximum_bytes == 0) {
        return false;
    }

    const std::uint64_t width_stride = attribute.w_stride > 0
        ? attribute.w_stride : static_cast<std::uint32_t>(width);
    const std::uint64_t height_stride = attribute.h_stride > 0
        ? attribute.h_stride : static_cast<std::uint32_t>(height);
    if (width_stride < static_cast<std::uint64_t>(width) ||
        height_stride < static_cast<std::uint64_t>(height) ||
        width_stride > static_cast<std::uint64_t>(std::numeric_limits<int>::max()) ||
        height_stride > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
        return false;
    }

    std::uint64_t logical_pixels = 0;
    std::uint64_t logical = 0;
    std::uint64_t strided_pixels = 0;
    std::uint64_t required = 0;
    if (!checkedMultiplyU64(
            static_cast<std::uint64_t>(width),
            static_cast<std::uint64_t>(height),
            logical_pixels) ||
        !checkedMultiplyU64(
            logical_pixels, static_cast<std::uint64_t>(channels), logical) ||
        !checkedMultiplyU64(width_stride, height_stride, strided_pixels) ||
        !checkedMultiplyU64(
            strided_pixels, static_cast<std::uint64_t>(channels), required)) {
        return false;
    }

    // size 是无 stride 的逻辑容量；非零 size_with_stride 是带 stride 的容量。
    // 两者若同时存在必须单调不减，不能用 max() 掩盖损坏的 Runtime 描述。
    if (attribute.size == 0 || attribute.size < logical ||
        (attribute.size_with_stride > 0 &&
         (attribute.size_with_stride < attribute.size ||
          attribute.size_with_stride < required))) {
        return false;
    }
    const std::uint64_t allocation = attribute.size_with_stride > 0
        ? attribute.size_with_stride : attribute.size;
    const std::uint64_t descriptor_limit =
        std::numeric_limits<std::uint32_t>::max();
    if (logical == 0 || required == 0 || allocation == 0 ||
        logical > descriptor_limit || required > descriptor_limit ||
        width_stride > descriptor_limit || height_stride > descriptor_limit ||
        allocation > descriptor_limit || allocation > maximum_bytes ||
        allocation < logical || allocation < required) {
        return false;
    }

    output.width = static_cast<std::uint32_t>(width);
    output.height = static_cast<std::uint32_t>(height);
    output.channels = static_cast<std::uint32_t>(channels);
    output.width_stride = static_cast<std::uint32_t>(width_stride);
    output.height_stride = static_cast<std::uint32_t>(height_stride);
    output.logical_bytes = static_cast<std::uint32_t>(logical);
    output.required_bytes = static_cast<std::uint32_t>(required);
    output.allocation_bytes = static_cast<std::uint32_t>(allocation);
    return true;
}

}  // namespace utils
