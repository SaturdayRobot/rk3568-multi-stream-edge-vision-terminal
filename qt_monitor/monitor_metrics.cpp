#include "monitor_metrics.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonValue>
#include <QRegularExpression>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <utility>
#include <unistd.h>

namespace monitor {
namespace {

QString readFirstLine(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return {};
    return QString::fromUtf8(file.readLine()).trimmed();
}

QString readTextFile(const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return {};
    return QString::fromUtf8(file.readAll());
}

double firstNumber(const QString& text, double fallback = 0.0) {
    static const QRegularExpression re(QStringLiteral("(-?\\d+(?:\\.\\d+)?)"));
    const auto match = re.match(text);
    if (!match.hasMatch()) return fallback;
    bool ok = false;
    const double value = match.captured(1).toDouble(&ok);
    return ok ? value : fallback;
}

double readPercentLike(const QStringList& paths) {
    for (const QString& path : paths) {
        const QString text = readFirstLine(path);
        if (!text.isEmpty()) return firstNumber(text, 0.0);
    }
    return 0.0;
}

double readRgaLoadPercent(const QStringList& paths) {
    static const QRegularExpression load_re(
        QStringLiteral("\\bload\\s*=\\s*(-?\\d+(?:\\.\\d+)?)\\s*%"));
    static const QRegularExpression percent_re(
        QStringLiteral("(-?\\d+(?:\\.\\d+)?)\\s*%"));

    for (const QString& path : paths) {
        const QString text = readTextFile(path);
        if (text.isEmpty()) continue;

        double best_load = -1.0;
        auto it = load_re.globalMatch(text);
        while (it.hasNext()) {
            const auto match = it.next();
            bool ok = false;
            const double value = match.captured(1).toDouble(&ok);
            if (ok && std::isfinite(value)) best_load = std::max(best_load, value);
        }
        if (best_load >= 0.0) return std::max(0.0, std::min(100.0, best_load));

        it = percent_re.globalMatch(text);
        while (it.hasNext()) {
            const auto match = it.next();
            bool ok = false;
            const double value = match.captured(1).toDouble(&ok);
            if (ok && std::isfinite(value)) best_load = std::max(best_load, value);
        }
        if (best_load >= 0.0) return std::max(0.0, std::min(100.0, best_load));
    }

    return 0.0;
}

double readThermalC(const QString& type_part) {
    const QDir dir(QStringLiteral("/sys/class/thermal"));
    const QStringList zones = dir.entryList(QStringList() << QStringLiteral("thermal_zone*"),
                                            QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString& zone : zones) {
        const QString base = dir.absoluteFilePath(zone);
        const QString type = readFirstLine(base + QStringLiteral("/type"));
        if (!type.contains(type_part, Qt::CaseInsensitive)) continue;
        bool ok = false;
        const double raw = readFirstLine(base + QStringLiteral("/temp")).toDouble(&ok);
        if (ok) return raw / 1000.0;
    }
    return 0.0;
}

QString loadAverageText() {
    const QString text = readFirstLine(QStringLiteral("/proc/loadavg"));
    const QStringList parts = text.split(QChar(' '), Qt::SkipEmptyParts);
    if (parts.size() < 3) return QStringLiteral("--");
    return parts.mid(0, 3).join(QStringLiteral(" "));
}

QString ddrLoadText() {
    const QString text = readFirstLine(QStringLiteral("/sys/class/devfreq/dmc/load"));
    return text.isEmpty() ? QStringLiteral("--") : text;
}

qint64 readTotalCpuTicks() {
    QFile file(QStringLiteral("/proc/stat"));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return 0;
    const QString line = QString::fromUtf8(file.readLine()).trimmed();
    const QStringList parts = line.split(QChar(' '), Qt::SkipEmptyParts);
    qint64 total = 0;
    for (int i = 1; i < parts.size(); ++i) total += parts[i].toLongLong();
    return total;
}

bool readCpuTicks(qint64& total, qint64& idle) {
    QFile file(QStringLiteral("/proc/stat"));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return false;
    const QString line = QString::fromUtf8(file.readLine()).trimmed();
    const QStringList parts = line.split(QChar(' '), Qt::SkipEmptyParts);
    if (parts.size() < 8 || parts[0] != QStringLiteral("cpu")) return false;

    total = 0;
    for (int i = 1; i < parts.size(); ++i) total += parts[i].toLongLong();
    const qint64 idle_ticks = parts.value(4).toLongLong();
    const qint64 iowait_ticks = parts.value(5).toLongLong();
    idle = idle_ticks + iowait_ticks;
    return true;
}

qint64 readProcessTicks(qint64 pid) {
    QFile file(QStringLiteral("/proc/%1/stat").arg(pid));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return 0;
    const QString stat = QString::fromUtf8(file.readAll());
    const int close = stat.lastIndexOf(QChar(')'));
    if (close < 0) return 0;
    const QStringList fields = stat.mid(close + 2).split(QChar(' '), Qt::SkipEmptyParts);
    if (fields.size() <= 12) return 0;
    return fields[11].toLongLong() + fields[12].toLongLong();
}

qint64 findMainProcessPid() {
    const QDir proc(QStringLiteral("/proc"));
    const QStringList entries = proc.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString& entry : entries) {
        bool ok = false;
        const qint64 pid = entry.toLongLong(&ok);
        if (!ok || pid <= 0) continue;
        QFile cmd(QStringLiteral("/proc/%1/cmdline").arg(pid));
        if (!cmd.open(QIODevice::ReadOnly)) continue;
        const QString line = QString::fromUtf8(cmd.readAll()).replace(QChar('\0'), QChar(' '));
        if (line.contains(QStringLiteral("/rk3568_inspection_terminal/bin/rk3568_inspection_terminal")) ||
            line.contains(QStringLiteral("rk3568_inspection_terminal/bin/rk3568_inspection_terminal"))) {
            return pid;
        }
    }
    return 0;
}

double readMemoryUsedPercent() {
    QFile file(QStringLiteral("/proc/meminfo"));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return 0.0;
    qint64 total_kb = 0;
    qint64 available_kb = 0;
    while (!file.atEnd()) {
        const QString line = QString::fromUtf8(file.readLine());
        if (line.startsWith(QStringLiteral("MemTotal:"))) {
            total_kb = firstNumber(line, 0.0);
        } else if (line.startsWith(QStringLiteral("MemAvailable:"))) {
            available_kb = firstNumber(line, 0.0);
        }
    }
    if (total_kb <= 0 || available_kb < 0) return 0.0;
    return 100.0 * static_cast<double>(total_kb - available_kb) /
           static_cast<double>(total_kb);
}

qint64 readStatusKb(qint64 pid, const QString& key) {
    if (pid <= 0) return 0;
    QFile file(QStringLiteral("/proc/%1/status").arg(pid));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) return 0;
    const QString prefix = key + QLatin1Char(':');
    while (!file.atEnd()) {
        const QString line = QString::fromUtf8(file.readLine());
        if (line.startsWith(prefix)) return static_cast<qint64>(firstNumber(line, 0.0));
    }
    return 0;
}

}  // namespace

