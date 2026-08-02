#pragma once

#include <QJsonObject>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QVector>

namespace monitor {

constexpr int kHistoryPoints = 90;

double clampValue(double value, double min_value, double max_value);
QString formatNumber(double value, int decimals = 1, const QString& suffix = QString());
QString formatInt(double value, const QString& suffix = QString());
double jsonDouble(const QJsonObject& object, const QString& key, double fallback = 0.0);
bool jsonHasNumber(const QJsonObject& object, const QString& key);
QString jsonString(const QJsonObject& object,
                   const QString& key,
                   const QString& fallback = QString());
QJsonObject jsonObject(const QJsonObject& object, const QString& key);
double maxHistoryValue(const QVector<double>& a, const QVector<double>& b);

class MonitorMetrics {
public:
    explicit MonitorMetrics(QString metrics_path);

    void update();

    double value(const QString& key, double fallback = 0.0) const;
    bool hasNumber(const QString& key) const;
    QString text(const QString& key, const QString& fallback = QString()) const;
    double metricDouble(const QString& key, double fallback = 0.0) const;
    const QVector<double>& history(const QString& key) const;

    bool latencyPresent(const QString& base_key) const;
    QString latencySummary(const QString& base_key) const;

    bool streamLatencyAvailable(int stream_index) const;
    double streamLatencyMs(int stream_index) const;
    QString streamStatus(int stream_index) const;

    double schedulerDiscarded() const;
    double schedulerRejects() const;
    double schedulerDiscardPercent() const;
    double packetLossPercent() const;

    QString metricsStatusText() const;
    QStringList healthIssues() const;
    QString healthIssueSummary(int max_items = 2) const;
    double processRssKb() const;

    double systemCpu() const { return system_cpu_; }
    double appCpuOneCore() const { return app_cpu_one_core_; }
    double appCpuBoard() const { return app_cpu_board_; }
    double npuLoad() const { return npu_load_; }
    double rgaLoad() const { return rga_load_; }
    double memoryUsedPercent() const { return memory_used_percent_; }
    double socTemp() const { return soc_temp_; }
    double gpuTemp() const { return gpu_temp_; }
    QString loadAverage() const { return load_average_; }
    QString ddrLoad() const { return ddr_load_; }
    int staleSeconds() const { return stale_seconds_; }

private:
    void normalizeMetrics();
    void normalizeLatencyMetric(const QString& base);
    void setMetricIfMissing(const QString& key, double value);
    void setMetricStringIfMissing(const QString& key, const QString& value);
    void updateSystemCpu();
    void updateProcessCpu();
    void pushHistory(const QString& key, double value);

    QString metrics_path_;
    QJsonObject root_;
    QJsonObject board_;
    qint64 last_metrics_mtime_ms_ = 0;
    int stale_seconds_ = 999;

    QMap<QString, QVector<double>> history_;
    qint64 main_pid_ = 0;
    qint64 previous_process_ticks_ = 0;
    qint64 previous_total_ticks_ = 0;
    double app_cpu_one_core_ = 0.0;
    double app_cpu_board_ = 0.0;

    double npu_load_ = 0.0;
    double rga_load_ = 0.0;
    double system_cpu_ = 0.0;
    double memory_used_percent_ = 0.0;
    qint64 previous_cpu_total_ = 0;
    qint64 previous_cpu_idle_ = 0;
    QString ddr_load_;
    QString load_average_;
    double soc_temp_ = 0.0;
    double gpu_temp_ = 0.0;
};

}  // namespace monitor
