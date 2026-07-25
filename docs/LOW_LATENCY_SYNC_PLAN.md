# 双路视频低延迟与帧同步可执行优化方案

本文档面向当前 RK3568 双路视频项目，目标是在“不修改代码”的前提下，通过配置、测试方法、源头参数和部署策略，把端到端延迟从约 200ms 尽量压低，并把两路画面时间差尽量收敛。

## 1. 执行目标

### 1.1 当前状态

当前观测：

```text
端到端延迟：约 200ms
双路画面时间差：约 45ms
```

当前配置偏向“稳定抗抖”，不是极限低延迟。

### 1.2 优化目标

分为三个目标档位：

| 档位 | 端到端延迟目标 | 双路画面差目标 | 说明 |
|---|---:|---:|---|
| 稳妥低延迟 | 120~140ms | 15~25ms | 推荐第一阶段落地 |
| 激进低延迟 | 100~120ms | 10~15ms | 允许更多丢帧和卡顿 |
| 工程强保证 | <100ms | <10ms | 需要源头同步/时间戳标定/硬件同步 |

结论先行：

```text
不改代码时，可以尝试把端到端压到 100~140ms。
但双路真实曝光时间稳定小于 10ms，不能只靠现有软件配置保证。
```

## 2. 优化前准备

### 2.1 备份当前配置

在项目根目录执行：

```bash
cd /home/saturday/RK3568_workspace
cp config/sensors.ini config/sensors.ini.backup.$(date +%Y%m%d_%H%M%S)
```

### 2.2 确认当前关键配置

查看当前延迟相关参数：

```bash
grep -nE "loader_max_ready_depth|loader_rtbufsize_bytes|loader_max_delay_us|pull_interval_ms|rtsp_packet_queue_size|threshold_ms|queue_depth|source_stale_ms|fps|draw_overlay" config/sensors.ini
```

当前重点关注这些项：

```ini
[video_source_external]
pull_interval_ms
loader_max_ready_depth
loader_rtbufsize_bytes
loader_max_delay_us

[mosaic_stream]
fps
stream_queue_size
stream_consume_latest_only
rtsp_packet_queue_size
draw_overlay

[sync]
threshold_ms
queue_depth
source_stale_ms
```

### 2.3 建议记录基线数据

调整前先记录 3~5 分钟基线：

```text
1. 端到端延迟平均值
2. 端到端延迟最大值
3. 双路画面差平均值
4. 双路画面差最大值
5. 输出 FPS
6. 丢帧率
7. 是否有明显卡顿
8. RTSP 是否断流/重连
```

如果当前画面叠加层已有 `LAT`、`DROP`、`FPS`，优先记录这些指标。

## 3. 第一阶段：稳妥低延迟配置

第一阶段目标是明显降低延迟，同时尽量保持稳定。

### 3.1 修改配置

编辑：

```bash
vim config/sensors.ini
```

将以下配置调整为：

```ini
[video_source_external]
pull_interval_ms = 1
loader_max_ready_depth = 2
loader_rtbufsize_bytes = 262144
loader_max_delay_us = 20000

[mosaic_stream]
stream_queue_size = 1
stream_drop_oldest_when_full = true
stream_consume_latest_only = true
rtsp_packet_queue_size = 2

[sync]
enabled = true
threshold_ms = 15
queue_depth = 2
source_stale_ms = 200
```

不建议第一阶段修改 `fps`。如果当前 IMX415 稳定为 25fps，则先保持：

```ini
[mosaic_stream]
fps = 25
```

### 3.2 重启服务

如果项目是 systemd 部署，按实际服务名重启。例如：

```bash
sudo systemctl restart rk3568_inspection_terminal
```

如果服务名不确定，可查看：

```bash
systemctl list-units --type=service | grep -i rk
```

如果是手动运行，则停止当前程序后重新启动。

### 3.3 接收端使用低延迟播放

使用普通播放器测试会把播放器缓存算进去，不利于判断板端优化效果。

建议使用：

```bash
ffplay -fflags nobuffer \
       -flags low_delay \
       -framedrop \
       -probesize 32 \
       -analyzeduration 0 \
       -sync ext \
       rtsp://192.168.137.1:8554/result
```

如果使用 VLC：

