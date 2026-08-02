# Qt 上位机监控模块学习文档

> 模块范围：板端本地 5.5 寸屏或外接显示上的 Qt 监控 dashboard。  
> 主要源码：`qt_monitor/README.md`、`qt_monitor/main.cpp`、`qt_monitor/monitor_metrics.h`、`qt_monitor/monitor_metrics.cpp`、`qt_monitor/monitor_window.h`、`qt_monitor/monitor_window.cpp`。  
> 主要输入：`/tmp/rk3568_app_metrics.json`。

## 第一部分：实现与数据流

### 1. 模块定位

Qt 上位机模块是板端运行状态的本地可视化界面。它不参与视频处理和推理，只读取监控模块输出的 metrics JSON，并补充少量 `/proc`、`/sys` 现场指标，然后绘制 dashboard。

它的工程价值是：

- 运维人员不用登录 SSH 也能看到系统状态。
- 能快速判断视频、推理、温度、内存和链路是否异常。
- 和主程序解耦，主程序不依赖 Qt 才能运行。

### 2. 总体数据流

```text
RuntimeMonitor
  -> /tmp/rk3568_app_metrics.json
  -> Qt MonitorMetrics::refresh()
      -> QFile/QJsonDocument 读取 JSON
      -> 检查 mtime stale
      -> 归一化 nested metrics
      -> 补充 /proc 和 /sys 指标
      -> 更新 90 点历史窗口
  -> MonitorWindow::paintEvent()
      -> Header
      -> KPI cards
      -> 六路 stream latency
      -> stage latency / scheduler
      -> trend charts
  -> linuxfb 或桌面窗口显示
```

### 3. metrics 读取

`MonitorMetrics` 周期读取 `/tmp/rk3568_app_metrics.json`：

- 使用 `QFile` 打开。
- 使用 `QJsonDocument` 解析。
- 检查文件最后修改时间。
- 如果超过约 30s 没更新，界面会显示 stale。

这能区分两类状态：

- 主程序正常写 metrics：显示实时数据。
- 主程序或监控 loop 停止：Qt 仍运行，但提示 metrics stale。

### 4. JSON 归一化

板端 metrics JSON 有嵌套结构，例如：

```text
npu_worker.*
scheduler.*
result_store.*
latency.*
pipelines.*
stream_1_*
...
stream_6_*
```

`MonitorMetrics` 会把常用字段归一化为便于绘图和访问的 key。这样 UI 层不需要理解所有 JSON 层级，只需要调用封装好的查询函数。

### 5. 补充系统指标

除了读取 metrics JSON，Qt 模块还会直接读取部分系统状态：

- `/proc/stat`：系统 CPU。
- `/proc/<pid>/stat` 或相关信息：主进程 CPU。
- `/proc/<pid>/status`：主进程内存。
- `/sys/class/thermal`：温度。
- NPU/RGA/DDR debugfs 或 sysfs load 信息。

这样即使 metrics JSON 暂时缺少某些字段，Qt 也能显示基础系统负载。

### 6. 历史窗口

Qt 维护约 90 个点的历史数据，用于绘制趋势：

- CPU / APP CPU。
- NPU / RGA。
- Person/PPE IFPS。
- E2E latency / Frame Age。

因为更新周期通常是 1s，所以 90 点大约代表最近 90 秒。这个窗口足够现场观察趋势，又不会占用大量内存。

### 7. UI 布局

`MonitorWindow` 是 QWidget 自绘界面，定时器每秒刷新并 repaint。界面包括：

- 顶部 Header：设备/时间/运行状态。
- KPI cards：系统、内存、NPU、马赛克、推流、温度。
- 六路 stream latency：显示每路状态、延迟、可能的丢包/丢帧。
- stage latency / scheduler：展示输入、合成、编码、推理调度相关阶段。
- trend charts：展示最近一段时间趋势。
- footer：metrics 文件状态、stale 提示等。

当前设计偏 dashboard 风格，适合小屏快速扫视，而不是详细配置工具。

### 8. 竖屏与 framebuffer

`qt_monitor/README.md` 描述该模块面向 5.5 寸竖屏。程序支持：

- `--metrics` 指定 metrics 文件路径。
- `--no-portrait-auto` 禁用自动竖屏适配。
- linuxfb 环境运行。
- systemd service 名称类似 `rk3568_monitor`。

如果 framebuffer 宽大于高，程序会做自动旋转或适配，使 dashboard 更适合竖屏阅读。

### 9. 与主程序的解耦

Qt monitor 只依赖 metrics 文件和系统只读文件：

- 主程序挂了，Qt 可以继续显示 stale。
- Qt 挂了，不影响视频输出、推理和远程运维。
- metrics 文件是双方的低耦合接口。

这比直接把 Qt 嵌入主程序更稳，也更容易独立调试和升级。

### 10. 常见问题定位