double clampValue(double value, double min_value, double max_value) {
    return std::max(min_value, std::min(max_value, value));
}

QString formatNumber(double value, int decimals, const QString& suffix) {
    if (!std::isfinite(value)) value = 0.0;
    return QString::number(value, 'f', decimals) + suffix;
}

QString formatInt(double value, const QString& suffix) {
    return QString::number(static_cast<qint64>(std::llround(value))) + suffix;
}

double jsonDouble(const QJsonObject& object, const QString& key, double fallback) {
    const QJsonValue value = object.value(key);
    if (value.isDouble()) return value.toDouble(fallback);
    if (value.isString()) {
        bool ok = false;
        const double parsed = value.toString().toDouble(&ok);
        if (ok) return parsed;
    }
    return fallback;
}

bool jsonHasNumber(const QJsonObject& object, const QString& key) {
    const QJsonValue value = object.value(key);
    if (value.isDouble()) return true;
    if (value.isString()) {
        bool ok = false;
        value.toString().toDouble(&ok);
        return ok;
    }
    return false;
}

QString jsonString(const QJsonObject& object, const QString& key, const QString& fallback) {
    const QJsonValue value = object.value(key);
    return value.isString() ? value.toString() : fallback;
}

QJsonObject jsonObject(const QJsonObject& object, const QString& key) {
    const QJsonValue value = object.value(key);
    return value.isObject() ? value.toObject() : QJsonObject{};
}

