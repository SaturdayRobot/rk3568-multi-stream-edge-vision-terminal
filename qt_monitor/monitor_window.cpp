#include "monitor_window.h"

#include <QApplication>
#include <QDateTime>
#include <QFont>
#include <QPainter>
#include <QPainterPath>
#include <QTimer>

#include <algorithm>
#include <cmath>
#include <utility>

using monitor::clampValue;
using monitor::formatInt;
using monitor::formatNumber;

MonitorWindow::MonitorWindow(QString metrics_path, bool portrait_auto, QWidget* parent)
    : QWidget(parent),
      metrics_(std::move(metrics_path)),
      portrait_auto_(portrait_auto) {
    setWindowTitle(QStringLiteral("RK3568 Monitor"));
    setCursor(Qt::BlankCursor);
    setAutoFillBackground(false);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setMinimumSize(540, 960);

    auto* timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, [this]() {
        metrics_.update();
        update();
    });
    timer->start(1000);
    metrics_.update();
}

void MonitorWindow::paintEvent(QPaintEvent*) {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);

    QRectF canvas(0, 0, width(), height());
    if (portrait_auto_ && width() > height()) {
        painter.translate(width(), 0);
        painter.rotate(90);
        canvas = QRectF(0, 0, height(), width());
    }

    drawDashboard(painter, canvas);
}

void MonitorWindow::setFontPx(QPainter& painter, int pixels, bool bold) const {
    QFont font(QStringLiteral("Noto Sans CJK SC"));
    font.setPixelSize(pixels);
    font.setBold(bold);
    painter.setFont(font);
}

QColor MonitorWindow::healthColor() const {
    const QString level = metrics_.text(QStringLiteral("health_level"), QStringLiteral("unknown"));
    if (level == QStringLiteral("healthy")) return QColor(73, 220, 143);
    if (level == QStringLiteral("warning")) return QColor(255, 190, 80);
    if (level == QStringLiteral("critical")) return QColor(255, 94, 94);
    return QColor(130, 142, 162);
}

