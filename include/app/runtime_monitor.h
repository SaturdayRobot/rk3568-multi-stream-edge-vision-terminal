/**
 * @file runtime_monitor.h
 * @brief 应用运行时监控
 *
 * 应用主循环入口，负责运行时监控和优雅退出。
 */

#pragma once

struct AppContext;

namespace app {

// 运行应用主循环，并在退出前按既定顺序关闭看门狗和所有子系统。
int runRuntimeMonitor(AppContext& context);

}  // namespace app
