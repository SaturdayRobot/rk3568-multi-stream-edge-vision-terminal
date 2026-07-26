#pragma once

#include <array>
#include <cstddef>

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include "pipeline/frame_hub.h"

namespace pipeline {

struct MosaicOverlayItem {
    FrameHub::FrameOverlay overlay;
    cv::Rect content;
    cv::Rect tile;
    cv::Rect source;
};

struct MosaicTileLabel {
    cv::Rect tile;
    std::array<char, 24> text{};
    bool offline = false;
};

struct MosaicLumaOverlayPlan {
    std::array<MosaicOverlayItem, kMosaicSourceCount> items{};
    std::array<MosaicTileLabel, kMosaicSourceCount> labels{};
    std::array<char, 256> status{};
    size_t item_count = 0;
    size_t label_count = 0;

    void draw(cv::Mat& luma) const;
};

}  // namespace pipeline