void MonitorWindow::drawDashboard(QPainter& p, const QRectF& r) {
    const double s = std::min(r.width() / 1080.0, r.height() / 1920.0);
    const auto px = [s](double v) { return v * s; };
    const QRectF c(r.left(), r.top(), r.width(), r.height());

    p.fillRect(c, QColor(11, 15, 24));
    drawHeader(p, QRectF(px(24), px(18), c.width() - px(48), px(112)), px);

    const double gap = px(16);
    const double margin = px(24);
    double y = px(148);
    const double card_w = (c.width() - margin * 2 - gap * 2) / 3.0;
    const double card_h = px(160);

    drawKpiCard(p, QRectF(margin, y, card_w, card_h), QStringLiteral("系统"),
                formatNumber(metrics_.systemCpu(), 1, "%"),
                QStringLiteral("CPU  App %1 / %2")
                    .arg(formatNumber(metrics_.appCpuOneCore(), 0, "%"))
                    .arg(formatNumber(metrics_.appCpuBoard(), 1, "%")),
                QColor(62, 170, 255), px);
    drawKpiCard(p, QRectF(margin + card_w + gap, y, card_w, card_h), QStringLiteral("内存"),
                formatNumber(metrics_.metricDouble(QStringLiteral("memory_usage_percent"),
                                                   metrics_.memoryUsedPercent()), 1, "%"),
                QStringLiteral("RSS %1 MiB  DMA %2 MiB")
                    .arg(formatNumber(metrics_.value(QStringLiteral("process_rss_kb"),
                                                     metrics_.processRssKb()) / 1024.0, 0))
                    .arg(formatNumber(metrics_.value(QStringLiteral("dmabuf_total_mib")), 0)),
                QColor(255, 184, 77), px);
    drawKpiCard(p, QRectF(margin + (card_w + gap) * 2, y, card_w, card_h), QStringLiteral("NPU"),
                formatNumber(metrics_.npuLoad(), 0, "%"),
                QStringLiteral("IFPS %1  COCO/PPE %2/%3ms")
                    .arg(formatNumber(metrics_.value(QStringLiteral("npu_total_fps")), 1))
                    .arg(formatNumber(metrics_.value(QStringLiteral("person_avg_latency_ms")), 0))
                    .arg(formatNumber(metrics_.value(QStringLiteral("ppe_avg_latency_ms")), 0)),
                QColor(88, 230, 171), px);

    y += card_h + gap;
    drawKpiCard(p, QRectF(margin, y, card_w, card_h), QStringLiteral("马赛克"),
                formatNumber(metrics_.value(QStringLiteral("mosaic_sent_fps"),
                                            metrics_.value(QStringLiteral("mosaic_output_fps"))), 1, " fps"),
                QStringLiteral("age %1ms  q %2/%3")
                    .arg(formatInt(metrics_.value(QStringLiteral("mosaic_frame_age_ms"))))
                    .arg(formatInt(metrics_.value(QStringLiteral("mosaic_frame_queue_depth"))))
                    .arg(formatInt(metrics_.value(QStringLiteral("mosaic_rtsp_queue_depth")))),
                QColor(122, 208, 255), px);
    drawKpiCard(p, QRectF(margin + card_w + gap, y, card_w, card_h), QStringLiteral("推流"),
                formatInt(metrics_.value(QStringLiteral("frames_sent"))),
                QStringLiteral("fps %1  RTSP丢包 %2")
                    .arg(formatNumber(metrics_.value(QStringLiteral("mosaic_sent_fps")), 1))
                    .arg(formatNumber(metrics_.packetLossPercent(), 2, "%")),
                QColor(185, 153, 255), px);
    drawKpiCard(p, QRectF(margin + (card_w + gap) * 2, y, card_w, card_h), QStringLiteral("温度"),
                formatNumber(metrics_.socTemp(), 1, "°C"),
                QStringLiteral("GPU %1°C  Disk %2")
                    .arg(formatNumber(metrics_.gpuTemp(), 1))
                    .arg(formatNumber(metrics_.metricDouble(QStringLiteral("disk_usage_percent"), 0.0), 1, "%")),
                QColor(255, 119, 119), px);

    y += card_h + gap;
    const double stream_h = px(360);
    drawStreamLatency(p, QRectF(margin, y, c.width() - margin * 2, stream_h), px);

    y += stream_h + gap;
    const double mid_h = px(330);
    drawLatencyAndScheduler(p, QRectF(margin, y, c.width() - margin * 2, mid_h), px);

    y += mid_h + gap;
    const double trend_h = c.height() - y - px(62);
    drawTrends(p, QRectF(margin, y, c.width() - margin * 2, std::max(px(560), trend_h)), px);

    setFontPx(p, static_cast<int>(px(24)));
    p.setPen(QColor(126, 139, 160));
    p.drawText(QRectF(margin, c.height() - px(42), c.width() - margin * 2, px(28)),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("metrics: %1  load: %2  disk: %3  dmabuf: %4 MiB/%5")
                   .arg(metrics_.metricsStatusText())
                   .arg(metrics_.loadAverage())
                   .arg(formatNumber(metrics_.metricDouble(QStringLiteral("disk_usage_percent"), 0.0), 1, "%"))
                   .arg(formatNumber(metrics_.value(QStringLiteral("dmabuf_total_mib")), 0))
                   .arg(formatInt(metrics_.value(QStringLiteral("dmabuf_buffer_count")))));
}

