# RK3568 Qt监控面板

面向 RK3568 巡检机器人 5.5 寸竖屏的本地实时监控界面，默认按 1080x1920 竖屏布局绘制；如果 framebuffer 上报为 1920x1080 横屏，程序会自动旋转画布适配竖装屏。

## 功能特性

- **硬件资源**：系统 CPU、主进程 CPU、内存、RSS、磁盘、温度、NPU、RGA、DDR、DMA-BUF。
- **推流状态**：累计推流帧数、实时推流 FPS、RTSP packet drop 百分比。
- **六路状态**：Camera1~Camera5 和 IMX415 只展示每路端到端总延迟与在线状态。
- **调度与延迟**：T0~T4 阶段延迟保留，Scheduler 简化为 depth、accepted、taken、discard/reject。
- **趋势图**：2×2 展示 CPU/APP、NPU/RGA、Person/PPE IFPS、E2E/Frame Age 最近 90 秒趋势，带纵坐标刻度。

## 数据源

主程序每 1 秒写入：

```text
/tmp/rk3568_app_metrics.json
```

Qt 面板直接读取该文件；文件超过 30 秒未刷新时页脚显示 `stale >30s`。

## 板端部署

整包部署后执行：

```bash
cd /userdata/rk3568_inspection_terminal
./scripts/board/install_board_services.sh
./scripts/board/start_board_services.sh
```

安装脚本会在板端安装 Qt5 依赖、编译 `qt_monitor`，并把二进制安装为：

```text
/userdata/rk3568_inspection_terminal/bin/rk3568_monitor
```

`rk_video_ai.service` 通过 `Wants=rk3568_monitor.service` 拉起面板；启动脚本也会做一次非阻塞兜底启动。`rk3568_monitor.service` 使用 `PartOf=rk_video_ai.service` 跟随主服务停止。监控界面崩溃或无 `/dev/fb0` 时不会拖垮六路推理主服务。

## 手动运行

```bash
cd /userdata/rk3568_inspection_terminal
QT_QPA_PLATFORM=linuxfb:fb=/dev/fb0 \
  ./bin/rk3568_monitor --metrics /tmp/rk3568_app_metrics.json
```

可通过 `/etc/default/rk3568-monitor` 覆盖 systemd 环境，例如改用其他 framebuffer：

```bash
QT_QPA_PLATFORM=linuxfb:fb=/dev/fb1
```

## 开发编译

```bash
cd qt_monitor
./build.sh
# 或安装到部署根目录
./build.sh --install-prefix /userdata/rk3568_inspection_terminal
```
