# 运维与监控手册

本文档说明 RK3568 六路视频 AI 巡检终端的验收标准、运行指标、监控方案和故障处理。

## 1. 验收标准

### 1.1 Windows 五路输入验收

```powershell
1..5 | ForEach-Object {
  ffprobe -v error -rtsp_transport tcp `
    -read_intervals %+5 -count_frames -select_streams v:0 `
    -show_entries stream=width,height,avg_frame_rate,nb_read_frames `
    -of default=nw=1 "rtsp://127.0.0.1:8555/camera$_"
}
```

预期结果：每路 `1280×720`、`30/1`，5 秒读帧数约为 150。

### 1.2 板端服务验收

```bash
# 一键状态和端到端健康探测
cd /userdata/rk3568_inspection_terminal
./start_all.sh status
./scripts/board/health_probe.sh

# 硬件状态
/userdata/rk3568_inspection_terminal/scripts/board/board_hardware_status.sh
```

### 1.3 启动日志检查

```bash
tail -f /tmp/rk3568_app_live.log |
  grep -E 'RuntimeStats|Metrics|FrameSync|Thermal|EventRecorder|reconnect'
```

启动日志应显示：
- camera1–5 均连接
- RTSP 检测到 30 FPS
- IMX415 请求和实际帧率约为 30
- `2x3 mosaic topology ready: 6/6`
- MPP 编码器初始化为 `1920x1080@30`

### 1.4 最终 RTSP 验收

```bash
ffprobe -v error -rtsp_transport tcp \
  -read_intervals %+10 -count_frames -select_streams v:0 \
  -show_entries stream=codec_name,profile,width,height,avg_frame_rate,nb_read_frames \
  -of default=nw=1 rtsp://127.0.0.1:8554/result
```

预期：

```text
codec_name=h264
profile=High
width=1920
height=1080
avg_frame_rate=30/1
```

### 1.5 WebRTC 验收

Windows 浏览器打开：
- `http://localhost:8889/result`
- `http://192.168.137.1:8889/result`

### 1.6 录像验收

```bash
# 检查录像文件
find /userdata/rk3568_inspection_terminal/data/records \
  -maxdepth 1 -type f -ls

# 验证录像内容
ffprobe -v error -select_streams v:0 \
  -show_entries stream=codec_name,width,height,duration \
  /userdata/rk3568_inspection_terminal/data/records/<FILE>.mp4
```

### 1.7 MQTT 与云端录像上传验收

```bash
# MQTT 消息
mosquitto_sub -h 127.0.0.1 -t 'rk3568/#' -v

# 云端上传默认关闭；仅在服务端已配置设备 HMAC 密钥后启用。
grep -A12 '^\[record_upload\]' \
  /userdata/rk3568_inspection_terminal/config/sensors.ini

# 云端健康检查和录像目录（WSL/服务器侧）
curl -fsS http://127.0.0.1:5000/api/healthz
find /path/to/RK3568_workspace/cloud_server/data/recordings -maxdepth 3 -type f
```

## 2. 运行指标说明

### 2.1 RuntimeStats 日志

主程序每 5 秒输出一条 `[RuntimeStats]` JSON。常用字段：

| 字段 | 含义 | 健康参考 |
|------|------|----------|
| `cameraN.fps` | RTSP 处理帧率 | ~30 |
| `decode_queue_depth` | 当前解码就绪队列 | 0-1，瞬时 2 可接受 |
| `decode_queue_limit` | 队列硬上限 | 当前 8 |
| `decode_ready_age_ms` | 硬解完成到消费的驻留时间 | 少量帧周期内 |
| `decode_latency_drop_total` | 主动追新丢弃的旧帧 | 可缓慢增长 |
| `mosaic.output_fps` | 合成时钟 | ~30 |
| `mosaic.encoded_fps` | MPP 编码速率 | ~30 |
| `mosaic.sent_fps` | RTSP 发送速率 | ~30 |
| `mosaic.frame_age_ms` | 当前被编码帧的内部年龄 | <100ms |
| `frame_queue_depth` | 待编码帧 | 通常 0 |
| `rtsp_queue_depth` | 待发送 H.264 包 | 通常 0 |
| `rtsp_packet_drops` | 输出包队列丢弃 | 稳定网络下为 0 |

