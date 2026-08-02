/**
 * @file stream_identity.h
 * @brief 流标识与策略定义
 *
 * 定义 6 路视频流的标识符、推理策略转换及辅助函数。
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace pipeline {

inline constexpr std::size_t kStreamCount = 6;           // 总流数量
inline constexpr std::size_t kExternalRtspStreamCount = 5;  // 外部 RTSP 流数量（Camera1-5）
inline constexpr std::size_t kInferencePolicyCount = 2;   // 推理策略数量

enum class StreamId : std::uint8_t {
    Invalid = 0,    // 无效流
    Camera1 = 1,   // 外部 RTSP 流 1
    Camera2 = 2,   // 外部 RTSP 流 2
    Camera3 = 3,   // 外部 RTSP 流 3
    Camera4 = 4,   // 外部 RTSP 流 4
    Camera5 = 5,   // 外部 RTSP 流 5
    Imx415 = 6,    // IMX415 本地相机流
};

enum class InferencePolicy : std::uint8_t {
    ExternalRtsp = 0,  // 外部 RTSP 流推理策略
    Imx415 = 1,       // IMX415 本地流推理策略
};

/**
 * @brief 获取流的稳定整数值
 * @param stream_id 流标识
 * @return 稳定的整数值（用于序列化/持久化）
 */
constexpr std::uint8_t stableStreamValue(StreamId stream_id) {
    return static_cast<std::uint8_t>(stream_id);
}

/**
 * @brief 检查流标识是否有效
 * @param stream_id 流标识
 * @return true: 有效; false: 无效
 */
constexpr bool isValidStreamId(StreamId stream_id) {
    const auto value = stableStreamValue(stream_id);
    return value >= stableStreamValue(StreamId::Camera1) &&
           value <= stableStreamValue(StreamId::Imx415);
}

/**
 * @brief 从稳定整数值转换为流标识
 * @param value 稳定的整数值
 * @return 流标识，无效时返回 std::nullopt
 */
constexpr std::optional<StreamId> streamIdFromStableValue(std::uint64_t value) {
    switch (value) {
        case 1: return StreamId::Camera1;
        case 2: return StreamId::Camera2;
        case 3: return StreamId::Camera3;
        case 4: return StreamId::Camera4;
        case 5: return StreamId::Camera5;
        case 6: return StreamId::Imx415;
        default: return std::nullopt;
    }
}

/**
 * @brief 从外部索引转换为流标识
 * @param index 外部索引 [0, kExternalRtspStreamCount)
 * @return 流标识，索引越界时返回 std::nullopt
 */
constexpr std::optional<StreamId> streamIdFromExternalIndex(std::size_t index) {
    if (index >= kExternalRtspStreamCount) return std::nullopt;
    return streamIdFromStableValue(index + 1);
}

/**
 * @brief 获取流的数组索引
 * @param stream_id 流标识
 * @return 数组索引 [0, kStreamCount)，无效时返回 std::nullopt
 */
constexpr std::optional<std::size_t> streamIndex(StreamId stream_id) {
    if (!isValidStreamId(stream_id)) return std::nullopt;
    return static_cast<std::size_t>(stableStreamValue(stream_id) - 1);
}

/**
 * @brief 获取流对应的推理策略
 * @param stream_id 流标识
 * @return 推理策略，无效时返回 std::nullopt
 */
constexpr std::optional<InferencePolicy> inferencePolicyForStream(StreamId stream_id) {
    switch (stream_id) {
        case StreamId::Camera1:
        case StreamId::Camera2:
        case StreamId::Camera3:
        case StreamId::Camera4:
        case StreamId::Camera5:
            return InferencePolicy::ExternalRtsp;
        case StreamId::Imx415:
            return InferencePolicy::Imx415;
        case StreamId::Invalid:
        default:
            return std::nullopt;
    }
}

/**
 * @brief 获取推理策略的数组索引
 * @param stream_id 流标识
 * @return 策略索引 [0, kInferencePolicyCount)，无效时返回 std::nullopt
 */
constexpr std::optional<std::size_t> inferencePolicyIndex(StreamId stream_id) {
    const auto policy = inferencePolicyForStream(stream_id);
    if (!policy) return std::nullopt;
    return static_cast<std::size_t>(*policy);
}

/**
 * @brief 获取流的字符串名称
 * @param stream_id 流标识
 * @return 流的字符串名称
 */
constexpr std::string_view streamName(StreamId stream_id) {
    switch (stream_id) {
        case StreamId::Camera1: return "camera1";
        case StreamId::Camera2: return "camera2";
        case StreamId::Camera3: return "camera3";
        case StreamId::Camera4: return "camera4";
        case StreamId::Camera5: return "camera5";
        case StreamId::Imx415: return "imx415";
        case StreamId::Invalid:
        default:
            return "invalid";
    }
}

static_assert(stableStreamValue(StreamId::Invalid) == 0);
static_assert(stableStreamValue(StreamId::Camera1) == 1);
static_assert(stableStreamValue(StreamId::Camera5) == 5);
static_assert(stableStreamValue(StreamId::Imx415) == 6);
static_assert(kStreamCount == 6);

}  // namespace pipeline
