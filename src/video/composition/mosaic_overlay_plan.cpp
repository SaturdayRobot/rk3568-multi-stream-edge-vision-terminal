/**
 * @file mosaic_overlay_plan.cpp
 * @brief 马赛克拼接画面 OSD 叠加实现
 *
 * 负责在拼接画面上绘制检测框、标签、状态信息：
 * - 检测框绘制（Person/PPE/安全帽/安全服）
 * - 标签文本（带背景色）
 * - 分割线（2x3 网格）
 * - 状态栏信息
 *
 * 检测过滤规则：
 * - 只绘制 Person(class_id=0) 和安全装备（helmet/safety-suit）
 * - 过滤无效框（面积为0、坐标非法）
 * - 去重：相同区域的重复检测框只保留一个
 */

#include "video/composition/mosaic_overlay_plan.h"

#include <algorithm>                    // std::max, std::min, std::clamp, std::sort
#include <array>                       // std::array 容器
#include <cctype>                      // std::isspace, std::tolower
#include <cmath>                       // std::isfinite
#include <cstdio>                     // std::snprintf
#include <cstring>                    // std::strncmp

#include <opencv2/imgproc.hpp>         // OpenCV 绘图函数

#include "inference/postprocess/detection_stabilizer.h"  // 检测稳定化（未使用，保留接口）