void MonitorWindow::drawHeader(QPainter& p, const QRectF& rect,
                               const std::function<double(double)>& px) {
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(17, 24, 38));
    p.drawRoundedRect(rect, px(16), px(16));

    const QRectF chip(rect.right() - px(470), rect.top() + px(18), px(430), px(76));
    const double title_width = std::max(px(360), chip.left() - rect.left() - px(48));

    setFontPx(p, static_cast<int>(px(42)), true);
    p.setPen(QColor(235, 244, 255));
    p.drawText(QRectF(rect.left() + px(24), rect.top() + px(16), title_width, px(48)),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("RK3568 六路 AI 监控"));

    setFontPx(p, static_cast<int>(px(24)));
    p.setPen(QColor(132, 148, 171));
    p.drawText(QRectF(rect.left() + px(26), rect.top() + px(68), title_width, px(30)),
               Qt::AlignLeft | Qt::AlignVCenter,
               QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss")));

    p.setBrush(QColor(25, 35, 54));
    p.setPen(QPen(healthColor(), px(2)));
    p.drawRoundedRect(chip, px(22), px(22));
    p.setBrush(healthColor());
    p.setPen(Qt::NoPen);
    p.drawEllipse(QRectF(chip.left() + px(18), chip.top() + px(18), px(16), px(16)));
    setFontPx(p, static_cast<int>(px(23)), true);
    p.setPen(QColor(232, 239, 248));
    const QString level = metrics_.text(QStringLiteral("health_message"), QStringLiteral("waiting metrics"));
    p.drawText(QRectF(chip.left() + px(44), chip.top() + px(7), chip.width() - px(58), px(30)),
               Qt::AlignLeft | Qt::AlignVCenter,
               level.left(28));

    const QString detail = metrics_.healthIssueSummary(2);
    setFontPx(p, static_cast<int>(px(15)));
    p.setPen(QColor(178, 192, 214));
    p.drawText(QRectF(chip.left() + px(44), chip.top() + px(40), chip.width() - px(58), px(24)),
               Qt::AlignLeft | Qt::AlignVCenter,
               detail);
}

void MonitorWindow::drawCardBase(QPainter& p, const QRectF& rect, const QString& title,
                                 const std::function<double(double)>& px) {
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(18, 26, 41));
    p.drawRoundedRect(rect, px(14), px(14));
    p.setPen(QPen(QColor(45, 58, 79), px(1)));
    p.drawRoundedRect(rect.adjusted(px(0.5), px(0.5), -px(0.5), -px(0.5)),
                      px(14), px(14));
    setFontPx(p, static_cast<int>(px(22)), true);
    p.setPen(QColor(142, 158, 181));
    p.drawText(QRectF(rect.left() + px(18), rect.top() + px(12), rect.width() - px(36), px(28)),
               Qt::AlignLeft | Qt::AlignVCenter,
               title);
}

void MonitorWindow::drawKpiCard(QPainter& p, const QRectF& rect, const QString& title,
                                const QString& value, const QString& sub, const QColor& color,
                                const std::function<double(double)>& px) {
    drawCardBase(p, rect, title, px);
    setFontPx(p, static_cast<int>(px(48)), true);
    p.setPen(color);
    p.drawText(QRectF(rect.left() + px(18), rect.top() + px(50), rect.width() - px(36), px(56)),
               Qt::AlignLeft | Qt::AlignVCenter,
               value);
    setFontPx(p, static_cast<int>(px(20)));
    p.setPen(QColor(171, 184, 204));
    p.drawText(QRectF(rect.left() + px(18), rect.top() + px(112), rect.width() - px(36), px(32)),
               Qt::AlignLeft | Qt::AlignVCenter,
               sub);
}

