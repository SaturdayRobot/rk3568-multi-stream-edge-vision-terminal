/**
 * @file runtime_monitor.h
 * @brief 应用运行时监控模块头文件
 *
 * 本模块是 RK3568 巡检机器人应用的核心监控组件，负责：
 * - 启动和管理硬件看门狗（防止系统死锁）
 * - 主循环中定时采集各子系统指标
 * - 集成 systemd Type=notify 协议
 * - 实现优雅退出机制
 *
 * @author RK3568 Robot Team
 * @version 1.0
 * @date 2024
 */

#ifndef APP_RUNTIME_MONITOR_H_
#define APP_RUNTIME_MONITOR_H_

/**
 * @brief 前向声明：应用运行期上下文结构体
 *
 * AppContext 定义在 app_initializer.h 中，包含所有子系统的引用。
 * 此处使用前向声明避免循环依赖。
 */
struct AppContext;

/**
 * @brief 应用主命名空间
 *
 * 包含所有应用级别的运行时函数。
 */
namespace app {

/**
 * @brief 运行应用主循环
 *
 * 这是应用的运行时监控入口函数，会执行以下操作：
 *
 * 1. **硬件看门狗初始化**
 *    - 根据配置文件决定是否启用 /dev/watchdog
 *    - 设置看门狗超时时间（默认 30 秒）
 *    - 调试/试运行阶段默认关闭，量产确认稳定后启用
 *
 * 2. **systemd 集成**
 *    - 调用 sd_notify(0, "READY=1") 通知 systemd 服务已就绪
 *    - 主循环中定期调用 sd_notify(0, "WATCHDOG=1") 发送心跳
 *
 * 3. **信号处理**
 *    - 注册 SIGINT 和 SIGTERM 信号处理器
 *    - 信号触发时设置停止标志，实现优雅退出
 *
 * 4. **主监控循环**（每 200ms 唤醒一次）
 *    - 每 1 秒（5 x 200ms）：
 *      - 采集 NPU 推理统计
 *      - 更新硬件状态（CPU、内存、磁盘）
 *      - 更新 HealthSupervisor
 *      - 写入指标文件供 Qt 和诊断脚本使用
 *      - 刷新 MQTT 上报统计
 *    - 每 5 秒（25 x 200ms）：
 *      - 输出各管线详细指标摘要
 *      - 打印 NPU 温度与节流状态
 *      - 打印六路 NPU 推理验证报告
 *      - 打印完整运行时统计 JSON
 *
 * 5. **优雅退出**
 *    - 关闭硬件看门狗（写入魔术字符 'V'）
 *    - 按逆序关闭所有子系统
 *
 * @param context 应用运行期上下文引用，包含所有子系统的智能指针
 * @return int 退出码，0 表示正常退出
 *
 * @note
 * - 主循环使用固定 200ms 睡眠周期，通过 tick 计数器实现不同周期的任务调度
 * - 指标文件写入使用 MetricsFileWriter，确保原子性和错误处理
 * - NPU 推理统计在 HealthSupervisor 更新前提前获取，确保数据一致性
 *
 * @see AppContext app_initializer.h 应用上下文结构体
 * @see AppInitializer::shutdown() 优雅关闭函数
 */
int runRuntimeMonitor(AppContext& context);

}  // namespace app

#endif  // APP_RUNTIME_MONITOR_H_
