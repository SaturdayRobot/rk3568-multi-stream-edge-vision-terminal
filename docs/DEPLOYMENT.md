# 部署操作手册

本文档详细说明 RK3568 六路视频 AI 巡检终端的完整部署流程，包括环境配置、编译构建、板端安装和启动验证。

## 1. 环境要求

### 1.1 硬件要求

| 组件 | 要求 |
|------|------|
| RK3568 板卡 | 正点原子 ATK-DLRK3568 |
| SoC | Rockchip RK3568，4× Cortex-A55，1 TOPS NPU |
| 内存 | ≥ 2GB |
| 存储 | ≥ 8GB（/userdata 分区） |
| 摄像头 | IMX415（板载 V4L2） |

### 1.2 软件要求

| 组件 | 版本/要求 |
|------|-----------|
| 板端系统 | Debian GNU/Linux 11 (bullseye) |
| 板端内核 | Rockchip Linux 5.10.160 |
| 开发主机 | Windows 10/11 + WSL2 Ubuntu 22.04 |
| 架构 | aarch64 (ARM64) |

### 1.3 第三方库版本

| 组件 | 版本 |
|------|------|
| RKNPU 内核驱动 | 0.9.8 |
| RKNN Runtime | 2.3.2 |
| RKNN Server | 2.3.2 |
| Rockchip MPP | 仓库 `lib/mpp/` |
| RGA im2d API | 1.10.1 |
| OpenCV | 4.5.1 |
| FFmpeg | 4.3.1 |
| Mosquitto | 2.0.11 |
| MediaMTX | 1.19.2 |

### 1.4 网络配置

| 节点 | 默认地址 | 端口 |
|------|----------|------|
| Windows/WSL 主机 | `192.168.137.1` | 8555, 8554, 8889, 1883, 80 |
| RK3568 板端 | `192.168.137.2` | - |

## 2. 网络检查

### 2.1 WSL 检查

```bash
# 确认 WSL IP
ip addr

# 测试板端连接
ping -c 3 192.168.137.2

# 检查端口可达性
nc -vz 192.168.137.2 22      # SSH
nc -vz 192.168.137.2 8555    # Windows MediaMTX
```

### 2.2 RK3568 检查

```bash
# 确认板端 IP
ip addr

# 测试主机连接
ping -c 3 192.168.137.1

# 检查端口可达性
nc -vz 192.168.137.1 8555    # Windows MediaMTX
nc -vz 192.168.137.1 8554    # WSL MediaMTX
nc -vz 192.168.137.1 1883    # MQTT Broker
```

## 3. Windows 端配置

### 3.1 安装 FFmpeg

```powershell
winget install --id Gyan.FFmpeg -e
```

重新打开 PowerShell 后检查：

```powershell
ffmpeg -version
ffmpeg -hide_banner -list_devices true -f dshow -i dummy
```

### 3.2 查询摄像头能力

```powershell
ffmpeg -hide_banner -list_options true -f dshow -i video="Integrated Camera"
```

当前验证设备应至少返回：

```text
pixel_format=yuyv422  min s=1280x720 fps=30  max s=1280x720 fps=30
```

### 3.3 安装 MediaMTX

```powershell
New-Item -ItemType Directory -Force C:\Tools\MediaMTX | Out-Null
Copy-Item `
  C:\Users\...\mediamtx_v1.19.2_windows_amd64\mediamtx.exe `
  C:\Tools\MediaMTX\mediamtx.exe
Copy-Item `
  \\wsl.localhost\Ubuntu-22.04\home\saturday\RK3568_workspace\windows\mediamtx.yml `
  C:\Tools\MediaMTX\mediamtx.yml
```

### 3.4 配置防火墙

以管理员 PowerShell 放行板端访问端口：

```powershell
cd \\wsl.localhost\Ubuntu-22.04\home\saturday\RK3568_workspace\windows
powershell.exe -NoProfile -ExecutionPolicy Bypass `
  -File .\configure_mediamtx_firewall.ps1
```

### 3.5 启动 Windows MediaMTX

```powershell
.\windows\start_mediamtx.cmd
```

### 3.6 启动五路摄像头发布

```powershell
cd \\wsl.localhost\Ubuntu-22.04\home\saturday\RK3568_workspace\windows
powershell.exe -NoProfile -ExecutionPolicy Bypass `
  -File .\start_all_cameras.ps1
```

指定其他摄像头：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass `
  -File .\start_all_cameras.ps1 -DeviceName "USB Camera"
```

### 3.7 验证 Windows RTSP

```powershell
Test-NetConnection 127.0.0.1 -Port 8555

ffprobe -v error -rtsp_transport tcp `
  -show_entries stream=codec_name,profile,width,height,avg_frame_rate `
  -of default=nw=1 rtsp://127.0.0.1:8555/camera1
```

### 3.8 停止 Windows 服务