**注意**：单次 5 秒窗口可能显示 27–31 FPS。判断异常应观察多个窗口和累计帧数。

### 2.2 T0~T4 管线延迟

| 延迟字段 | 含义 | 健康参考 |
|----------|------|----------|
| `source_enc_avg_ms` | T1-T0：源端编码耗时 | <50ms |
| `net_dec_avg_ms` | T2-T1：网络+解码耗时 | <50ms |
| `dec_to_select_avg_ms` | T3-T2：解码到选帧 | <20ms |
| `capture_to_select_avg_ms` | T3-T0：采集到选帧 | <100ms |
| `select_to_render_avg_ms` | T4-T3：选帧到编码 | <30ms |
| `total_e2e_avg_ms` | T4-T0：端到端延迟 | <200ms |

### 2.3 推理指标

| 字段 | 含义 | 健康参考 |
|------|------|----------|
| `scheduler.taken` | 调度器接受的任务数 | - |
| `scheduler.rejected` | 调度器拒绝的任务数 | 0 |
| `scheduler.utilization` | 应用侧 NPU worker 最近 1 秒忙碌占比，不等同于 devfreq NPU 占用率 | <80% |
| `result_store.published` | 发布到 ResultStore 的结果数 | - |

### 2.4 六路流指标

| 字段 | 含义 |
|------|------|
| `streams[N].fps` | 各路处理帧率 |
| `streams[N].queue_depth` | 各路解码队列深度 |
| `streams[N].drops` | 各路丢帧数 |
| `streams[N].person_attempts` | 各路 Person 检测尝试数 |
| `streams[N].person_published` | 各路 Person 检测发布数 |
| `streams[N].ppe_attempts` | 各路 PPE 检测尝试数 |
| `streams[N].ppe_published` | 各路 PPE 检测发布数 |

## 3. 监控方案

### 3.1 RuntimeMonitor 指标收集

RuntimeMonitor 是应用级指标的唯一采集与 JSON 组装出口，每 1 秒刷新文件；
`MetricsFileWriter` 只负责原子落盘，不维护第二套统计状态。每 5 秒输出一次重日志：
- 日志：`[RuntimeStats]` 格式
- 文件：`/tmp/rk3568_app_metrics.json`

JSON 输出示例：

```json
{
  "timestamp_ms": 1753523456789,
  "cpu_temperature_c": 52.5,
  "cpu_usage_percent": 32.1,
  "memory_usage_percent": 45.8,
  "disk_usage_percent": 23.4,
  "network_online": true,
  "external_rtsp_online": true,
  "imx415_online": true,
  "external_rtsp_frames": 15420,
  "imx415_frames": 15435,
  "models": [
    {"name": "coco", "count": 234, "last_us": 32000, "average_us": 31500, "max_us": 45000},
    {"name": "fire", "count": 0, "last_us": 28000, "average_us": 27500, "max_us": 38000},
    {"name": "ppe", "count": 156, "last_us": 30000, "average_us": 29500, "max_us": 42000},
    {"name": "spare", "count": 0, "last_us": 0, "average_us": 0, "max_us": 0}
  ],
  "latency": {
    "source_enc_avg_ms": 35,
    "net_dec_avg_ms": 42,
    "dec_to_select_avg_ms": 12,
    "capture_to_select_avg_ms": 89,
    "select_to_render_avg_ms": 18,
    "total_e2e_avg_ms": 149
  },
  "health": {
    "level": "healthy",
    "message": "All systems operational",
    "warnings": [],
    "criticals": []
  }
}
```

### 3.2 HealthSupervisor 健康监控

HealthSupervisor 执行多维度健康检查：

