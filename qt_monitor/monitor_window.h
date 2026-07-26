#pragma once

#include <QColor>
#include <QPainter>
#include <QRectF>
#include <QString>
#include <QVector>
#include <QWidget>

#include <functional>

#include "monitor_metrics.h"

class MonitorWindow final : public QWidget {
public:
    explicit MonitorWindow(QString metrics_path, bool portrait_auto, QWidget* parent = nullptr);

protected:
    void paintEvent(QPaintEvent*) override;

private:
    void setFontPx(QPainter& painter, int pixels, bool bold = false) const;
    QColor healthColor() const;
    void drawDashboard(QPainter& p, const QRectF& r);
    void drawHeader(QPainter& p, const QRectF& rect, const std::function<double(double)>& px);
    void drawCardBase(QPainter& p, const QRectF& rect, const QString& title,
                      const std::function<double(double)>& px);
    void drawKpiCard(QPainter& p, const QRectF& rect, const QString& title,
                     const QString& value, const QString& sub, const QColor& color,
                     const std::function<double(double)>& px);
    void drawStreamLatency(QPainter& p, const QRectF& rect, const std::function<double(double)>& px);
    void drawLatencyAndScheduler(QPainter& p, const QRectF& rect,
                                 const std::function<double(double)>& px);
    void drawSchedulerStat(QPainter& p, const QRectF& rect, const QString& label,
                           const QString& value, const QColor& color,
                           const std::function<double(double)>& px);
    void drawTrends(QPainter& p, const QRectF& rect, const std::function<double(double)>& px);
    void drawChart(QPainter& p, const QRectF& rect, const QString& title,
                   const QString& label_a, const QString& label_b,
                   const QVector<double>& a, const QVector<double>& b,
                   const QColor& ca, const QColor& cb, double preferred_max,
                   const QString& unit,
                   const std::function<double(double)>& px);
    void drawLine(QPainter& p, const QRectF& plot, const QVector<double>& values,
                  const QColor& color, double max_value,
                  const std::function<double(double)>& px);

    monitor::MonitorMetrics metrics_;
    bool portrait_auto_ = true;
};