```text
网络缓存建议设置为 50~100ms。
```

### 3.4 验收指标

连续运行 10 分钟，记录：

```text
端到端延迟：目标 120~140ms
双路画面差：目标 15~25ms
输出 FPS：接近配置 fps
画面：允许少量丢帧，不应持续卡顿
RTSP：不应频繁断流重连
```

### 3.5 通过/不通过判断

通过条件：

```text
端到端延迟明显低于原 200ms；
画面差低于原 45ms；
画面不卡死；
丢帧率可接受。
```

不通过处理：

| 问题 | 处理 |
|---|---|
| 画面频繁卡顿 | 将 `loader_max_ready_depth` 从 2 改回 3 或 4 |
| RTSP 易断 | 将 `loader_rtbufsize_bytes` 从 262144 改为 524288 |
| 双路经常配不上 | 将 `threshold_ms` 从 15 改为 20 |
| 输出端卡顿 | 将 `rtsp_packet_queue_size` 从 2 改为 3 |

## 4. 第二阶段：激进低延迟配置

只有第一阶段稳定后，才建议进入第二阶段。

### 4.1 修改配置

```ini
[video_source_external]
pull_interval_ms = 1
loader_max_ready_depth = 1
loader_rtbufsize_bytes = 131072
loader_max_delay_us = 10000

[mosaic_stream]
stream_queue_size = 1
stream_drop_oldest_when_full = true
stream_consume_latest_only = true
rtsp_packet_queue_size = 1
draw_overlay = false

[sync]
enabled = true
threshold_ms = 10
queue_depth = 2
source_stale_ms = 100
```

说明：

- `loader_max_ready_depth = 1`：只保留最新解码帧，降低输入积压；
- `loader_max_delay_us = 10000`：把外部流最大延迟压到 10ms 级别；
- `rtsp_packet_queue_size = 1`：输出端不堆包；
- `threshold_ms = 10`：严格限制同步窗口；
- `draw_overlay = false`：先关闭叠加绘制，排除 OSD 对极限延迟测试的影响。

### 4.2 验收指标

连续运行 10 分钟：

```text
端到端延迟：目标 100~120ms
双路画面差：目标 10~15ms
输出 FPS：允许轻微波动
丢帧：允许增加
卡顿：不应持续超过 1 秒
```

### 4.3 不通过处理

| 问题 | 回退项 |
|---|---|
| 画面明显断续 | `loader_max_ready_depth = 2` |
| 输出 RTSP 不平滑 | `rtsp_packet_queue_size = 2` |
| 双路经常黑/离线 | `source_stale_ms = 200` |
| 同步失败过多 | `threshold_ms = 15` |
| 需要检测框显示 | `draw_overlay = true` |

如果第二阶段不稳定，建议回退到第一阶段配置，不建议在现场长期使用极限配置。

## 5. 外部流源头优化

如果外部推流端本身有较大编码缓存，板端无法单独把端到端压到 100ms。

### 5.1 外部编码器要求

外部流源头建议满足：

```text
无 B 帧
低延迟编码模式
短 GOP
小 VBV buffer
实时 flush packet
尽量关闭额外发送缓存
```

### 5.2 FFmpeg 推流参考参数

如果外部源使用 FFmpeg，可参考：

```bash
ffmpeg -re \
  -i input.mp4 \
  -c:v libx264 \
  -preset ultrafast \
  -tune zerolatency \
  -g 25 \
  -bf 0 \
  -fflags nobuffer \
  -flush_packets 1 \
  -f mpegts \
  "tcp://板端IP:5000?tcp_nodelay=1"
```

如果是摄像头实时采集，应尽量去掉会增加缓存的滤镜、转码和复杂封装。

### 5.3 硬件编码器检查项

如果外部源使用硬件编码器，检查是否有：

```text
low latency = on
zero latency = on
B frame = 0
GOP = fps 或更短
CBR low delay
VBV buffer size 小
slice 或 low-delay mode
```

## 6. 双路 10ms 对齐的执行方案

### 6.1 先做软件窗口收敛

第一阶段：

```ini
[sync]
threshold_ms = 15
queue_depth = 2
```

第二阶段：

```ini
[sync]
threshold_ms = 10
queue_depth = 2
```