void MonitorWindow::drawStreamLatency(QPainter& p, const QRectF& rect,
                                      const std::function<double(double)>& px) {
    drawCardBase(p, rect, QStringLiteral("六路端到端延迟"), px);
    const QStringList names = {QStringLiteral("Camera1"), QStringLiteral("Camera2"),
                               QStringLiteral("Camera3"), QStringLiteral("Camera4"),
                               QStringLiteral("Camera5"), QStringLiteral("IMX415")};
    const double gap = px(14);
    const double left = rect.left() + px(18);
    const double top = rect.top() + px(58);
    const double tile_w = (rect.width() - px(36) - gap) / 2.0;
    const double tile_h = (rect.height() - px(78) - gap * 2.0) / 3.0;

    for (int i = 0; i < names.size(); ++i) {
        const int row = i / 2;
        const int col = i % 2;
        const QRectF tile(left + col * (tile_w + gap),
                          top + row * (tile_h + gap),
                          tile_w,
                          tile_h);
        const QString status = metrics_.streamStatus(i);
        const bool online = status == QStringLiteral("online");
        const bool has_latency = metrics_.streamLatencyAvailable(i);

        p.setPen(Qt::NoPen);
        p.setBrush(online ? QColor(22, 34, 52) : QColor(42, 28, 36));
        p.drawRoundedRect(tile, px(10), px(10));
        p.setPen(QPen(online ? QColor(52, 86, 109) : QColor(105, 61, 70), px(1)));
        p.drawRoundedRect(tile.adjusted(px(0.5), px(0.5), -px(0.5), -px(0.5)),
                          px(10), px(10));

        p.setPen(Qt::NoPen);
        p.setBrush(online ? QColor(75, 222, 147) : QColor(255, 95, 95));
        p.drawEllipse(QRectF(tile.left() + px(14), tile.top() + px(17), px(12), px(12)));

        setFontPx(p, static_cast<int>(px(21)), true);
        p.setPen(QColor(220, 231, 244));
        p.drawText(QRectF(tile.left() + px(34), tile.top() + px(9),
                          tile.width() - px(48), px(26)),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   names[i]);

        setFontPx(p, static_cast<int>(px(has_latency ? 34 : 32)), true);
        p.setPen(has_latency ? QColor(90, 207, 255) : QColor(118, 132, 154));
        const QString latency_text = has_latency
            ? formatNumber(metrics_.streamLatencyMs(i), 1, " ms")
            : QStringLiteral("-- ms");
        p.drawText(QRectF(tile.left() + px(18), tile.top() + px(36),
                          tile.width() - px(36), px(40)),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   latency_text);
        if (!has_latency) {
            setFontPx(p, static_cast<int>(px(17)), false);
            p.setPen(QColor(168, 181, 202));
            p.drawText(QRectF(tile.left() + px(92), tile.top() + px(43),
                              tile.width() - px(110), px(24)),
                       Qt::AlignLeft | Qt::AlignVCenter,
                       online
                           ? QStringLiteral("waiting e2e")
                           : QStringLiteral("no frame"));
        }
    }
}