```powershell
# 停止摄像头发布：Ctrl+C
# 停止 MediaMTX
.\windows\stop_mediamtx.cmd
```

## 4. WSL 端配置

### 4.1 启用 systemd

在 `/etc/wsl.conf` 中加入：

```ini
[boot]
systemd=true
```

重新进入 WSL：

```powershell
wsl --shutdown
```

确认 systemd 运行：

```bash
systemctl --user status
```

### 4.2 安装 MediaMTX

```bash
mkdir -p "$HOME/.local/bin"
install -m 0755 /path/to/mediamtx "$HOME/.local/bin/mediamtx"
mediamtx --version  # 预期：v1.19.2
```

### 4.3 安装并启动 MediaMTX 服务

```bash
cd "$HOME/RK3568_workspace"
chmod +x wsl/start_mediamtx.sh wsl/install_wsl_services.sh
./wsl/install_wsl_services.sh
systemctl --user status rk_mediamtx.service --no-pager
```

### 4.4 端口检查

```bash
ss -ltnp | grep -E ':(8554|8889)\b'
ss -lunp | grep ':8189\b'
```

### 4.5 部署远程运维服务（可选）

```bash
# 安装依赖
sudo apt update
sudo apt install -y python3 python3-pip mosquitto nginx curl
python3 -m pip install --user flask flask-cors paho-mqtt gunicorn

# 开发模式
cd "$HOME/RK3568_workspace/cloud_server"
chmod +x start.sh
./start.sh dev

# 生产模式
./start.sh production
./start.sh status
```

## 5. 交叉编译配置

### 5.1 工具链要求

SDK 必须位于 `/home/saturday/rk3568_linux_sdk`，包含：
- `debian/binary` Debian 11 aarch64 sysroot
- GCC 10.3 aarch64 工具链
- 与板端 glibc 2.31 匹配的 CRT、libstdc++ 和系统库

### 5.2 配置视频基线构建

```bash
cd "$HOME/RK3568_workspace"
cmake -S . -B build-aarch64 \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/rk3568-debian11.cmake \
  -DRK3568_SDK_ROOT=/home/saturday/rk3568_linux_sdk \
  -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_SQLITE=ON \
  -DENABLE_MQTT=ON \
  -DENABLE_REMOTE_MANAGEMENT=OFF
```

### 5.3 配置完整运维版本

```bash
cmake -S . -B build-aarch64-remote \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/rk3568-debian11.cmake \
  -DRK3568_SDK_ROOT=/home/saturday/rk3568_linux_sdk \
  -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_SQLITE=ON \
  -DENABLE_MQTT=ON \
  -DENABLE_REMOTE_MANAGEMENT=ON
```

### 5.4 编译

```bash
cmake --build build-aarch64 -j$(nproc)
```

### 5.5 生成完整部署包

```bash
cd "$HOME/RK3568_workspace"
stage_dir="$(mktemp -d /tmp/rk3568-stage.XXXXXX)"

DESTDIR="$stage_dir" \
  cmake --install build-aarch64 \
  --prefix /userdata/rk3568_inspection_terminal

mkdir -p deploy
tar -C "$stage_dir/userdata" -czf \
  deploy/rk3568_inspection_terminal-debian11.tar.gz \
  rk3568_inspection_terminal

sha256sum deploy/rk3568_inspection_terminal-debian11.tar.gz
du -h deploy/rk3568_inspection_terminal-debian11.tar.gz
rm -rf -- "$stage_dir"
```

## 6. 板端安装

### 6.1 上传部署包

```bash
scp deploy/rk3568_inspection_terminal-debian11.tar.gz \
  root@192.168.137.2:/userdata/
```

### 6.2 确认 /userdata 分区

```bash
ssh root@192.168.137.2
findmnt /userdata
df -h /userdata
```

### 6.3 备份当前程序（可选）

```bash
backup_dir="/userdata/rk3568_rollback/$(date +%Y%m%d-%H%M%S)"
mkdir -p "$backup_dir"
cp -a /userdata/rk3568_inspection_terminal/bin \
  /userdata/rk3568_inspection_terminal/config \
  "$backup_dir"/ 2>/dev/null || true
```

### 6.4 解包安装

```bash
systemctl stop rk_video_ai.service 2>/dev/null || true
tar -xzf /userdata/rk3568_inspection_terminal-debian11.tar.gz -C /userdata

cd /userdata/rk3568_inspection_terminal
./scripts/install_board_services.sh
```

安装脚本会：
- 安装 SQLite、Mosquitto 和必要的 V4L2 工具
- 安装 `rk_video_ai.service`、`rkaiq_3A.service`
- 启用 Mosquitto 和满足条件时的 RKAIQ
- 默认禁用主程序开机启动

### 6.5 启动服务

```bash
./scripts/start_board_services.sh
```

### 6.6 开机自动启动（可选）

```bash
systemctl enable rk_video_ai.service
```

恢复为手动启动：

```bash
systemctl disable rk_video_ai.service
```

