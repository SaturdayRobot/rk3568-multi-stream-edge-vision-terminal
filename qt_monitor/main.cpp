#include <QApplication>
#include <QCoreApplication>
#include <QScreen>
#include <QStringList>

#include "monitor_window.h"

int main(int argc, char* argv[]) {
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("rk3568_monitor"));

    QString metrics_path = QStringLiteral("/tmp/rk3568_app_metrics.json");
    bool portrait_auto = true;
    const QStringList args = QCoreApplication::arguments();
    for (int i = 1; i < args.size(); ++i) {
        if (args[i] == QStringLiteral("--metrics") && i + 1 < args.size()) {
            metrics_path = args[++i];
        } else if (args[i] == QStringLiteral("--no-portrait-auto")) {
            portrait_auto = false;
        }
    }

    MonitorWindow window(metrics_path, portrait_auto);
    if (QScreen* screen = QApplication::primaryScreen()) {
        window.resize(screen->geometry().size());
    } else {
        window.resize(1080, 1920);
    }
    window.showFullScreen();
    return app.exec();
}