void MonitorWindow::drawLatencyAndScheduler(QPainter& p, const QRectF& rect,
                                            const std::function<double(double)>& px) {
    drawCardBase(p, rect, QStringLiteral("阶段延迟 / 调度器"), px);
    const QRectF left(rect.left() + px(18), rect.top() + px(58),
                      rect.width() * 0.57 - px(28), rect.height() - px(78));
    const QRectF right(left.right() + px(22), left.top(),
                       rect.right() - left.right() - px(40), left.height());

    const QStringList labels = {QStringLiteral("T3-T2 解码选帧"),
                                QStringLiteral("T3-T0 采集选帧"),
                                QStringLiteral("T4-T3 选帧编码"),
                                QStringLiteral("T4-T0 总端到端")};
    const QStringList bases = {QStringLiteral("dec_to_select"),
                               QStringLiteral("capture_to_select"),
                               QStringLiteral("select_to_render"),
                               QStringLiteral("total_e2e")};
    double max_bar = 50.0;
    for (const QString& base : bases) {
        max_bar = std::max(max_bar, metrics_.value(base + QStringLiteral("_max_ms")) * 1.15);
    }
    max_bar = clampValue(max_bar, 50.0, 500.0);
    const double phase_w = px(152);
    const double summary_w = px(162);
    const double bar_left = left.left() + phase_w + px(10);
    const double summary_left = left.right() - summary_w;
    const double bar_w = std::max(px(120), summary_left - bar_left - px(14));

    setFontPx(p, static_cast<int>(px(15)), true);
    p.setPen(QColor(116, 132, 154));
    p.drawText(QRectF(left.left(), left.top(), phase_w, px(22)),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("阶段"));
    p.drawText(QRectF(bar_left, left.top(), bar_w, px(22)),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("平均延迟条"));
    p.drawText(QRectF(summary_left, left.top(), summary_w, px(22)),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("平均ms / 最大ms / 样本"));

    for (int i = 0; i < labels.size(); ++i) {
        const double y = left.top() + px(28) + i * px(32);
        const QString base = bases[i];
        const double value = metrics_.value(base + QStringLiteral("_avg_ms"));
        const bool present = metrics_.latencyPresent(base);
        setFontPx(p, static_cast<int>(px(16)), true);
        p.setPen(QColor(154, 169, 190));
        p.drawText(QRectF(left.left(), y, phase_w, px(24)),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   labels[i]);
        const QRectF bar(bar_left, y + px(7), bar_w, px(12));
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(33, 45, 65));
        p.drawRoundedRect(bar, px(7), px(7));
        p.setBrush(present ? (i >= 3 ? QColor(90, 207, 255) : QColor(93, 126, 173))
                           : QColor(65, 72, 86));
        const double filled = present ? clampValue(value / max_bar, 0.0, 1.0) * bar.width() : 0.0;
        p.drawRoundedRect(QRectF(bar.left(), bar.top(), filled, bar.height()), px(7), px(7));
        setFontPx(p, static_cast<int>(px(16)));
        p.setPen(QColor(225, 233, 242));
        p.drawText(QRectF(summary_left, y, summary_w, px(24)),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   metrics_.latencySummary(base));
    }

    setFontPx(p, static_cast<int>(px(24)), true);
    p.setPen(QColor(158, 176, 205));
    p.drawText(QRectF(right.left(), right.top(), right.width(), px(32)),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("调度器"));

    const double depth = metrics_.value(QStringLiteral("scheduler_depth"));
    const double capacity = metrics_.value(QStringLiteral("scheduler_capacity"));
    const double queue_occupancy = capacity > 0.0
        ? clampValue(100.0 * depth / capacity, 0.0, 100.0)
        : 0.0;
    const double scheduler_cost = metrics_.value(QStringLiteral("scheduler_utilization"));
    const QRectF util_bar(right.left(), right.top() + px(44), right.width(), px(20));
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(33, 45, 65));
    p.drawRoundedRect(util_bar, px(11), px(11));
    p.setBrush(queue_occupancy >= 90.0 ? QColor(255, 119, 119) : QColor(90, 207, 255));
    p.drawRoundedRect(QRectF(util_bar.left(), util_bar.top(),
                             util_bar.width() * clampValue(queue_occupancy / 100.0, 0.0, 1.0),
                             util_bar.height()),
                      px(11), px(11));
    setFontPx(p, static_cast<int>(px(19)));
    p.setPen(QColor(200, 213, 231));
    p.drawText(QRectF(right.left(), right.top() + px(70), right.width(), px(24)),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("队列 %1/%2   占用 %3")
                   .arg(formatInt(depth))
                   .arg(formatInt(capacity))
                   .arg(formatNumber(queue_occupancy, 1, "%")));

    const double stat_gap = px(10);
    const double stat_w = (right.width() - stat_gap) / 2.0;
    const double stat_h = px(50);
    const double stat_top = right.top() + px(102);
    drawSchedulerStat(p, QRectF(right.left(), stat_top, stat_w, stat_h),
                      QStringLiteral("accepted"),
                      formatInt(metrics_.value(QStringLiteral("scheduler_accepted"))),
                      QColor(122, 208, 255), px);
    drawSchedulerStat(p, QRectF(right.left() + stat_w + stat_gap, stat_top, stat_w, stat_h),
                      QStringLiteral("taken"),
                      formatInt(metrics_.value(QStringLiteral("scheduler_taken"))),
                      QColor(88, 230, 171), px);
    drawSchedulerStat(p, QRectF(right.left(), stat_top + stat_h + stat_gap, stat_w, stat_h),
                      QStringLiteral("刷新替换"),
                      formatInt(metrics_.value(QStringLiteral("scheduler_replaced"))),
                      QColor(255, 184, 77), px);
    drawSchedulerStat(p, QRectF(right.left() + stat_w + stat_gap,
                                stat_top + stat_h + stat_gap, stat_w, stat_h),
                      QStringLiteral("拒绝/过期"),
                      formatInt(metrics_.schedulerRejects() + metrics_.schedulerDiscarded()),
                      QColor(255, 119, 119), px);

    const QRectF footer_left(right.left(), right.bottom() - px(34), stat_w, px(30));
    const QRectF footer_right(right.left() + stat_w + stat_gap, footer_left.top(), stat_w, footer_left.height());
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(14, 21, 34));
    p.drawRoundedRect(footer_left, px(8), px(8));
    p.drawRoundedRect(footer_right, px(8), px(8));
    setFontPx(p, static_cast<int>(px(17)));
    p.setPen(QColor(154, 169, 190));
    p.drawText(footer_left.adjusted(px(10), 0, -px(10), 0),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("异常丢弃 %1").arg(formatNumber(metrics_.schedulerDiscardPercent(), 2, "%")));
    p.drawText(footer_right.adjusted(px(10), 0, -px(10), 0),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("调度估计 %1")
                   .arg(formatNumber(scheduler_cost, 1, "%")));
}