QStringList jsonStringList(const QJsonObject& object, const QString& key) {
    QStringList result;
    const QJsonValue value = object.value(key);
    if (!value.isArray()) return result;
    const QJsonArray array = value.toArray();
    result.reserve(array.size());
    for (const QJsonValue& item : array) {
        if (item.isString()) result.push_back(item.toString());
    }
    return result;
}

QString streamDisplayName(const QString& stream) {
    bool ok = false;
    const int index = stream.toInt(&ok);
    if (ok && index == 6) return QStringLiteral("IMX");
    if (ok && index >= 1 && index <= 5) return QStringLiteral("C%1").arg(index);
    return QStringLiteral("S%1").arg(stream);
}

QString compactHealthIssue(const QString& issue) {
    static const QRegularExpression frame_drops_re(
        QStringLiteral("^Stream\\s+(\\d+)\\s+high frame drops:\\s+(\\d+)"));
    static const QRegularExpression queue_re(
        QStringLiteral("^Stream\\s+(\\d+)\\s+queue[^:]*:\\s*(.+)$"));
    static const QRegularExpression no_person_re(
        QStringLiteral("^Stream\\s+(\\d+)\\s+has no Person NPU completions"));
    static const QRegularExpression no_ppe_re(
        QStringLiteral("^Stream\\s+(\\d+)\\s+has no PPE NPU completions"));

    QRegularExpressionMatch match = frame_drops_re.match(issue);
    if (match.hasMatch()) {
        return QStringLiteral("%1丢帧 %2")
            .arg(streamDisplayName(match.captured(1)))
            .arg(match.captured(2));
    }

    match = queue_re.match(issue);
    if (match.hasMatch()) {
        return QStringLiteral("%1队列 %2")
            .arg(streamDisplayName(match.captured(1)))
            .arg(match.captured(2));
    }

    match = no_person_re.match(issue);
    if (match.hasMatch()) {
        return QStringLiteral("%1无Person")
            .arg(streamDisplayName(match.captured(1)));
    }

    match = no_ppe_re.match(issue);
    if (match.hasMatch()) {
        return QStringLiteral("%1无PPE")
            .arg(streamDisplayName(match.captured(1)));
    }

    if (issue.startsWith(QStringLiteral("NPU temperature critical"))) {
        return QStringLiteral("NPU温度Critical");
    }
    if (issue.startsWith(QStringLiteral("NPU temperature elevated"))) {
        return QStringLiteral("NPU温度偏高");
    }
    if (issue.startsWith(QStringLiteral("Memory usage critical"))) {
        return QStringLiteral("内存Critical");
    }
    if (issue.startsWith(QStringLiteral("Memory usage high"))) {
        return QStringLiteral("内存偏高");
    }
    if (issue.startsWith(QStringLiteral("Inference latency critical"))) {
        return QStringLiteral("推理延迟Critical");
    }
    if (issue.startsWith(QStringLiteral("Inference latency elevated"))) {
        return QStringLiteral("推理延迟偏高");
    }
    if (issue.startsWith(QStringLiteral("Inference success rate critical"))) {
        return QStringLiteral("推理成功率Critical");
    }
    if (issue.startsWith(QStringLiteral("Inference success rate low"))) {
        return QStringLiteral("推理成功率偏低");
    }

    return issue;
}

double maxHistoryValue(const QVector<double>& a, const QVector<double>& b) {
    double peak = 0.0;
    for (double value : a) {
        if (std::isfinite(value)) peak = std::max(peak, value);
    }
    for (double value : b) {
        if (std::isfinite(value)) peak = std::max(peak, value);
    }
    return peak;
}

MonitorMetrics::MonitorMetrics(QString metrics_path) : metrics_path_(std::move(metrics_path)) {}