## 7. 关键配置

### 7.1 配置文件位置

```
/userdata/rk3568_inspection_terminal/config/sensors.ini
```

### 7.2 视频源配置

```ini
[video_source_external1]
url = rtsp://192.168.137.1:8555/camera1
fps = 30
enabled = true

[video_source_external2]
url = rtsp://192.168.137.1:8555/camera2
...

[video_source_imx415]
device = /dev/video0
fps = 30
rotation = 270
enabled = true
```

### 7.3 推理配置

```ini
[visible_inference]
external_models = coco,ppe
imx415_models = coco,ppe
external_models_per_frame = 1
imx415_models_per_frame = 1
inference_interval_ms = 150
external_reuse_enable = false
```

### 7.4 同步配置

```ini
[sync]
threshold_ms = 25
queue_depth = 4
source_stale_ms = 500
```

### 7.5 输出配置

```ini
[mosaic_stream]
width = 1920
height = 1080
fps = 30
bitrate = 12000000

[stream_output]
url = rtsp://192.168.137.1:8554/result
```

### 7.6 录像配置

```ini
[record]
pre_seconds = 3
post_seconds = 3
max_clip_seconds = 60
max_storage_mb = 4096
max_file_count = 200
```

### 7.7 线程调度配置

```ini
[thread_rt]
pipeline_cpu_affinity = 1-3
rt_thread_priority = 80
rt_thread_nice = -10
background_cpu_affinity = 1-3
background_nice = 10
```

### 7.8 远程管理配置（需 ENABLE_REMOTE_MANAGEMENT=ON）

```ini
[remote]
enable = true
host = 192.168.137.1
port = 1883
device_id = rk3568_node_001
client_id = rk3568_remote_rk3568_node_001
qos = 1
keepalive = 60
status_report_interval_sec = 30
telemetry_report_interval_sec = 60
tls_enable = false
```

## 8. 日常启动与停止

### 8.1 推荐启动顺序

1. 启动 Windows MediaMTX
2. 启动 Windows 五路相机发布器
3. 启动 WSL MediaMTX 用户服务
4. 需要远程运维时，启动云端 Web/API 和 MQTT Broker
5. 启动 RK3568 主服务
6. 最后打开 RTSP/WebRTC 和运维 Web 客户端

### 8.2 Windows 启动

```powershell
cd \\wsl.localhost\Ubuntu-22.04\home\saturday\RK3568_workspace\windows
.\start_mediamtx.cmd

# 另一个 PowerShell 窗口
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\start_all_cameras.ps1
```

### 8.3 WSL 启动

```bash
systemctl --user start rk_mediamtx.service

# 启用远程运维时
cd "$HOME/RK3568_workspace/cloud_server"
./start.sh production
```

### 8.4 RK3568 启动

```bash
systemctl start rk_video_ai.service
systemctl --no-pager --full status rk_video_ai.service
```

### 8.5 停止

```powershell
# Windows 发布器：Ctrl+C
# Windows MediaMTX
.\windows\stop_mediamtx.cmd
```

```bash
# RK3568
systemctl stop rk_video_ai.service

# WSL
systemctl --user stop rk_mediamtx.service
cd "$HOME/RK3568_workspace/cloud_server"
./start.sh stop
```

## 9. 常见问题

### 9.1 PowerShell 禁止运行脚本

```powershell
Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass -Force
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\start_all_cameras.ps1
```

### 9.2 PowerShell 中文乱码

使用 Windows PowerShell 5.1 时，脚本应保存为 UTF-8 BOM。

### 9.3 MediaMTX 端口已占用

```powershell
# Windows
Get-Process mediamtx -ErrorAction SilentlyContinue
Get-NetTCPConnection -LocalPort 8555 -State Listen
```

```bash
# WSL
systemctl --user status rk_mediamtx.service --no-pager
pgrep -a mediamtx
```

### 9.4 只有 25 FPS

确认所有配置都是 30 FPS：Windows 输入、IMX415、合成、编码。

### 9.5 延迟逐渐增大

```bash
journalctl -u rk_video_ai.service --since '-30 seconds' --no-pager |
  grep '\[RuntimeStats\]'
```

检查 `decode_queue_depth`、`frame_age_ms` 是否持续增大。

### 9.6 动态库缺失

```bash
export LD_LIBRARY_PATH=/userdata/rk3568_inspection_terminal/lib:$LD_LIBRARY_PATH
ldd /userdata/rk3568_inspection_terminal/bin/rk3568_inspection_terminal |
  grep 'not found'
```

## 10. 相关文档

- [README.md](../README.md) - 项目概述与快速开始
- [ARCHITECTURE.md](ARCHITECTURE.md) - 系统架构详解
- [OPERATION.md](OPERATION.md) - 运维与监控
- [REMOTE_MANAGEMENT.md](REMOTE_MANAGEMENT.md) - 远程 OTA 与运维