| 现象 | 优先检查 |
|---|---|
| 界面显示 stale | metrics 文件 mtime、主程序是否写文件、路径是否一致 |
| 启动黑屏 | linuxfb 环境变量、Qt platform plugin、framebuffer 权限 |
| 指标全为 0 | JSON 字段名是否变更、MonitorMetrics 归一化映射 |
| CPU 高 | repaint 频率、绘制复杂度、字体/曲线绘制、系统采样频率 |
| 显示旋转错误 | framebuffer 宽高、portrait auto、启动参数 |
| 某路状态不准 | `stream_#_*` 字段、RuntimeMonitor per-stream 统计 |

### 11. 源码走读路线

Qt 模块代码量相对小，建议按下面顺序读：

1. `qt_monitor/main.cpp`  
   看命令行参数、metrics 路径、窗口启动和全屏/竖屏逻辑。

2. `qt_monitor/monitor_metrics.h`  
   看 UI 需要哪些数据接口，例如 KPI、stream status、history、stale。

3. `qt_monitor/monitor_metrics.cpp`  
   看 JSON 读取、字段归一化、系统文件采样、历史窗口更新。

4. `qt_monitor/monitor_window.h`  
   看 QWidget 状态、timer 和绘图入口。

5. `qt_monitor/monitor_window.cpp`  
   看 `paintEvent()` 如何拆成 header、cards、stream、latency、trend 等绘制函数。

### 12. Qt 数据契约

Qt 和主程序之间的契约不是 C++ 类，而是 metrics 文件：

```text
文件路径: /tmp/rk3568_app_metrics.json
写入方: RuntimeMonitor
读取方: MonitorMetrics
更新周期: 通常约 1s
stale 阈值: 约 30s
```

字段契约要满足：

- 字段缺失时 UI 有默认值。
- 字段类型异常时不崩溃。
- JSON 解析失败时保留旧值并提示。
- 新字段可以增加，旧字段删除要同步 Qt。
- 时间戳或 mtime 用于判断新鲜度。

### 13. 绘制管线

Qt 每秒刷新大致如下：

```text
QTimer timeout
  -> MonitorMetrics::refresh()
      -> 读取 JSON
      -> 读取系统指标
      -> 更新 history
  -> QWidget::update()
  -> paintEvent()
      -> QPainter
      -> drawHeader
      -> drawKpiCards
      -> drawStreamPanel
      -> drawLatencyPanel
      -> drawTrendCharts
      -> drawFooter
```

绘图层应只做展示，不做重型采样和业务计算。重型计算放到 metrics 层或主程序侧。

### 14. 小屏信息设计

5.5 寸竖屏空间有限，显示内容要有优先级：

1. 当前是否健康。
2. 六路是否在线。
3. Person/PPE 是否还在跑。
4. 温度、内存、NPU/RGA 是否接近瓶颈。
5. 输出 RTSP/马赛克是否稳定。
6. metrics 是否 stale。

不适合小屏承载的内容：

- 大量日志。
- 复杂配置编辑。
- 高危远程命令。
- 长时间历史分析。

这些应交给 Web 控制台、SSH 或离线报告。

### 15. 本地开发测试方法

没有板端屏幕时，可以用样例 metrics 文件测试：

```text
qt_monitor_app --metrics /tmp/rk3568_app_metrics.json
```

可以构造几类 JSON：

- 正常六路在线。
- 某一路 stale。
- NPU warning。
- 内存 critical。
- scheduler rejects 增长。
- JSON 字段缺失。
- 文件超过 30s 未更新。

这样能在开发机上验证 UI 的容错，不需要每次都上板。

### 16. UI 与运维边界

Qt monitor 当前定位是“显示”，不是“控制”。如果未来要增加控制按钮，也要经过远程运维同等级安全设计：

- 认证。
- 授权。
- 审计。
- 幂等。
- 回滚。
- 健康门控。

尤其是 restart、reboot、模型切换、配置写入，不能因为在本地屏上点一下就绕过安全流程。

### 17. 模块验收检查表

- metrics 文件存在且更新时 UI 正常刷新。
- metrics 超过 stale 阈值时 UI 明确提示。
- JSON 缺字段或字段类型异常时 UI 不崩溃。
- 六路 stream 状态、延迟和推理指标能独立显示。
- 竖屏和横屏 framebuffer 都能布局合理。
- Qt 进程退出不影响主程序。
- 主程序退出后 Qt 能继续显示 stale，而不是假装健康。
- UI 不展示密码、token、证书等敏感信息。
- 绘制刷新不会造成明显 CPU 压力。

## 第二部分：笔试与面试题

### 笔试题

1. Qt monitor 为什么通过 metrics JSON 与主程序通信？  
   参考要点：低耦合、进程隔离、主程序不依赖 UI、Qt 可独立重启。

2. metrics stale 是如何判断的？  
   参考要点：检查 `/tmp/rk3568_app_metrics.json` 修改时间，超过阈值显示 stale。