void MonitorMetrics::update() {
    QFile file(metrics_path_);
    if (file.open(QIODevice::ReadOnly)) {
        const QByteArray payload = file.readAll();
        const QJsonDocument doc = QJsonDocument::fromJson(payload);
        if (doc.isObject()) {
            root_ = doc.object();
            board_ = jsonObject(root_, QStringLiteral("board"));
            normalizeMetrics();
            const QFileInfo info(metrics_path_);
            last_metrics_mtime_ms_ = info.lastModified().toMSecsSinceEpoch();
        }
    }

    const qint64 now_ms = QDateTime::currentDateTime().toMSecsSinceEpoch();
    stale_seconds_ = last_metrics_mtime_ms_ > 0
        ? static_cast<int>((now_ms - last_metrics_mtime_ms_) / 1000)
        : 999;

    npu_load_ = readPercentLike({QStringLiteral("/sys/kernel/debug/rknpu/load"),
                                 QStringLiteral("/proc/rknpu/load")});
    rga_load_ = readRgaLoadPercent({QStringLiteral("/sys/kernel/debug/rkrga/load")});
    ddr_load_ = ddrLoadText();
    load_average_ = loadAverageText();
    soc_temp_ = jsonDouble(board_, QStringLiteral("cpu_temperature_c"),
                           readThermalC(QStringLiteral("soc")));
    gpu_temp_ = readThermalC(QStringLiteral("gpu"));
    updateSystemCpu();
    memory_used_percent_ = readMemoryUsedPercent();
    updateProcessCpu();

    pushHistory(QStringLiteral("cpu"), system_cpu_);
    pushHistory(QStringLiteral("appcpu"), app_cpu_board_);
    pushHistory(QStringLiteral("mem"), metricDouble(QStringLiteral("memory_usage_percent"),
                                                    memory_used_percent_));
    pushHistory(QStringLiteral("npu"), npu_load_);
    pushHistory(QStringLiteral("rga"), rga_load_);
    pushHistory(QStringLiteral("ddr"), firstNumber(ddr_load_, 0.0));
    pushHistory(QStringLiteral("dmabuf"), jsonDouble(root_, QStringLiteral("dmabuf_total_mib")));
    pushHistory(QStringLiteral("rss_mib"),
                jsonDouble(root_, QStringLiteral("process_rss_kb"), processRssKb()) / 1024.0);
    pushHistory(QStringLiteral("person_fps"), jsonDouble(root_, QStringLiteral("person_fps")));
    pushHistory(QStringLiteral("ppe_fps"), jsonDouble(root_, QStringLiteral("ppe_fps")));
    pushHistory(QStringLiteral("e2e"), jsonDouble(root_, QStringLiteral("total_e2e_avg_ms")));
    pushHistory(QStringLiteral("ifps"), jsonDouble(root_, QStringLiteral("npu_total_fps")));
    pushHistory(QStringLiteral("frame_age"),
                jsonDouble(root_, QStringLiteral("mosaic_frame_age_ms")));
}

double MonitorMetrics::value(const QString& key, double fallback) const {
    return jsonDouble(root_, key, fallback);
}

bool MonitorMetrics::hasNumber(const QString& key) const {
    return jsonHasNumber(root_, key);
}

QString MonitorMetrics::text(const QString& key, const QString& fallback) const {
    return jsonString(root_, key, fallback);
}

double MonitorMetrics::metricDouble(const QString& key, double fallback) const {
    const QJsonValue root_value = root_.value(key);
    if (root_value.isDouble()) return root_value.toDouble(fallback);
    if (root_value.isString()) {
        bool ok = false;
        const double parsed = root_value.toString().toDouble(&ok);
        if (ok) return parsed;
    }
    return jsonDouble(board_, key, fallback);
}

const QVector<double>& MonitorMetrics::history(const QString& key) const {
    static const QVector<double> empty;
    const auto it = history_.constFind(key);
    return it == history_.constEnd() ? empty : it.value();
}

bool MonitorMetrics::latencyPresent(const QString& base_key) const {
    return jsonDouble(root_, base_key + QStringLiteral("_count")) > 0.0 &&
           jsonHasNumber(root_, base_key + QStringLiteral("_avg_ms"));
}

QString MonitorMetrics::latencySummary(const QString& base_key) const {
    if (!latencyPresent(base_key)) {
        if (base_key == QStringLiteral("source_enc")) return QStringLiteral("no T1 timestamp");
        return QStringLiteral("waiting");
    }
    return QStringLiteral("%1 / %2 / %3")
        .arg(formatNumber(jsonDouble(root_, base_key + QStringLiteral("_avg_ms")), 1))
        .arg(formatNumber(jsonDouble(root_, base_key + QStringLiteral("_max_ms")), 1))
        .arg(formatInt(jsonDouble(root_, base_key + QStringLiteral("_count"))));
}