void MonitorWindow::drawSchedulerStat(QPainter& p, const QRectF& rect, const QString& label,
                                      const QString& value, const QColor& color,
                                      const std::function<double(double)>& px) {
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(14, 21, 34));
    p.drawRoundedRect(rect, px(9), px(9));
    setFontPx(p, static_cast<int>(px(15)));
    p.setPen(QColor(139, 154, 178));
    p.drawText(QRectF(rect.left() + px(10), rect.top() + px(5), rect.width() - px(20), px(17)),
               Qt::AlignLeft | Qt::AlignVCenter,
               label);
    setFontPx(p, static_cast<int>(px(24)), true);
    p.setPen(color);
    p.drawText(QRectF(rect.left() + px(10), rect.top() + px(22), rect.width() - px(20), px(26)),
               Qt::AlignLeft | Qt::AlignVCenter,
               value);
}

void MonitorWindow::drawTrends(QPainter& p, const QRectF& rect,
                               const std::function<double(double)>& px) {
    drawCardBase(p, rect, QStringLiteral("实时趋势"), px);
    const double gap = px(14);
    const double chart_w = (rect.width() - px(36) - gap) / 2.0;
    const double chart_h = (rect.height() - px(86) - gap) / 2.0;
    const double y = rect.top() + px(58);
    const double left = rect.left() + px(18);

    drawChart(p, QRectF(left, y, chart_w, chart_h),
              QStringLiteral("CPU / APP"), QStringLiteral("CPU"), QStringLiteral("APP"),
              metrics_.history(QStringLiteral("cpu")), metrics_.history(QStringLiteral("appcpu")),
              QColor(79, 172, 254), QColor(255, 184, 77), 100.0, QStringLiteral("%"), px);
    drawChart(p, QRectF(left + chart_w + gap, y, chart_w, chart_h),
              QStringLiteral("NPU / RGA"), QStringLiteral("NPU"), QStringLiteral("RGA"),
              metrics_.history(QStringLiteral("npu")), metrics_.history(QStringLiteral("rga")),
              QColor(88, 230, 171), QColor(255, 119, 119), 100.0, QStringLiteral("%"), px);
    drawChart(p, QRectF(left, y + chart_h + gap, chart_w, chart_h),
              QStringLiteral("Person / PPE IFPS"), QStringLiteral("Person"), QStringLiteral("PPE"),
              metrics_.history(QStringLiteral("person_fps")), metrics_.history(QStringLiteral("ppe_fps")),
              QColor(79, 230, 150), QColor(255, 118, 205), 0.0, QStringLiteral("fps"), px);
    drawChart(p, QRectF(left + chart_w + gap, y + chart_h + gap, chart_w, chart_h),
              QStringLiteral("E2E / Frame Age"), QStringLiteral("E2E"), QStringLiteral("AGE"),
              metrics_.history(QStringLiteral("e2e")), metrics_.history(QStringLiteral("frame_age")),
              QColor(105, 230, 180), QColor(90, 207, 255), 0.0, QStringLiteral("ms"), px);
}