| 检查项 | 指标 | 告警阈值 | 严重阈值 |
|--------|------|----------|----------|
| NPU 温度 | `/sys/class/thermal/thermal_zone*/temp` | >60°C | >75°C |
| 内存使用率 | `/proc/meminfo` | >80% | >95% |
| 解码队列深度 | 运行时统计 | >5 | >7 |
| 帧龄 | 内部计时 | >200ms | >500ms |
| 推理延迟 | RKNN 执行计时 | >200ms | >500ms |
| 推理成功率 | 成功/总数 | <80% | <50% |

健康等级：
- `healthy`：所有指标正常
- `warning`：部分指标接近阈值
- `critical`：有指标超过严重阈值
- `unknown`：无法获取指标

### 3.3 board_hardware_status.sh 综合监控脚本

```bash
/userdata/rk3568_inspection_terminal/scripts/board/board_hardware_status.sh
```

输出内容：
- 系统概览：CPU/RAM/存储/网络
- NPU/RGA/DDR 状态
- 温度监控
- 推理延迟表格
- T0~T4 管线延迟表格
- 健康状态摘要
- 六路流状态表格

## 4. 故障处理

### 4.1 延迟逐渐增大

检查重点：
1. Windows FFmpeg 命令是否包含 `-rtbufsize 4M`
2. `decode_queue_depth` 是否长期大于 1
3. `decode_ready_age_ms` 是否持续增大
4. `mosaic.frame_age_ms` 是否持续增大
5. 是否存在多个 FFmpeg 或 MediaMTX 实例

处理方法：
- 确认 Windows FFmpeg 配置
- 重启板端服务
- 关闭并重新打开 WebRTC 页面

### 4.2 RTSP 流离线

```bash
# 板端测试网络
ping -c 3 192.168.137.1
nc -vz 192.168.137.1 8555

# 检查 Windows MediaMTX 状态
ffprobe -v error -rtsp_transport tcp \
  rtsp://192.168.137.1:8555/camera1

# 检查板端日志
journalctl -u rk_video_ai.service -b --no-pager |
  grep -E 'camera[1-5]|open input failed|reconnect|OFFLINE'
```

### 4.3 只有 25 FPS

1. 确认摄像头能力：
```powershell
ffmpeg -hide_banner -list_options true `
  -f dshow -i video="Integrated Camera"
```

2. 检查板端日志：
```bash
journalctl -u rk_video_ai.service -b --no-pager |
  grep -E 'detected frame rate|frame rate requested|actual'
```

3. 确认所有配置都是 30 FPS：Windows 输入、IMX415、合成、编码。

### 4.4 WebRTC 无画面但 RTSP 正常

```bash
# 检查 WSL MediaMTX
systemctl --user status rk_mediamtx.service --no-pager
ss -ltnp | grep ':8889\b'
ss -lunp | grep ':8189\b'
```

确认 `8889/TCP` 和 `8189/UDP` 可达，并检查 `webrtcAdditionalHosts` 配置。

### 4.5 MQTT 一直重连或 pending_upload 增长

```bash
cd /userdata/rk3568_inspection_terminal
./scripts/board/health_probe.sh
systemctl status mosquitto.service --no-pager
nc -z -w 2 127.0.0.1 1883
```

当前配置启用 `mqtt.disable_when_local_broker_missing=true`。如果本地 Mosquitto 未安装或未监听，
程序会禁用本次上传线程并在 RuntimeStats 中输出
`mqtt.disabled_due_missing_local_broker=true`；安装并启动 `mosquitto.service` 后，重启程序即可恢复上报。

板端无法直连公网时，可通过主机 VPN 代理安装依赖：

```bash
cd /userdata/rk3568_inspection_terminal
RK3568_APT_PROXY=http://192.168.137.1:7890 ./scripts/board/install_board_services.sh
```

### 4.6 主程序异常退出

```bash
# 检查服务状态
systemctl status rk_video_ai.service --no-pager

# 查看日志
journalctl -u rk_video_ai.service -b -n 200 --no-pager

