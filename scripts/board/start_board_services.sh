#!/bin/sh
# 板端服务启动脚本：优先使用 systemd，缺少 unit 时回落到 start_all.sh。
set -eu

if [ "$(id -u)" -ne 0 ]; then
    echo "run as root" >&2
    exit 1
fi

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)

if ! command -v systemctl >/dev/null 2>&1 || [ ! -d /run/systemd/system ]; then
    exec "$ROOT/start_all.sh" "$@"
fi

if ! systemctl cat rk_video_ai.service >/dev/null 2>&1; then
    exec "$ROOT/start_all.sh" "$@"
fi

# 启动 Mosquitto MQTT Broker（未安装时不阻塞视频主链）
if systemctl cat mosquitto.service >/dev/null 2>&1; then
    systemctl start mosquitto.service 2>/dev/null || true
fi

# 3A 服务需要 rkaiq_3A_server 可执行文件和 IMX415 IQ 校准文件同时存在才启动
if [ -x /usr/bin/rkaiq_3A_server ] && \
   [ -f /etc/iqfiles/imx415_CMK-OT1522-FG3_CS-P1150-IRC-8M-FAU.json ]; then
    systemctl start rkaiq_3A.service
fi

# 启动主推理服务；rk_video_ai.service 通过 Wants 拉起本地 Qt 面板。
systemctl start rk_video_ai.service

# 某些旧 systemd 在 unit 条件跳过后不会重试 Wants 依赖；这里做一次非阻塞兜底。
if systemctl list-unit-files rk3568_monitor.service >/dev/null 2>&1; then
    systemctl start rk3568_monitor.service 2>/dev/null || true
fi

# 显示服务运行状态（完整输出，不分页）
systemctl --no-pager --full status rk_video_ai.service
if systemctl list-unit-files rk3568_monitor.service >/dev/null 2>&1; then
    systemctl --no-pager --full status rk3568_monitor.service || true
fi
