# RK3568 项目看门狗与自动重连机制分析

## 1. 文档目的

本文档面向当前仓库实现，详细分析以下两个核心稳定性机制：

1. 看门狗机制（硬件看门狗、健康监控、服务重启）
2. 自动重连机制（RTSP 输入、RTSP 输出、MQTT 数据上报、MQTT 命令通道、OTA 健康门控）

目标是回答三个问题：

1. 机制由哪些模块实现
2. 触发条件和恢复路径是什么
3. 如何验证其有效性

---

## 2. 总体设计

项目采用分层自愈策略，而不是单点容错：

1. 进程内防护层
- runtime_monitor 周期采样与喂狗
- HealthSupervisor 阈值评估与告警

2. 链路恢复层
- RTSP 输入断流重连
- RTSP 输出写失败重连
- MQTT 连接断开重连

3. 进程与版本恢复层
- systemd 异常退出自动拉起
- OTA 健康门控失败自动回滚

该策略可以覆盖从短时网络抖动到进程崩溃、再到错误版本发布的大部分故障场景。

---

## 3. 看门狗机制实现

## 3.1 配置入口

看门狗配置位于：
- config/sensors.ini

关键项：
- [watchdog].enable
- [watchdog].device
- [watchdog].timeout_sec

当前默认：enable=false（故障定位阶段通常先关闭硬件复位，保留现场）。

## 3.2 硬件看门狗流程

实现文件：
- src/app/runtime_monitor.cpp

核心流程：

1. 启动时读取 INI，若 enable=true，则打开 /dev/watchdog
2. 通过 ioctl(WDIOC_SETTIMEOUT) 设置超时
3. 主循环每秒调用 WDIOC_KEEPALIVE 喂狗
4. 进程正常退出前写入字符 V 并关闭 fd，防止误复位

对应函数：
- openWatchdog
- kickWatchdog
- closeWatchdog

## 3.3 主循环调度与信号退出

runtime_monitor 主循环以 200ms tick 运行：

1. 每 200ms 检查停止标记
2. 每 1s 采集运行指标并喂狗
3. 每 5s 输出重日志

收到 SIGINT 或 SIGTERM 后，设置 g_stop=true，主循环退出，执行：

1. closeWatchdog
2. AppInitializer::shutdown（逆序释放）

## 3.4 HealthSupervisor 健康评估

实现文件：
- src/monitoring/health_supervisor.cpp

该模块不是硬件复位器，而是健康评估和告警器。评估维度包括：

1. NPU 温度
2. 内存使用率
3. 推理平均延迟
4. 推理成功率
5. 各路队列深度
6. 各路丢帧速率
7. 各路 Person/PPE 推理活动度

输出：
- Healthy
- Warning
- Critical

其作用是提前发现系统退化，避免问题发展到硬件看门狗触发复位。

## 3.5 systemd 关系

当前服务文件：
- systemd/rk_video_ai.service

配置为：
- Type=simple
- Restart=on-failure
- RestartSec=3

代码中存在 sd_notify("WATCHDOG=1") 心跳发送逻辑，但服务未配置 Type=notify 和 WatchdogSec，因此 systemd 看门狗未形成完整闭环。当前主要依赖：

1. 硬件看门狗
2. systemd 异常重启

---

## 4. 自动重连机制实现

## 4.1 RTSP 输入重连（可见光输入主链）

主要文件：
- src/video/input/stream_loader.cpp
- src/video/input/visible_rtsp_pipeline.cpp

分两层重连：

1. FFmpeg 参数层
- reconnect=1
- reconnect_delay_max=5

2. 线程状态机层
- StreamLoader::operator() 检测 status
- status 非零触发 close -> wait -> open
- 指数退避：1s -> 2s -> 4s -> ... -> 30s 上限
- listener 模式使用更短退避

细节：
- read_frame 内部先做短重试（最多 10 次，每次 2ms）
- 失败后回到外层状态机统一重连

## 4.2 RTSP 输出重连（结果流推送）

主要文件：
- src/video/output/encoded_media_service.cpp

核心策略：

1. 写包失败后关闭 writer
2. 进入 waiting_for_key 状态
3. 至少等待 2s 后再尝试重连
4. 仅从下一个关键帧 IDR 恢复发送

额外稳态策略：

1. 队列溢出时不主动断连接
2. 标记 waiting_for_key
3. 触发下一帧强制 IDR 重同步

这样可以避免频繁断开导致播放器长时间黑屏。

## 4.3 MQTT 数据上报重连

主要文件：
- src/network/telemetry/mqtt_uploader.cpp
- config/sensors.ini

机制组合：

1. 预检查（本地 broker 缺失快速禁用）
- disable_when_local_broker_missing=true 时
- 如果 host 指向本地且端口不可连，直接禁用上传线程

2. 库级重连
- mosquitto_reconnect_delay_set(1, 30, exponential=true)