观察画面：

```text
如果双路动作边沿明显更接近，说明软件同步窗口有效；
如果仍固定相差 20~40ms，说明主要问题可能是源头固定延迟。
```

### 6.2 做外部流 offset 标定

这是把 45ms 降到 10ms 的关键步骤之一。

#### 标定工具

任选一种：

```text
LED 闪烁器
手机秒表
屏幕黑白闪烁页面
机械摆臂/快速移动物体
```

推荐 LED 或屏幕黑白闪烁，因为边沿更明显。

#### 标定步骤

1. 让外部流和 IMX415 同时拍摄同一个变化目标；
2. 使用当前低延迟配置运行系统；
3. 在接收端录制最终拼接画面 30~60 秒；
4. 逐帧观察同一次闪烁或动作边沿在两路画面中出现的帧序；
5. 统计至少 20 次事件。

#### 计算方法

如果输出为 25fps：

```text
1 帧 = 40ms
0.5 帧 ≈ 20ms
0.25 帧 ≈ 10ms
```

如果输出为 30fps：

```text
1 帧 ≈ 33.3ms
0.5 帧 ≈ 16.7ms
0.3 帧 ≈ 10ms
```

记录表格：

| 事件编号 | RTSP 出现帧 | IMX415 出现帧 | 差值 |
|---:|---:|---:|---:|
| 1 | 100 | 99 | RTSP 晚 1 帧 |
| 2 | 145 | 144 | RTSP 晚 1 帧 |
| 3 | 201 | 200.5 | RTSP 晚约 0.5 帧 |

得到结论：

```text
RTSP 平均比 IMX415 晚 X ms
抖动范围 ±Y ms
```

#### 判断标准

| 结果 | 说明 | 后续 |
|---|---|---|
| 固定晚 20~40ms，抖动小 | 主要是源头固定延迟 | 后续应加 offset 补偿或源头同步 |
| 差值随机跳动很大 | 网络/编码/缓冲抖动大 | 先优化外部源和网络 |
| 差值已接近 10~15ms | 配置优化有效 | 可进入稳定性测试 |

注意：当前不修改代码时，无法直接配置 `external_offset_ms`。但标定结果可以判断是否值得后续增加时间戳偏移补偿。

## 7. 端到端延迟测试方法

### 7.1 推荐测试方法

使用同一个可见计时源，例如：

```text
手机秒表
网页毫秒计时器
LED 闪烁器
```

测试流程：

1. 让摄像头拍摄计时源；
2. 在接收端显示最终 RTSP 输出；
3. 同一张照片或视频中同时拍到真实计时源和播放器画面；
4. 计算两者时间差。

### 7.2 区分板端延迟和播放器延迟

如果画面 overlay 有 `LAT`，它通常更接近板端内部延迟。

真实用户看到的延迟为：

```text
板端内部延迟
+ 网络传输延迟
+ MediaMTX 缓冲
+ 播放器缓存
+ 显示器刷新延迟
```

因此，测试时必须固定播放器参数，否则每次结果可能不同。

### 7.3 建议记录表

| 配置档 | 平均延迟 | 最大延迟 | 双路平均差 | 双路最大差 | FPS | 丢帧率 | 结论 |
|---|---:|---:|---:|---:|---:|---:|---|
| 原始配置 | 200ms | - | 45ms | - | 25 | - | 基线 |
| 第一阶段 | 120~140ms | - | 15~25ms | - | 25 | - | 待测 |
| 第二阶段 | 100~120ms | - | 10~15ms | - | 25 | - | 待测 |

## 8. 稳定性测试

每个配置档至少测试：

```text
短测：10 分钟
中测：1 小时
长测：8 小时
```

观察内容：

```text
1. 是否断流
2. 是否持续卡顿
3. 是否出现音视频/时间戳异常，虽然当前主要是视频
4. 输出 FPS 是否稳定
5. 丢帧是否持续升高
6. CPU/NPU/RGA/DDR 是否过高
7. 设备温度是否触发降频
```

通过标准建议：

```text
10 分钟测试无明显卡顿，才进入 1 小时；
1 小时无明显异常，才进入 8 小时；
8 小时稳定后，才可作为现场配置候选。
```

