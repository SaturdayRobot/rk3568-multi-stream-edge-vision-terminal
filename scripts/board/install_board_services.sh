#!/bin/sh
# 板端服务安装脚本：安装依赖、IQ 文件和 systemd unit；主程序默认手动启动。
set -eu

if [ "$(id -u)" -ne 0 ]; then
    echo "run as root" >&2
    exit 1
fi

# 从 scripts/board/ 推导部署根目录。
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)
IQ_BASENAME=imx415_CMK-OT1522-FG3_CS-P1150-IRC-8M-FAU.json

warn() {
    echo "WARN: $*" >&2
}

is_systemd_active() {
    command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]
}

apt_run() {
    if [ -n "${RK3568_APT_PROXY:-}" ]; then
        apt-get \
            -o "Acquire::http::Proxy=${RK3568_APT_PROXY}" \
            -o "Acquire::https::Proxy=${RK3568_APT_PROXY}" \
            "$@"
    else
        apt-get "$@"
    fi
}

# 安全校验：/userdata 必须是独立挂载分区
if ! awk '$2 == "/userdata" { found=1 } END { exit found ? 0 : 1 }' /proc/mounts; then
    echo "/userdata is not a mounted filesystem; refusing to install on the root partition" >&2
    exit 1
fi
# 安全校验：/userdata 不能以 noexec 方式挂载（否则程序无法执行）
mount_options=$(awk '$2 == "/userdata" { print $4; exit }' /proc/mounts)
case ",$mount_options," in
    *,noexec,*)
        echo "/userdata is mounted with noexec; executable deployment is not possible" >&2
        exit 1
        ;;
esac
# 安全校验：强制统一部署路径
if [ "$ROOT" != "/userdata/rk3568_inspection_terminal" ]; then
    echo "install root must be /userdata/rk3568_inspection_terminal (got $ROOT)" >&2
    exit 1
fi

# --- 安装 IMX415 IQ 文件 ---
if [ -f "$ROOT/iqfiles/$IQ_BASENAME" ]; then
    install -d -m 0755 /etc/iqfiles
    install -m 0644 "$ROOT/iqfiles/$IQ_BASENAME" "/etc/iqfiles/$IQ_BASENAME"
else
    warn "packaged IMX415 IQ file missing: $ROOT/iqfiles/$IQ_BASENAME"
fi

# --- 安装 Debian 系统依赖包 ---
if [ "${RK3568_SKIP_APT:-0}" != "1" ]; then
    apt_run update || warn "apt update failed; continuing with already installed packages"
    DEBIAN_FRONTEND=noninteractive apt_run install -y \
        libmosquitto1 mosquitto mosquitto-clients \
        qtbase5-dev qtbase5-dev-tools libqt5widgets5 libqt5gui5 libqt5core5a \
        fonts-noto-cjk build-essential || \
        warn "apt install failed; packaged libraries and existing system packages will be used"
else
    warn "RK3568_SKIP_APT=1; system package installation skipped"
fi

# v4l-utils 仅在系统中不存在 v4l2-ctl 时才安装，避免升级已适配 RKISP 的定制版本
if ! command -v v4l2-ctl >/dev/null 2>&1 && [ "${RK3568_SKIP_APT:-0}" != "1" ]; then
    DEBIAN_FRONTEND=noninteractive apt_run install -y v4l-utils || \
        warn "v4l-utils install failed; camera diagnostics will be limited"
fi

# --- 部署配置文件 ---
if [ -d /etc/mosquitto ] || command -v mosquitto >/dev/null 2>&1; then
    install -d -m 0755 /etc/mosquitto/conf.d
    install -m 0644 "$ROOT/config/mosquitto.conf" /etc/mosquitto/conf.d/rk3568.conf
else
    warn "mosquitto is not installed; MQTT broker config skipped"
fi
install -m 0644 "$ROOT/systemd/rk_video_ai.service" /etc/systemd/system/rk_video_ai.service
install -m 0644 "$ROOT/systemd/rkaiq_3A.service" /etc/systemd/system/rkaiq_3A.service
install -m 0644 "$ROOT/systemd/rk3568_monitor.service" /etc/systemd/system/rk3568_monitor.service
if [ -f "$ROOT/systemd/rk3568_edge_agent.service" ]; then
    install -m 0644 "$ROOT/systemd/rk3568_edge_agent.service" /etc/systemd/system/rk3568_edge_agent.service
fi

if [ -f "$ROOT/qt_monitor/build.sh" ]; then
    chmod +x "$ROOT/qt_monitor/build.sh"
    "$ROOT/qt_monitor/build.sh" --install-prefix "$ROOT"
else
    echo "qt_monitor/build.sh missing; monitor service will stay inactive" >&2
fi

edge_agent_was_active=false
if is_systemd_active &&
   systemctl is-active --quiet rk3568_edge_agent.service 2>/dev/null; then
    edge_agent_was_active=true
fi

if [ -x "$ROOT/scripts/board/install_edge_agent.sh" ]; then
    if "$ROOT/scripts/board/install_edge_agent.sh"; then
        if is_systemd_active && [ "$edge_agent_was_active" = "true" ]; then
            systemctl restart rk3568_edge_agent.service || \
                warn "failed to restart rk3568_edge_agent.service after edge-agent update"
        fi
    else
        warn "edge-agent install failed; remote operations may keep running the previous /opt copy"
    fi
else
    warn "install_edge_agent.sh missing; edge-agent /opt runtime copy was not updated"
fi

if is_systemd_active; then
    systemctl daemon-reload

    # 主程序按用户要求不设开机自启；基础依赖可随系统启动。
    systemctl disable --now rk_video_ai.service 2>/dev/null || true
    systemctl disable --now rk3568_monitor.service 2>/dev/null || true
    if systemctl cat mosquitto.service >/dev/null 2>&1; then
        systemctl enable --now mosquitto.service || warn "failed to enable/start mosquitto.service"
    else
        warn "mosquitto.service not installed"
    fi
    if [ -x /usr/bin/rkaiq_3A_server ] && \
       [ -f "/etc/iqfiles/$IQ_BASENAME" ]; then
        systemctl enable --now rkaiq_3A.service || warn "failed to enable/start rkaiq_3A.service"
    fi
else
    warn "systemd is not active; use $ROOT/start_all.sh"
fi

# --- 输出部署摘要 ---
echo "Mosquitto: mqtt://127.0.0.1:1883"
echo "Windows inputs:   rtsp://192.168.137.1:8555/camera1 ... /camera5"
echo "WSL publish:      rtsp://192.168.137.1:8554/result"
echo "WSL WebRTC page:  http://192.168.137.1:8889/result"
echo "Autostart dependencies: mosquitto + rkaiq_3A"
echo "Autostart main program: disabled"
echo "Edge agent:       installed to /opt/rk3568-edge-agent; restarted only if already active"
echo "Qt monitor:       follows rk_video_ai.service when /dev/fb0 is present"
echo "Manual start: $ROOT/start_all.sh"
echo "Health probe: $ROOT/scripts/board/health_probe.sh"