bool MonitorMetrics::streamLatencyAvailable(int stream_index) const {
    const QString prefix = QStringLiteral("stream_%1_").arg(stream_index + 1);
    const QString count_key = prefix + QStringLiteral("e2e_count");
    if (jsonHasNumber(root_, count_key)) {
        return jsonDouble(root_, count_key) > 0.0 &&
               jsonHasNumber(root_, prefix + QStringLiteral("e2e_ms"));
    }
    return jsonHasNumber(root_, prefix + QStringLiteral("e2e_ms")) &&
           jsonDouble(root_, prefix + QStringLiteral("e2e_ms"), -1.0) > 0.0;
}

double MonitorMetrics::streamLatencyMs(int stream_index) const {
    const QString prefix = QStringLiteral("stream_%1_").arg(stream_index + 1);
    return jsonDouble(root_, prefix + QStringLiteral("e2e_ms"));
}

QString MonitorMetrics::streamStatus(int stream_index) const {
    const QString prefix = QStringLiteral("stream_%1_").arg(stream_index + 1);
    return jsonString(root_, prefix + QStringLiteral("status"), QStringLiteral("offline"));
}

double MonitorMetrics::schedulerDiscarded() const {
    return jsonDouble(root_, QStringLiteral("scheduler_expired"));
}

double MonitorMetrics::schedulerRejects() const {
    return jsonDouble(root_, QStringLiteral("scheduler_capacity_rejects")) +
           jsonDouble(root_, QStringLiteral("scheduler_utilization_rejects")) +
           jsonDouble(root_, QStringLiteral("scheduler_stale_rejects")) +
           jsonDouble(root_, QStringLiteral("scheduler_invalid_rejects"));
}

double MonitorMetrics::schedulerDiscardPercent() const {
    const double accepted = jsonDouble(root_, QStringLiteral("scheduler_accepted"));
    const double discarded = schedulerDiscarded() + schedulerRejects();
    const double total = accepted + discarded;
    return total > 0.0 ? 100.0 * discarded / total : 0.0;
}

double MonitorMetrics::packetLossPercent() const {
    const double sent = jsonDouble(root_, QStringLiteral("frames_sent"),
                                   jsonDouble(root_, QStringLiteral("mosaic_sent_frames")));
    const double drops = jsonDouble(root_, QStringLiteral("mosaic_rtsp_packet_drops"));
    const double total = sent + drops;
    return total > 0.0 ? 100.0 * drops / total : 0.0;
}

QString MonitorMetrics::metricsStatusText() const {
    if (stale_seconds_ > 30) return QStringLiteral("stale >30s");
    if (stale_seconds_ > 3) return QStringLiteral("stale %1s").arg(stale_seconds_);
    return QStringLiteral("fresh %1s").arg(std::max(0, stale_seconds_));
}

QStringList MonitorMetrics::healthIssues() const {
    QStringList issues;
    const QStringList criticals = jsonStringList(root_, QStringLiteral("health_criticals"));
    const QStringList warnings = jsonStringList(root_, QStringLiteral("health_warnings"));
    issues.reserve(criticals.size() + warnings.size());
    for (const QString& issue : criticals) issues.push_back(compactHealthIssue(issue));
    for (const QString& issue : warnings) issues.push_back(compactHealthIssue(issue));
    return issues;
}

QString MonitorMetrics::healthIssueSummary(int max_items) const {
    const QStringList issues = healthIssues();
    if (issues.isEmpty()) return {};

    const int shown = std::max(0, std::min(max_items, issues.size()));
    QStringList visible;
    visible.reserve(shown);
    for (int i = 0; i < shown; ++i) visible.push_back(issues.at(i));

    QString summary = visible.join(QStringLiteral(" | "));
    const int remaining = issues.size() - shown;
    if (remaining > 0) {
        if (!summary.isEmpty()) summary += QStringLiteral(" | ");
        summary += QStringLiteral("+%1").arg(remaining);
    }
    return summary;
}

double MonitorMetrics::processRssKb() const {
    const QJsonObject process_memory = jsonObject(board_, QStringLiteral("process_memory"));
    const double board_rss = jsonDouble(process_memory, QStringLiteral("rss_kb"), 0.0);
    if (board_rss > 0.0) return board_rss;
    return static_cast<double>(readStatusKb(main_pid_, QStringLiteral("VmRSS")));
}