## 9. 回滚方案

如果低延迟配置导致现场不稳定，立即恢复备份：

```bash
cp config/sensors.ini.backup.YYYYMMDD_HHMMSS config/sensors.ini
sudo systemctl restart rk3568_inspection_terminal
```

如果备份文件名不确定：

```bash
ls -lh config/sensors.ini.backup.*
```

优先回滚顺序：

```text
1. threshold_ms 从 10/15 回到 45
2. rtsp_packet_queue_size 从 1/2 回到 6
3. loader_max_ready_depth 从 1/2 回到 8
4. loader_max_delay_us 从 10000/20000 回到 100000
5. loader_rtbufsize_bytes 从 131072/262144 回到 1048576
```

## 10. 什么时候必须引入硬件/系统级同步

如果经过低延迟配置后仍满足以下情况：

```text
双路画面长期固定相差 20ms 以上；
或者差值随网络变化大幅波动；
或者业务必须承诺 <=10ms；
```

则应评估系统级同步。

可选方案：

### 10.1 硬件触发同步

两路相机共用同一个触发信号。

适用：

```text
工业相机
可接外触发的图像传感器
需要曝光级同步
```

预期：

```text
可做到毫秒级甚至更低
```

### 10.2 PTP / IEEE 1588

网络相机、交换机、板端均支持 PTP。

适用：

```text
工业网络相机
多设备统一时钟
```

注意：

```text
必须确认码流 PTS 或元数据代表真实采集/曝光时间，而不是编码时间。
```

### 10.3 真实曝光时间戳透传

推流端把真实采集时间戳写入：

```text
H.264 SEI
RTP extension
side-channel metadata
自定义 TCP/UDP 元数据
```

板端按真实采集时间戳配对。

适用：

```text
可以控制外部推流端软件
需要在网络抖动下仍精确同步
```

## 11. 推荐执行顺序

建议严格按以下顺序执行：

```text
Step 1：备份 config/sensors.ini
Step 2：记录原始 3~5 分钟基线
Step 3：应用第一阶段稳妥低延迟配置
Step 4：用 ffplay 低延迟参数测试 10 分钟
Step 5：记录延迟、双路差、FPS、丢帧
Step 6：如果稳定，测试 1 小时
Step 7：如果仍稳定，再进入第二阶段激进配置
Step 8：如果第二阶段不稳定，回退第一阶段
Step 9：做 LED/秒表 offset 标定
Step 10：根据标定结果决定是否需要后续代码级 offset 或硬件同步
```

## 12. 推荐最终落地配置

如果现场网络质量一般，推荐长期使用第一阶段配置：

```ini
[video_source_external]
pull_interval_ms = 1
loader_max_ready_depth = 2
loader_rtbufsize_bytes = 262144
loader_max_delay_us = 20000

[mosaic_stream]
fps = 25
stream_queue_size = 1
stream_drop_oldest_when_full = true
stream_consume_latest_only = true
rtsp_packet_queue_size = 2

[sync]
enabled = true
threshold_ms = 15
queue_depth = 2
source_stale_ms = 200
```

如果现场网络非常稳定，并且更看重实时性，可试运行第二阶段配置：

```ini
[video_source_external]
pull_interval_ms = 1
loader_max_ready_depth = 1
loader_rtbufsize_bytes = 131072
loader_max_delay_us = 10000

[mosaic_stream]
fps = 25
stream_queue_size = 1
stream_drop_oldest_when_full = true
stream_consume_latest_only = true
rtsp_packet_queue_size = 1
draw_overlay = false

[sync]
enabled = true
threshold_ms = 10
queue_depth = 2
source_stale_ms = 100
```

## 13. 最终结论

不修改代码时，推荐可执行目标为：

```text
端到端延迟：100~140ms
双路画面差：10~25ms
```

若要稳定达到：

```text
端到端延迟 < 100ms
双路真实画面差 < 10ms
```

必须同时满足：

```text
低延迟外部流源头
低缓存接收端播放器
小队列板端配置
源头 offset 标定
必要时引入 PTP 或硬件触发同步
```

因此，当前建议先按本文档完成第一阶段和第二阶段配置测试，再根据测试数据决定是否进入代码级 offset 补偿或硬件同步设计。