3. 业务线程重连
- uploadLoop 检测 connected 状态
- 失败后指数退避 + jitter
- 参数来自 INI：
  - reconnect_backoff_min_ms
  - reconnect_backoff_max_ms
  - reconnect_jitter_ms

4. 在线状态语义
- 连接成功上报 online=true
- 通过 will message 兜底上报 online=false

## 4.4 MQTT 命令通道重连（远程控制链路）

主要文件：
- src/remote/transport/mqtt_command_listener.cpp

机制：

1. mqttLoop 中若 disconnected，则尝试 connectBroker
2. 失败后等待 5s 再试
3. 同时启用 mosquitto 自动重连参数
4. 连接成功后重新订阅 command 和 config 主题

因此命令链具备掉线后自恢复能力。

## 4.5 启动失败重试（初始化阶段）

主要文件：
- src/app/app_initializer.cpp

对于 Camera 管线、IMX415 管线、Mosaic 管线，首次 start 失败后会调用 retry，按指数退避尝试再次启动。

该机制覆盖的是启动期异常，不替代运行期重连。

## 4.6 OTA 健康门控与回滚

主要文件：
- src/edge_agent/edge_agent.py
- scripts/board/health_probe.sh

流程：

1. OTA 发布后启动候选版本
2. 执行 _health_gate（多次执行 health_probe）
3. 若门控失败，自动回滚到旧版本
4. 回滚后再次健康检查

这层是版本级自愈机制，防止错误包长时间在线。

---

## 5. 典型故障场景时序

## 5.1 RTSP 输入断流

1. av_read_frame 失败
2. read_frame 多次短重试仍失败
3. status 非零，执行 close
4. backoff 等待后 open
5. 连接恢复后继续处理

## 5.2 结果流推送失败

1. writer.write 失败
2. close writer，waiting_for_key=true
3. 等待 next_reconnect 时间点
4. 下一个 IDR 到来后重连并恢复发送

## 5.3 MQTT 本地 Broker 异常

1. 上传线程检测到 disconnected
2. 按退避策略重连
3. 若配置要求本地 broker 且本地端口根本不可达，可在启动阶段直接禁用上传线程，避免空耗

## 5.4 OTA 版本不健康

1. 升级后启动新版本
2. health_probe 连续失败
3. 自动回滚 current -> previous
4. 旧版本重新启动并通过健康门控

---

## 6. 可观测性与诊断点

## 6.1 运行日志关键字

1. StreamLoader
- input unavailable
- Reconnecting

2. RtspOutput
- packet queue overflow
- write failed, reconnecting at next IDR

3. MQTT
- reconnect_attempts
- connected / disconnected

4. Health
- health_level
- health_message
- health_warnings / health_criticals

## 6.2 健康探针

脚本：
- scripts/board/health_probe.sh

检查范围：

1. 关键进程是否存在
2. IMX415 与 3A 状态
3. 指标文件是否新鲜
4. 输出 RTSP 编码参数是否符合预期
5. MQTT broker 可达性

这既用于人工巡检，也用于 OTA 健康门控。

---

## 7. 当前实现特点与改进建议

## 7.1 已有优势

1. 不是单点重连，而是多链路独立重连
2. 软硬结合：健康评估 + 硬件看门狗
3. 具备版本级回滚，能防止坏版本持续在线
4. 关键策略可配置（超时、退避、jitter、门控次数）

## 7.2 可继续完善

1. systemd 看门狗闭环
- 若要启用 systemd 看门狗，建议服务改为 Type=notify 并配置 WatchdogSec，与 runtime_monitor 的 sd_notify 心跳形成完整链路

2. 重连策略统一建模
- 当前不同链路由不同模块各自管理，可抽象统一的 backoff policy 便于调参与观测

3. 告警升级策略
- HealthSupervisor 可继续补充告警抑制窗口和恢复确认窗口，减少抖动告警

---

## 8. 验证清单（实机）

建议按以下最小集合做验证：

1. 看门狗开关验证
- [watchdog].enable=false 时，应用退出不触发复位
- enable=true 时，主循环卡死可触发硬件复位

2. RTSP 输入断流恢复
- 人工断开 cameraN 源，观察 backoff 重连与恢复时间

3. RTSP 输出故障恢复
- 暂停上游 MediaMTX，观察 writer 失败、等待 IDR、恢复推流

4. MQTT 断网恢复
- 关闭 broker 或断网，观察 reconnect_attempts 与恢复后在线消息

5. OTA 回滚
- 发布故障包，确认 health_gate 失败后自动回滚并恢复旧版本

---

## 9. 结论

本项目的稳定性机制是工程化分层设计：

1. 短故障靠链路重连自愈
2. 进程故障靠 systemd 拉起
3. 死锁级故障靠硬件看门狗兜底
4. 版本故障靠健康门控与回滚止损

该设计优于单一重启策略，适合长期运行的端侧视频 AI 系统。