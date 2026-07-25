#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace pipeline {

inline constexpr std::size_t kStreamCount = 6;
inline constexpr std::size_t kExternalRtspStreamCount = 5;
inline constexpr std::size_t kInferencePolicyCount = 2;

enum class StreamId : std::uint8_t {
    Invalid = 0,
    Camera1 = 1,
    Camera2 = 2,
    Camera3 = 3,
    Camera4 = 4,
    Camera5 = 5,
    Imx415 = 6,
};

enum class InferencePolicy : std::uint8_t {
    ExternalRtsp = 0,
    Imx415 = 1,
};

constexpr std::uint8_t stableStreamValue(StreamId stream_id) {
    return static_cast<std::uint8_t>(stream_id);
}

constexpr bool isValidStreamId(StreamId stream_id) {
    const auto value = stableStreamValue(stream_id);
    return value >= stableStreamValue(StreamId::Camera1) &&
           value <= stableStreamValue(StreamId::Imx415);
}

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

constexpr std::optional<StreamId> streamIdFromExternalIndex(std::size_t index) {
    if (index >= kExternalRtspStreamCount) return std::nullopt;
    return streamIdFromStableValue(index + 1);
}

constexpr std::optional<std::size_t> streamIndex(StreamId stream_id) {
    if (!isValidStreamId(stream_id)) return std::nullopt;
    return static_cast<std::size_t>(stableStreamValue(stream_id) - 1);
}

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

constexpr std::optional<std::size_t> inferencePolicyIndex(StreamId stream_id) {
    const auto policy = inferencePolicyForStream(stream_id);
    if (!policy) return std::nullopt;
    return static_cast<std::size_t>(*policy);
}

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
