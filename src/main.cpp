/**
 * @file main.cpp
 * @brief RK3568 巡检机器人边缘计算终端入口
 */

#include <csignal>

#include "app/app_initializer.h"
#include "app/runtime_monitor.h"

int main() {
    // RTSP/MQTT 连接断开不能通过 SIGPIPE 终止整个进程。
    std::signal(SIGPIPE, SIG_IGN);

    AppContext context;
    if (!AppInitializer::initialize(context)) {
        return 1;
    }
    return app::runRuntimeMonitor(context);
}