namespace pipeline {
namespace {

// ============================================================================
// normalizedDetectionName: 归一化检测名称（去除空格、转小写）
// @param raw_name 原始检测名称
// @return 归一化后的名称（固定长度数组，不足补零）
//
// 用于不区分大小写和空格比较检测名称
// ============================================================================
std::array<char, OBJ_NAME_MAX_SIZE> normalizedDetectionName(
    const char* raw_name) {
    std::array<char, OBJ_NAME_MAX_SIZE> normalized{};  // 初始化为空
    if (!raw_name) return normalized;                  // 空指针返回空数组

    size_t out = 0;                                  // 输出位置指针
    for (size_t i = 0;
         i < OBJ_NAME_MAX_SIZE && raw_name[i] != '\0'; ++i) {
        const auto ch = static_cast<unsigned char>(raw_name[i]);
        if (std::isspace(ch)) continue;              // 跳过空白字符
        if (out + 1 >= normalized.size()) break;     // 防止溢出
        normalized[out++] = static_cast<char>(std::tolower(ch));  // 转为小写
    }
    normalized[out] = '\0';                           // 添加字符串结束符
    return normalized;
}

// ============================================================================
// normalizedEquals: 归一化名称比较
// @param value 归一化后的名称数组
// @param expected 期望的名称字符串
// @return true=匹配, false=不匹配
// ============================================================================
bool normalizedEquals(
    const std::array<char, OBJ_NAME_MAX_SIZE>& value,
    const char* expected) {
    return std::strncmp(value.data(), expected, value.size()) == 0;  // 逐字节比较
}

// ============================================================================
// isDrawableDetection: 判断检测结果是否应该绘制到画面
// @param group_index 模型槽位索引（0=Coco, 2=PPE）
// @param item 单个检测结果
// @return true=应该绘制, false=应该跳过
//
// 绘制条件：
// - 不被忽略（detection_label_is_ignored）
// - 置信度有效且大于0
// - 边界框坐标有效（right > left, bottom > top）
// - Coco 模型：只绘制 class_id=0 (person)
// - PPE 模型：只绘制 class_id=10 (helmet) 或 class_id=15 (safety-suit)
// ============================================================================
bool isDrawableDetection(
    size_t group_index,                            // 模型槽位索引
    const detect_result_t& item) {               // 检测结果
    // ---- 基础过滤 ----
    if (detection_label_is_ignored(item.name) ||  // 标签被标记为忽略
        !std::isfinite(item.prop) ||              // 置信度无效（非有限数）
        item.prop <= 0.0F ||                       // 置信度小于等于0
        item.box.right <= item.box.left ||         // 宽度为0或负数
        item.box.bottom <= item.box.top) {         // 高度为0或负数
        return false;
    }

    const auto normalized = normalizedDetectionName(item.name);  // 归一化名称

    // ---- Coco 模型：只绘制 Person ----
    if (group_index == static_cast<size_t>(InferenceModelId::Coco)) {
        return item.class_id == 0 &&                           // class_id=0 为 person
               normalizedEquals(normalized, "person");          // 名称为 person
    }

    // ---- PPE 模型：只绘制安全帽和安全服 ----
    if (group_index == static_cast<size_t>(InferenceModelId::Ppe)) {
        return (item.class_id == 10 &&
                normalizedEquals(normalized, "helmet")) ||     // 安全帽
               (item.class_id == 15 &&
                normalizedEquals(normalized, "safety-suit"));   // 安全服
    }

    return false;                                             // 其他模型不绘制
}

// ============================================================================
// detectionArea: 计算检测框面积
// @param box 边界框
// @return 面积（像素数）
// ============================================================================
float detectionArea(const BOX_RECT& box) {
    const int width = std::max(0, box.right - box.left);   // 宽度（防止负数）
    const int height = std::max(0, box.bottom - box.top);  // 高度（防止负数）
    return static_cast<float>(width) * static_cast<float>(height);  // 面积
}

// ============================================================================
// detectionIntersectionArea: 计算两个检测框的交集面积
// @param a 第一个边界框
// @param b 第二个边界框
// @return 交集面积，无交集返回0
// ============================================================================
float detectionIntersectionArea(
    const BOX_RECT& a, const BOX_RECT& b) {
    const int left = std::max(a.left, b.left);      // 交集左边
    const int top = std::max(a.top, b.top);       // 交集上边
    const int right = std::min(a.right, b.right); // 交集右边
    const int bottom = std::min(a.bottom, b.bottom);  // 交集下边
    if (right <= left || bottom <= top) return 0.0F;  // 无交集
    return static_cast<float>(right - left) *
           static_cast<float>(bottom - top);           // 返回交集面积
}

// ============================================================================
// isDuplicateOverlayDetection: 判断是否为重复检测（用于去重）
// @param candidate 候选检测结果
// @param accepted 已接受的检测结果
// @return true=重复, false=不重复
//
// 去重逻辑：
// - 不同类别：IoU >= 0.90 才视为重复
// - 相同类别：IoU >= 0.35 或 包含率 >= 0.78 视为重复
// ============================================================================
bool isDuplicateOverlayDetection(
    const detect_result_t& candidate,             // 候选检测
    const detect_result_t& accepted) {           // 已接受检测
    const float overlap = detectionIou(candidate.box, accepted.box);  // IoU 计算
    const bool same_identity =
        candidate.class_id == accepted.class_id ||    // 类别相同
        std::strncmp(
            candidate.name, accepted.name, OBJ_NAME_MAX_SIZE) == 0;  // 名称相同
    if (!same_identity) return overlap >= 0.90F;   // 不同类别需高 IoU

    // 相同类别：检查重叠或包含关系
    const float smaller_area = std::min(
        detectionArea(candidate.box), detectionArea(accepted.box));  // 较小面积
    const float contained =
        smaller_area > 0.0F
            ? detectionIntersectionArea(
                  candidate.box, accepted.box) / smaller_area  // 包含率
            : 0.0F;
    return overlap >= 0.35F || contained >= 0.78F;  // IoU 或包含率阈值
}

}  // anonymous namespace

// ============================================================================
// drawMosaicTileOverlay: 绘制单个马赛克格子中的检测框和标签
// @param canvas 画布（灰度或彩色）
// @param overlay 检测结果叠加数据
// @param content 内容区域（相对于画布）
// @param tile 格子区域（相对于画布）
// @param source 源 ROI（原始帧中的感兴趣区域）
//
// 绘制流程：
// 1. 收集可绘制的候选检测
// 2. 按置信度排序
// 3. 去重（移除重叠的重复检测）
// 4. 绘制边界框（带角标装饰）
// 5. 绘制标签文本（带背景）
// ============================================================================
void drawMosaicTileOverlay(
    cv::Mat& canvas,                             // 画布图像
    const FrameHub::FrameOverlay& overlay,      // 检测叠加数据
    const cv::Rect& content,                     // 内容区域
    const cv::Rect& tile,                        // 格子区域
    const cv::Rect& source) {                  // 源 ROI
    if (content.width <= 0 || content.height <= 0) return;  // 无效区域

    // ---- 基础参数计算 ----
    const bool fast_luma = canvas.channels() == 1;  // 灰度图使用快速绘制
    const int line_type = fast_luma ? cv::LINE_8 : cv::LINE_AA;  // 线条类型
    // 缩放系数：将源坐标映射到内容区域
    const double sx = static_cast<double>(content.width) /
        std::max(1, source.width);
    const double sy = static_cast<double>(content.height) /
        std::max(1, source.height);

    // 检测框颜色（每个模型槽位一个颜色）
    const std::array<cv::Scalar, kMaxInferenceModels> colors{{
        {180, 190, 55},    // 槽位0: 黄色（Person）
        {70, 155, 235},    // 槽位1: 蓝色（Fire）
        {205, 105, 160},   // 槽位2: 粉色（PPE）
        {180, 190, 55},    // 槽位3: 黄色（备用）
    }};

    // 动态计算绘制参数（根据画布分辨率自适应）
    const int box_thickness = std::clamp(canvas.cols / 900, 2, 3);  // 框线宽度
    constexpr int text_thickness = 1;                               // 文本线宽
    const double font_scale =
        std::clamp(canvas.cols / 2200.0, 0.45, 0.8);             // 字体大小

    if (!overlay.detections_valid) return;    // 检测数据无效，跳过

    // ---- 第一步：收集候选检测 ----
    struct Candidate {
        const detect_result_t* item = nullptr;  // 检测结果指针
        size_t group_index = 0;                // 模型槽位索引
    };
    constexpr size_t kMaxOverlayCandidates =
        kMaxInferenceModels * OBJ_NUMB_MAX_SIZE;  // 最大候选数
    std::array<Candidate, kMaxOverlayCandidates> candidates{};
    size_t candidate_count = 0;

    for (size_t group_index = 0;
         group_index < overlay.detections.size(); ++group_index) {
        const auto& group = overlay.detections[group_index];  // 每组检测结果
        const int result_count =
            std::clamp(group.count, 0, OBJ_NUMB_MAX_SIZE);    // 有效检测数
        for (int i = 0; i < result_count; ++i) {
            if (!isDrawableDetection(
                    group_index, group.results[i])) {          // 检查是否可绘制
                continue;
            }
            if (candidate_count >= candidates.size()) break;   // 防止溢出
            candidates[candidate_count++] =
                Candidate{&group.results[i], group_index};      // 添加候选
        }
    }

    // 按置信度降序排序
    std::sort(
        candidates.begin(), candidates.begin() + candidate_count,
        [](const Candidate& a, const Candidate& b) {
            return a.item->prop > b.item->prop;  // 置信度高的排前面
        });

    // ---- 第二步：去重 ----
    std::array<Candidate, kMaxOverlayCandidates> kept{};
    size_t kept_count = 0;
    for (size_t candidate_index = 0;
         candidate_index < candidate_count; ++candidate_index) {
        const Candidate& candidate = candidates[candidate_index];
        bool duplicate = false;                   // 是否为重复
        for (size_t kept_index = 0;
             kept_index < kept_count; ++kept_index) {
            if (isDuplicateOverlayDetection(
                    *candidate.item, *kept[kept_index].item)) {
                duplicate = true;                 // 与已有检测重复
                break;
            }
        }
        if (!duplicate) kept[kept_count++] = candidate;  // 保留非重复检测
    }

    // ---- 第三步：绘制检测框和标签 ----
    std::array<cv::Rect, kMaxOverlayCandidates> used_labels{};  // 已用标签区域
    size_t used_label_count = 0;

    for (size_t kept_index = 0;
         kept_index < kept_count; ++kept_index) {
        const Candidate& candidate = kept[kept_index];
        const auto& item = *candidate.item;     // 检测结果

        if (!isDrawableDetection(candidate.group_index, item)) continue;  // 再次检查

        // ---- 计算绘制坐标（缩放 + 偏移）----
        int left = content.x + static_cast<int>(
            std::lround((item.box.left - source.x) * sx));
        int top = content.y + static_cast<int>(
            std::lround((item.box.top - source.y) * sy));
        int right = content.x + static_cast<int>(
            std::lround((item.box.right - source.x) * sx));
        int bottom = content.y + static_cast<int>(
            std::lround((item.box.bottom - source.y) * sy));

        // 限制在内容区域内
        left = std::clamp(left, content.x, content.x + content.width - 1);
        right = std::clamp(right, content.x, content.x + content.width - 1);
        top = std::clamp(top, content.y, content.y + content.height - 1);
        bottom = std::clamp(bottom, content.y, content.y + content.height - 1);
        if (right <= left || bottom <= top) continue;  // 无效框

        // ---- 绘制边界框 ----
        const cv::Scalar color = colors[candidate.group_index];  // 获取颜色
        cv::rectangle(
            canvas, {left, top}, {right, bottom}, color,
            box_thickness, line_type);

        // 绘制角标装饰（仅彩色图）
        if (!fast_luma) {
            const int corner = std::clamp(
                std::min(right - left, bottom - top) / 7, 10, 24);  // 角标大小
            const int accent = std::min(4, box_thickness + 1);       // 角标线宽
            // 左上角
            cv::line(canvas, {left, top}, {left + corner, top}, color, accent, line_type);
            cv::line(canvas, {left, top}, {left, top + corner}, color, accent, line_type);
            // 右上角
            cv::line(canvas, {right, top}, {right - corner, top}, color, accent, line_type);
            cv::line(canvas, {right, top}, {right, top + corner}, color, accent, line_type);
            // 左下角
            cv::line(canvas, {left, bottom}, {left + corner, bottom}, color, accent, line_type);
            cv::line(canvas, {left, bottom}, {left, bottom - corner}, color, accent, line_type);
            // 右下角
            cv::line(canvas, {right, bottom}, {right - corner, bottom}, color, accent, line_type);
            cv::line(canvas, {right, bottom}, {right, bottom - corner}, color, accent, line_type);
        }

        // ---- 绘制标签文本 ----
        char label[64];
        std::snprintf(
            label, sizeof(label), "%s %.0f%%",
            item.name, item.prop * 100.0F);  // 格式化标签：名称 + 置信度%
        int baseline = 0;
        const cv::Size text = cv::getTextSize(
            label, cv::FONT_HERSHEY_SIMPLEX,
            font_scale, text_thickness, &baseline);  // 获取文本尺寸

        // 计算标签位置（优先上方，其次下方）
        const int label_x = std::clamp(
            left, tile.x, tile.x + tile.width - text.width - 8);
        int label_top = top - text.height - baseline - 8;  // 默认在框上方
        if (label_top < tile.y + 40) {                    // 上方空间不足
            label_top = std::min(
                bottom + 2,                              // 移到框下方
                tile.y + tile.height - text.height - baseline - 8);
        }

        // 标签背景区域
        cv::Rect background(
            label_x, label_top,
            std::min(
                text.width + 8,
                tile.x + tile.width - label_x),
            text.height + baseline + 8);

        // 避免标签重叠（最多尝试6次调整位置）
        for (int attempt = 0; attempt < 6; ++attempt) {
            bool overlaps = false;
            for (size_t label_index = 0;
                 label_index < used_label_count; ++label_index) {
                if ((background & used_labels[label_index]).area() > 0) {  // 检测重叠
                    overlaps = true;
                    break;
                }
            }
            if (!overlaps) break;                        // 无重叠，位置合适
            background.y = std::min(                      // 向下移动
                tile.y + tile.height - background.height,
                background.y + background.height + 2);
        }

        // 检查最终位置有效性
        if (background.width <= 0 ||
            background.height <= 0 ||
            background.y < tile.y ||
            background.y + background.height >
                tile.y + tile.height) {
            continue;
        }

        // 绘制标签背景
        cv::rectangle(
            canvas, background, {22, 25, 29},            // 深灰背景
            cv::FILLED, line_type);
        // 绘制左侧颜色条
        cv::rectangle(
            canvas,
            {background.x, background.y, 3, background.height},
            color, cv::FILLED, line_type);
        // 绘制文字
        cv::putText(
            canvas, label,
            {background.x + 4, background.y + text.height + 2},
            cv::FONT_HERSHEY_SIMPLEX, font_scale,
            {255, 255, 255}, text_thickness, line_type);  // 白色文字

        // 记录已用标签区域
        if (used_label_count < used_labels.size()) {
            used_labels[used_label_count++] = background;
        }
    }
}

// ============================================================================
// MosaicLumaOverlayPlan::draw: 绘制完整的马赛克画面叠加
// @param luma 灰度画布
//
// 绘制内容：
// 1. 分割线（垂直2条 + 水平1条 = 2x3 网格）
// 2. 每个格子的检测框和标签
// 3. 每个格子的离线/在线状态标签
// 4. 底部状态栏
// ============================================================================
void MosaicLumaOverlayPlan::draw(cv::Mat& luma) const {
    // ---- 绘制 2x3 网格分割线 ----
    for (int col = 1; col < 3; ++col) {              // 2列：col=1,2
        const int x = col * luma.cols / 3;            // 等分宽度
        cv::line(
            luma, {x, 0}, {x, luma.rows},            // 垂直线
            cv::Scalar(88), 1, cv::LINE_8);          // 灰色分割线
    }
    cv::line(
        luma, {0, luma.rows / 2}, {luma.cols, luma.rows / 2},  // 水平线
        cv::Scalar(88), 1, cv::LINE_8);

    // ---- 绘制每个格子的检测框 ----
    for (size_t i = 0; i < item_count; ++i) {
        const auto& item = items[i];
        drawMosaicTileOverlay(
            luma, item.overlay, item.content, item.tile, item.source);
    }

    // ---- 绘制格子标签（流名称/离线标识）----
    for (size_t i = 0; i < label_count; ++i) {
        const auto& item = labels[i];
        const cv::Rect& tile = item.tile;

        int baseline = 0;
        const double scale =
            std::clamp(tile.width / 1800.0, 0.45, 0.7);  // 字体缩放
        const cv::Size size = cv::getTextSize(
            item.text.data(), cv::FONT_HERSHEY_SIMPLEX,
            scale, 1, &baseline);

        // 文本位置：离线居中，在线左下
        const cv::Point origin = item.offline
            ? cv::Point(
                  tile.x + std::max(
                      8, (tile.width - size.width) / 2),  // 居中
                  tile.y + tile.height / 2)
            : cv::Point(
                  tile.x + 10, tile.y + tile.height - 12);  // 左下

        cv::putText(
            luma, item.text.data(), origin,
            cv::FONT_HERSHEY_SIMPLEX, scale,
            cv::Scalar(item.offline ? 150 : 220),  // 离线=灰色，在线=亮色
            1, cv::LINE_8);
    }

    // ---- 绘制底部状态栏 ----
    const double font_scale =
        std::clamp(luma.cols / 3000.0, 0.46, 0.64);  // 状态栏字体大小
    int baseline = 0;
    const cv::Size text_size = cv::getTextSize(
        status.data(), cv::FONT_HERSHEY_SIMPLEX,
        font_scale, 1, &baseline);
    // 状态栏区域
    const cv::Rect bar(
        0, 0, luma.cols, text_size.height + baseline + 14);
    cv::rectangle(
        luma, bar, cv::Scalar(16), cv::FILLED, cv::LINE_8);  // 黑色背景
    cv::line(
        luma, {0, bar.height - 1},
        {luma.cols, bar.height - 1},
        cv::Scalar(180), 1, cv::LINE_8);                      // 灰色分隔线
    // 状态文本（居中）
    cv::putText(
        luma, status.data(),
        {(luma.cols - text_size.width) / 2, text_size.height + 4},
        cv::FONT_HERSHEY_SIMPLEX, font_scale,
        cv::Scalar(235), 1, cv::LINE_8);                       // 亮灰色文字
}

}  // namespace pipeline