void MonitorMetrics::normalizeLatencyMetric(const QString& base) {
    const QJsonObject latency = jsonObject(root_, QStringLiteral("latency"));
    const QJsonObject metric = jsonObject(latency, base);
    if (metric.isEmpty()) return;
    setMetricIfMissing(base + QStringLiteral("_avg_ms"), jsonDouble(metric, QStringLiteral("avg_ms")));
    setMetricIfMissing(base + QStringLiteral("_max_ms"), jsonDouble(metric, QStringLiteral("max_ms")));
    setMetricIfMissing(base + QStringLiteral("_last_ms"), jsonDouble(metric, QStringLiteral("last_ms")));
    setMetricIfMissing(base + QStringLiteral("_count"), jsonDouble(metric, QStringLiteral("count")));
}

void MonitorMetrics::normalizeMetrics() {
    board_ = jsonObject(root_, QStringLiteral("board"));
    if (!board_.isEmpty()) {
        setMetricIfMissing(QStringLiteral("cpu_usage_percent"),
                           jsonDouble(board_, QStringLiteral("cpu_usage_percent")));
        setMetricIfMissing(QStringLiteral("memory_usage_percent"),
                           jsonDouble(board_, QStringLiteral("memory_usage_percent")));
        setMetricIfMissing(QStringLiteral("disk_usage_percent"),
                           jsonDouble(board_, QStringLiteral("disk_usage_percent")));

        const QJsonObject process_memory = jsonObject(board_, QStringLiteral("process_memory"));
        setMetricIfMissing(QStringLiteral("process_rss_kb"),
                           jsonDouble(process_memory, QStringLiteral("rss_kb")));
        setMetricIfMissing(QStringLiteral("process_pss_kb"),
                           jsonDouble(process_memory, QStringLiteral("pss_kb")));

        const QJsonObject dmabuf = jsonObject(board_, QStringLiteral("dmabuf"));
        setMetricIfMissing(QStringLiteral("dmabuf_buffer_count"),
                           jsonDouble(dmabuf, QStringLiteral("buffer_count")));
        setMetricIfMissing(QStringLiteral("dmabuf_total_mib"),
                           jsonDouble(dmabuf, QStringLiteral("total_bytes")) / 1024.0 / 1024.0);
    }

    const QJsonObject worker = jsonObject(root_, QStringLiteral("npu_worker"));
    if (!worker.isEmpty()) {
        setMetricIfMissing(QStringLiteral("npu_worker_executed"),
                           jsonDouble(worker, QStringLiteral("executed")));
        setMetricIfMissing(QStringLiteral("npu_worker_published"),
                           jsonDouble(worker, QStringLiteral("published")));
        setMetricIfMissing(QStringLiteral("npu_worker_execution_failures"),
                           jsonDouble(worker, QStringLiteral("execution_failures")));
        setMetricIfMissing(QStringLiteral("npu_worker_publish_rejections"),
                           jsonDouble(worker, QStringLiteral("publish_rejections")));
        setMetricIfMissing(QStringLiteral("npu_total_fps"),
                           jsonDouble(worker, QStringLiteral("total_ifps")));
        setMetricIfMissing(QStringLiteral("person_count"),
                           jsonDouble(worker, QStringLiteral("person_successes")));
        setMetricIfMissing(QStringLiteral("ppe_count"),
                           jsonDouble(worker, QStringLiteral("ppe_successes")));
    }
    if (jsonDouble(root_, QStringLiteral("npu_total_fps")) <= 0.0) {
        const double model_ifps = jsonDouble(root_, QStringLiteral("person_fps")) +
                                  jsonDouble(root_, QStringLiteral("ppe_fps"));
        if (model_ifps > 0.0) root_.insert(QStringLiteral("npu_total_fps"), model_ifps);
    }

    const QJsonObject scheduler = jsonObject(root_, QStringLiteral("scheduler"));
    if (!scheduler.isEmpty()) {
        setMetricIfMissing(QStringLiteral("scheduler_depth"),
                           jsonDouble(scheduler, QStringLiteral("depth")));
        setMetricIfMissing(QStringLiteral("scheduler_peak_depth"),
                           jsonDouble(scheduler, QStringLiteral("peak_depth")));
        setMetricIfMissing(QStringLiteral("scheduler_capacity"),
                           jsonDouble(scheduler, QStringLiteral("capacity")));
        setMetricIfMissing(QStringLiteral("scheduler_utilization"),
                           jsonDouble(scheduler, QStringLiteral("utilization_percent")));
        setMetricIfMissing(QStringLiteral("scheduler_accepted"),
                           jsonDouble(scheduler, QStringLiteral("accepted")));
        setMetricIfMissing(QStringLiteral("scheduler_taken"),
                           jsonDouble(scheduler, QStringLiteral("taken")));
        setMetricIfMissing(QStringLiteral("scheduler_expired"),
                           jsonDouble(scheduler, QStringLiteral("expired")));
        setMetricIfMissing(QStringLiteral("scheduler_replaced"),
                           jsonDouble(scheduler, QStringLiteral("replaced")));
        setMetricIfMissing(QStringLiteral("scheduler_capacity_rejects"),
                           jsonDouble(scheduler, QStringLiteral("capacity_rejects")));
        setMetricIfMissing(QStringLiteral("scheduler_utilization_rejects"),
                           jsonDouble(scheduler, QStringLiteral("utilization_rejects")));
        setMetricIfMissing(QStringLiteral("scheduler_invalid_rejects"),
                           jsonDouble(scheduler, QStringLiteral("invalid_rejects")));
        setMetricIfMissing(QStringLiteral("scheduler_stale_rejects"),
                           jsonDouble(scheduler, QStringLiteral("stale_rejects")));
    }

    const QJsonObject result_store = jsonObject(root_, QStringLiteral("result_store"));
    if (!result_store.isEmpty()) {
        setMetricIfMissing(QStringLiteral("result_store_published"),
                           jsonDouble(result_store, QStringLiteral("published")));
        setMetricIfMissing(QStringLiteral("result_store_replacements"),
                           jsonDouble(result_store, QStringLiteral("replacements")));
        setMetricIfMissing(QStringLiteral("result_store_invalid_rejects"),
                           jsonDouble(result_store, QStringLiteral("invalid_rejects")));
        setMetricIfMissing(QStringLiteral("result_store_stale_rejects"),
                           jsonDouble(result_store, QStringLiteral("stale_rejects")));
        setMetricIfMissing(QStringLiteral("result_store_expired_rejects"),
                           jsonDouble(result_store, QStringLiteral("expired_rejects")));
        setMetricIfMissing(QStringLiteral("result_store_current"),
                           jsonDouble(result_store, QStringLiteral("current")));
        setMetricIfMissing(QStringLiteral("result_store_capacity"),
                           jsonDouble(result_store, QStringLiteral("capacity")));
    }

    const QStringList latency_bases = {
        QStringLiteral("source_enc"),
        QStringLiteral("net_dec"),
        QStringLiteral("dec_to_select"),
        QStringLiteral("capture_to_select"),
        QStringLiteral("select_to_render"),
        QStringLiteral("total_e2e")};
    for (const QString& base : latency_bases) normalizeLatencyMetric(base);

    const QJsonObject pipelines = jsonObject(root_, QStringLiteral("pipelines"));
    const QJsonObject mosaic = jsonObject(pipelines, QStringLiteral("mosaic"));
    if (!mosaic.isEmpty()) {
        setMetricIfMissing(QStringLiteral("mosaic_output_fps"),
                           jsonDouble(mosaic, QStringLiteral("output_fps")));
        setMetricIfMissing(QStringLiteral("mosaic_encoded_fps"),
                           jsonDouble(mosaic, QStringLiteral("encoded_fps")));
        setMetricIfMissing(QStringLiteral("mosaic_sent_fps"),
                           jsonDouble(mosaic, QStringLiteral("sent_fps")));
        setMetricIfMissing(QStringLiteral("frames_sent"),
                           jsonDouble(mosaic, QStringLiteral("sent_frames")));
        setMetricIfMissing(QStringLiteral("mosaic_frame_age_ms"),
                           jsonDouble(mosaic, QStringLiteral("frame_age_ms")));
        setMetricIfMissing(QStringLiteral("mosaic_frame_queue_depth"),
                           jsonDouble(mosaic, QStringLiteral("frame_queue_depth")));
        setMetricIfMissing(QStringLiteral("mosaic_rtsp_queue_depth"),
                           jsonDouble(mosaic, QStringLiteral("rtsp_queue_depth")));
        setMetricIfMissing(QStringLiteral("mosaic_frame_drops"),
                           jsonDouble(mosaic, QStringLiteral("frame_drops")));
        setMetricIfMissing(QStringLiteral("mosaic_rtsp_packet_drops"),
                           jsonDouble(mosaic, QStringLiteral("rtsp_packet_drops")));
    }

    const QStringList names = {QStringLiteral("camera1"), QStringLiteral("camera2"),
                               QStringLiteral("camera3"), QStringLiteral("camera4"),
                               QStringLiteral("camera5"), QStringLiteral("imx415")};
    for (int i = 0; i < names.size(); ++i) {
        const QJsonObject pipe = jsonObject(pipelines, names[i]);
        if (pipe.isEmpty()) continue;
        const QString prefix = QStringLiteral("stream_%1_").arg(i + 1);
        setMetricIfMissing(prefix + QStringLiteral("fps"),
                           i < 5 ? jsonDouble(pipe, QStringLiteral("fps"))
                                 : jsonDouble(pipe, QStringLiteral("processed_fps")));
        setMetricIfMissing(prefix + QStringLiteral("infer_fps"),
                           jsonDouble(pipe, QStringLiteral("inference_fps")));

        const QStringList latency_keys = {
            QStringLiteral("end_to_end_ms"),
            QStringLiteral("e2e_ms"),
            QStringLiteral("total_latency_ms"),
            QStringLiteral("total_e2e_ms")};
        for (const QString& key : latency_keys) {
            if (jsonHasNumber(pipe, key)) {
                setMetricIfMissing(prefix + QStringLiteral("e2e_ms"), jsonDouble(pipe, key));
                break;
            }
        }

        setMetricStringIfMissing(
            prefix + QStringLiteral("status"),
            jsonDouble(pipe, i < 5 ? QStringLiteral("frames_in")
                                   : QStringLiteral("capture_frames")) > 0.0
                ? QStringLiteral("online") : QStringLiteral("offline"));
    }
}