void MonitorWindow::drawChart(QPainter& p, const QRectF& rect, const QString& title,
                              const QString& label_a, const QString& label_b,
                              const QVector<double>& a, const QVector<double>& b,
                              const QColor& ca, const QColor& cb, double preferred_max,
                              const QString& unit,
                              const std::function<double(double)>& px) {
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(14, 21, 34));
    p.drawRoundedRect(rect, px(10), px(10));
    setFontPx(p, static_cast<int>(px(21)), true);
    p.setPen(QColor(154, 169, 190));
    p.drawText(QRectF(rect.left() + px(12), rect.top() + px(8), rect.width() - px(24), px(28)),
               Qt::AlignLeft | Qt::AlignVCenter,
               title);

    const double peak = std::max(monitor::maxHistoryValue(a, b), preferred_max);
    const double max_value = std::max(1.0, std::ceil(peak * 1.15 / 5.0) * 5.0);
    const double latest_a = a.isEmpty() ? 0.0 : a.back();
    const double latest_b = b.isEmpty() ? 0.0 : b.back();

    setFontPx(p, static_cast<int>(px(17)), false);
    p.setPen(ca);
    p.drawText(QRectF(rect.left() + px(12), rect.top() + px(36), rect.width() / 2 - px(16), px(24)),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("%1 %2").arg(label_a).arg(formatNumber(latest_a, 1, unit)));
    p.setPen(cb);
    p.drawText(QRectF(rect.center().x(), rect.top() + px(36), rect.width() / 2 - px(12), px(24)),
               Qt::AlignRight | Qt::AlignVCenter,
               QStringLiteral("%1 %2").arg(label_b).arg(formatNumber(latest_b, 1, unit)));

    const QRectF plot = rect.adjusted(px(70), px(72), -px(20), -px(36));
    setFontPx(p, static_cast<int>(px(15)), false);
    for (int i = 0; i <= 4; ++i) {
        const double y = plot.top() + plot.height() * i / 4.0;
        const double tick = max_value * (4 - i) / 4.0;
        p.setPen(QColor(89, 101, 122));
        p.drawText(QRectF(rect.left() + px(6), y - px(10), px(58), px(20)),
                   Qt::AlignRight | Qt::AlignVCenter,
                   formatNumber(tick, tick >= 10.0 ? 0 : 1));
        p.setPen(QPen(QColor(36, 49, 70), px(1)));
        p.drawLine(QPointF(plot.left(), y), QPointF(plot.right(), y));
    }
    p.setPen(QPen(QColor(92, 108, 134), px(1)));
    p.drawLine(plot.bottomLeft(), plot.topLeft());
    p.drawLine(plot.bottomLeft(), plot.bottomRight());
    p.setPen(QColor(107, 121, 145));
    p.drawText(QRectF(plot.left(), plot.bottom() + px(5), plot.width(), px(20)),
               Qt::AlignCenter | Qt::AlignVCenter,
               QStringLiteral("90s  Y max %1%2").arg(formatNumber(max_value, 0)).arg(unit));
    p.setPen(QPen(QColor(58, 73, 96), px(1)));
    p.drawRect(plot);
    drawLine(p, plot, a, ca, max_value, px);
    drawLine(p, plot, b, cb, max_value, px);
}

void MonitorWindow::drawLine(QPainter& p, const QRectF& plot, const QVector<double>& values,
                             const QColor& color, double max_value,
                             const std::function<double(double)>& px) {
    if (values.size() < 2) return;
    QPainterPath path;
    for (int i = 0; i < values.size(); ++i) {
        const double x = plot.left() + plot.width() * i / std::max(1, monitor::kHistoryPoints - 1);
        const double ratio = clampValue(values[i] / std::max(1.0, max_value), 0.0, 1.0);
        const double y = plot.bottom() - ratio * plot.height();
        if (i == 0) path.moveTo(x, y); else path.lineTo(x, y);
    }
    QPainterPath fill = path;
    fill.lineTo(plot.left() + plot.width() * (values.size() - 1) /
                    std::max(1, monitor::kHistoryPoints - 1),
                plot.bottom());
    fill.lineTo(plot.left(), plot.bottom());
    fill.closeSubpath();
    QColor area = color;
    area.setAlpha(18);
    p.fillPath(fill, area);
    p.setPen(QPen(color, px(2.4)));
    p.drawPath(path);
    const double latest_ratio = clampValue(values.back() / std::max(1.0, max_value), 0.0, 1.0);
    const QPointF latest(plot.left() + plot.width() * (values.size() - 1) /
                             std::max(1, monitor::kHistoryPoints - 1),
                         plot.bottom() - latest_ratio * plot.height());
    p.setPen(Qt::NoPen);
    p.setBrush(color);
    p.drawEllipse(latest, px(4.0), px(4.0));
}