3. 为什么 UI 层不应直接访问所有业务对象？  
   参考要点：线程安全复杂、耦合高、容易影响实时主链。

4. 90 点历史窗口适合展示什么？  
   参考要点：最近趋势、负载波动、延迟变化，不适合长期存储分析。

5. Qt monitor 可以补充读取哪些系统文件？  
   参考要点：`/proc/stat`、`/proc/<pid>/status`、thermal sysfs、NPU/RGA/DDR load。

6. 如果 JSON 字段新增，Qt 端应如何兼容？  
   参考要点：缺省值、类型检查、字段归一化层、避免 UI 崩溃。

7. 为什么 Qt monitor 挂掉不应影响视频主程序？  
   参考要点：职责分离；Qt 是观测层，不是控制主链。

8. 小屏 dashboard 相比完整 Web 控制台有什么特点？  
   参考要点：信息密度高、只看关键指标、少交互、适合现场巡检。

9. linuxfb 部署需要关注哪些问题？  
   参考要点：framebuffer 设备权限、Qt platform plugin、分辨率、旋转、字体。

10. 指标归一化层的作用是什么？  
    参考要点：隔离 JSON 结构变化，简化绘图层访问。

### 相关八股题

1. Qt 的事件循环负责什么？  
   参考要点：分发定时器、输入事件、绘制事件、信号槽和异步回调。

2. `QTimer` 的精度受哪些因素影响？  
   参考要点：系统调度、timer 类型、事件循环阻塞、线程负载和平台后端。

3. QWidget 自绘时 `paintEvent()` 里应该注意什么？  
   参考要点：只做绘制，避免阻塞 I/O；使用 QPainter 状态；控制重绘区域和频率。

4. Qt 信号槽跨线程连接时默认行为是什么？  
   参考要点：同线程多为直接调用；跨线程通常排队到接收者线程事件循环。

5. GUI 程序为什么不能在 UI 线程做重型 I/O 或阻塞调用？  
   参考要点：会阻塞事件循环，导致界面卡顿、定时器延迟和输入无响应。

6. JSON 解析时为什么要做字段存在性和类型检查？  
   参考要点：外部契约可能变化，防止崩溃或错误显示。

7. Linux framebuffer 和桌面窗口系统显示有什么区别？  
   参考要点：framebuffer 更直接但能力有限；桌面窗口系统有合成器、输入和窗口管理。

8. 什么是 stale 数据？监控 UI 为什么要明确显示 stale？  
   参考要点：采样源停止更新但 UI 仍在运行；必须避免把旧状态误判为健康。

9. 高 DPI/小屏 UI 设计要注意哪些工程问题？  
   参考要点：字体可读性、信息密度、触控目标、旋转、文本截断和刷新成本。

10. 监控界面为什么常把控制能力和展示能力分离？  
    参考要点：控制涉及权限、审计和回滚；展示应低风险、可独立重启。

### 面试题

1. 如果 Qt 显示主程序 stale，但 SSH 看主程序进程还在，你会怎么查？  
   参考要点：RuntimeMonitor 是否卡住、写文件路径、权限、磁盘空间、JSON 临时文件 rename。

2. 如何设计 Qt 端对新旧 metrics schema 的兼容？  
   参考要点：版本字段、默认值、字段存在性判断、平滑迁移、日志提示。

3. 如果小屏 CPU 占用过高，你会怎么优化绘制？  
   参考要点：降低刷新率、缓存静态元素、减少抗锯齿曲线、局部重绘、精简系统采样。

4. Qt dashboard 应该展示 p95/p99 还是瞬时值？为什么？  
   参考要点：两者都可有；瞬时值适合现场状态，p95/p99 更能反映稳定性和验收风险。

5. 如果某路视频实际断了但 Qt 还显示绿色，可能是什么问题？  
   参考要点：metrics stale、stream online 逻辑只看连接未看帧增长、stale 阈值不一致。

6. 如何保证 Qt 读取 metrics 时不会读到半截文件？  
   参考要点：主程序临时文件加 rename；Qt 解析失败保留旧值并提示。

7. 如果要增加一个“远程命令状态”面板，你会从哪里取数据？  
   参考要点：RuntimeMonitor/RemoteManager 输出 metrics 字段或独立状态文件，不直接侵入远程命令线程。

8. 为什么不建议 Qt monitor 直接发起高危控制命令？  
   参考要点：本地 UI 权限边界不清；高危命令需要授权、审计、幂等和回滚。

9. 如何在没有 5.5 寸屏的开发机上测试 UI？  
   参考要点：使用 `--metrics` 指向样例 JSON，桌面 Qt 运行，模拟分辨率和 stale。

10. 如果 trend chart 错位或跳变，可能由哪些数据问题导致？  
    参考要点：时间戳不连续、metrics stale、字段类型变化、采样周期不稳定。