void MonitorMetrics::setMetricIfMissing(const QString& key, double value) {
    if (!jsonHasNumber(root_, key) && std::isfinite(value)) root_.insert(key, value);
}

void MonitorMetrics::setMetricStringIfMissing(const QString& key, const QString& value) {
    if (!root_.contains(key) && !value.isEmpty()) root_.insert(key, value);
}

void MonitorMetrics::updateSystemCpu() {
    qint64 total = 0;
    qint64 idle = 0;
    if (!readCpuTicks(total, idle)) {
        system_cpu_ = metricDouble(QStringLiteral("cpu_usage_percent"), 0.0);
        return;
    }
    if (previous_cpu_total_ > 0 && total > previous_cpu_total_) {
        const qint64 dt = total - previous_cpu_total_;
        const qint64 di = idle - previous_cpu_idle_;
        system_cpu_ = dt > 0
            ? 100.0 * static_cast<double>(dt - di) / static_cast<double>(dt)
            : 0.0;
    }
    previous_cpu_total_ = total;
    previous_cpu_idle_ = idle;
}

void MonitorMetrics::updateProcessCpu() {
    if (main_pid_ <= 0 || !QFile::exists(QStringLiteral("/proc/%1/stat").arg(main_pid_))) {
        main_pid_ = findMainProcessPid();
        previous_process_ticks_ = 0;
        previous_total_ticks_ = 0;
    }
    if (main_pid_ <= 0) {
        app_cpu_one_core_ = 0.0;
        app_cpu_board_ = 0.0;
        return;
    }
    const qint64 proc_ticks = readProcessTicks(main_pid_);
    const qint64 total_ticks = readTotalCpuTicks();
    const long cores = std::max<long>(1, sysconf(_SC_NPROCESSORS_ONLN));
    if (previous_process_ticks_ > 0 && total_ticks > previous_total_ticks_) {
        const qint64 dp = proc_ticks - previous_process_ticks_;
        const qint64 dt = total_ticks - previous_total_ticks_;
        app_cpu_board_ = dt > 0 ? 100.0 * static_cast<double>(dp) / static_cast<double>(dt) : 0.0;
        app_cpu_one_core_ = app_cpu_board_ * static_cast<double>(cores);
    }
    previous_process_ticks_ = proc_ticks;
    previous_total_ticks_ = total_ticks;
}

void MonitorMetrics::pushHistory(const QString& key, double value) {
    QVector<double>& values = history_[key];
    values.push_back(std::isfinite(value) ? value : 0.0);
    while (values.size() > kHistoryPoints) values.pop_front();
}

}  // namespace monitor
