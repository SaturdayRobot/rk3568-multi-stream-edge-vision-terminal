/**
 * @file mosaic_overlay_plan.h
 * @brief 马赛克合成叠加计划
 *
 * 定义视频马赛克合成的布局计划和检测框叠加逻辑。
 */

#pragma once

#include <array>
#include <cstddef>

#include <opencv2/core/mat.hpp>
#include <opencv2/core/types.hpp>

#include "video/core/frame_hub.h"

namespace pipeline {

/**
 * @brief 单个叠加项
 */
struct MosaicOverlayItem {
    FrameHub::FrameOverlay overlay;  // 帧叠加信息
    cv::Rect content;  // 内容区域（相对于合成画面）
    cv::Rect tile;     // 瓦片区域（单个源画面在合成中的位置）
    cv::Rect source;   // 源画面区域（原始画面中需要显示的区域）
};

/**
 * @brief 马赛克瓦片标签
 */
struct MosaicTileLabel {
    cv::Rect tile;  // 瓦片区域
    std::array<char, 24> text{};  // 标签文本（最多24字符）
    bool offline = false;  // 是否离线状态
};

/**
 * @brief 亮度通道叠加计划
 *
 * 管理马赛克合成画面中所有源流检测框的叠加位置和标签。
 */
struct MosaicLumaOverlayPlan {
    std::array<MosaicOverlayItem, kMosaicSourceCount> items{};  // 叠加项数组
    std::array<MosaicTileLabel, kMosaicSourceCount> labels{};  // 瓦片标签数组
    std::array<char, 256> status{};  // 状态文本
    size_t item_count = 0;  // 有效叠加项数量
    size_t label_count = 0;  // 有效标签数量

    void draw(cv::Mat& luma) const;  // 绘制到亮度平面
};

/**
 * @brief 在软件合成画布上绘制单路检测框
 *
 * 与亮度平面 OverlayPlan 共用同一过滤和去重规则。
 * @param canvas 目标画布
 * @param overlay 帧叠加信息
 * @param content 内容区域
 * @param tile 瓦片区域
 * @param source_roi 源画面 ROI
 */
void drawMosaicTileOverlay(
    cv::Mat& canvas,
    const FrameHub::FrameOverlay& overlay,
    const cv::Rect& content,
    const cv::Rect& tile,
    const cv::Rect& source_roi);

}  // namespace pipeline