# 检查 core dump
coredumpctl list rk3568_inspection_terminal
```

### 4.7 动态库缺失

```bash
export LD_LIBRARY_PATH=/userdata/rk3568_inspection_terminal/lib:$LD_LIBRARY_PATH
ldd /userdata/rk3568_inspection_terminal/bin/rk3568_inspection_terminal |
  grep 'not found'
```

处理方法：重新部署完整 tar 包。

### 4.8 IMX415 画面很暗或偏色

```bash
test -f /etc/iqfiles/imx415_CMK-OT1522-FG3_CS-P1150-IRC-8M-FAU.json
systemctl status rkaiq_3A.service --no-pager
v4l2-ctl -d /dev/video0 --get-ctrl exposure,analogue_gain
```

`analogue_gain=0` 且曝光打满时，通常是 IQ/3A 未生效。部署包已包含 IMX415 IQ 文件，
`./start_all.sh` 和安装脚本会自动补到 `/etc/iqfiles/`。如果画面只是偏冷或偏灰，需要基于实拍样张继续做 IQ/AWB 调整，不能通过降低画质参数规避。

### 4.9 录像占用过大

```bash
# 检查录像大小
du -sh /userdata/rk3568_inspection_terminal/data/records
find /userdata/rk3568_inspection_terminal/data/records \
  -maxdepth 1 -type f | wc -l
```

默认配置：最多 200 个文件、总量 4096 MB，并至少保留 512 MB 空闲空间。

## 5. 升级与回滚

### 5.1 常规升级

1. 在 WSL 重新交叉编译和打包
2. 校验 tar 包 SHA256
3. 上传到 `/userdata`
4. 备份当前 `bin/` 和 `config/`
5. 停止服务
6. 解包覆盖程序文件
7. 运行安装脚本并重新启动
8. 完成验收

**注意**：数据目录不会包含在部署 tar 包内，正常覆盖安装不会删除已有录像或已排队的上传文件。

### 5.2 回滚

```bash
systemctl stop rk_video_ai.service
cp -a /userdata/rk3568_rollback/<BACKUP>/bin \
  /userdata/rk3568_rollback/<BACKUP>/config \
  /userdata/rk3568_inspection_terminal/
systemctl start rk_video_ai.service
```

### 5.3 清理

```bash
cd /userdata/rk3568_inspection_terminal
./scripts/board/clean_board_install.sh
```

**警告**：清理脚本会删除整个安装目录，包括录像和旧版数据。执行前必须先备份。

## 6. 日常运维检查

### 6.1 云端检查

```bash
cd "$HOME/RK3568_workspace/cloud_server"
./start.sh status
./start.sh logs
curl -s http://127.0.0.1/api/status
mosquitto_sub -h 127.0.0.1 -t 'devices/+/status' -v
mosquitto_sub -h 127.0.0.1 -t 'devices/+/ota/#' -v
```

### 6.2 板端检查

```bash
# 服务状态
cd /userdata/rk3568_inspection_terminal
./start_all.sh status
./scripts/board/health_probe.sh

# 最近日志
journalctl -u rk_video_ai.service -b -n 200 --no-pager

# 诊断包
find /userdata/rk3568_inspection_terminal/diagnostics \
  -maxdepth 1 -type f -printf '%TY-%Tm-%Td %TH:%TM %s %p\n'
```

### 6.3 长时间稳定性采样

```bash
cd /userdata/rk3568_inspection_terminal
nohup ./scripts/board/stability_watch.sh 86400 300 \
  > /tmp/rk3568_stability_watch.log 2>&1 &
```

采样目录默认在 `data/stability/<run_id>/`。每次采样保存健康探测、运行 JSON、进程内存、
磁盘、负载和 IMX415 曝光/增益。24/72 小时结论必须基于这些文件或等价监控证据，不能只凭短跑日志判定。

## 7. 相关文档

- [README.md](../README.md) - 项目概述与快速开始
- [ARCHITECTURE.md](ARCHITECTURE.md) - 系统架构详解
- [DEPLOYMENT.md](DEPLOYMENT.md) - 完整部署手册
- [REMOTE_MANAGEMENT.md](REMOTE_MANAGEMENT.md) - 远程 OTA 与运维
