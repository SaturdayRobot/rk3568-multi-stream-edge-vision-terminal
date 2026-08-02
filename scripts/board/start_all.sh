#!/bin/sh
# One-key board launcher for the unpacked RK3568 deployment.
set -eu

APP_NAME="rk3568_inspection_terminal"
MONITOR_NAME="rk3568_monitor"
IQ_BASENAME="imx415_CMK-OT1522-FG3_CS-P1150-IRC-8M-FAU.json"
IQ_FILE="/etc/iqfiles/$IQ_BASENAME"

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)

BIN="$ROOT/bin/$APP_NAME"
if [ -n "${RK3568_MONITOR_BIN:-}" ]; then
    MONITOR_BIN="$RK3568_MONITOR_BIN"
elif [ -x "$ROOT/rk_m" ]; then
    MONITOR_BIN="$ROOT/rk_m"
else
    MONITOR_BIN="$ROOT/bin/$MONITOR_NAME"
fi
MONITOR_PROCESS_NAMES="${RK3568_MONITOR_PROCESS_NAMES:-$MONITOR_NAME rk_m}"
RUN_DIR="${RK3568_RUN_DIR:-/tmp/rk3568_inspection_terminal}"
APP_PIDFILE="$RUN_DIR/app.pid"
MONITOR_PIDFILE="$RUN_DIR/monitor.pid"
APP_LOG="${RK3568_APP_LOG:-/tmp/rk3568_app_live.log}"
MONITOR_LOG="${RK3568_MONITOR_LOG:-/tmp/rk3568_monitor_live.log}"
METRICS_FILE="${RK3568_METRICS_FILE:-/tmp/rk3568_app_metrics.json}"
SENSOR_CONFIG="${EDGE_SENSOR_CONFIG:-$ROOT/config/sensors.ini}"
PACKAGED_IQ_FILE="${RK3568_PACKAGED_IQ_FILE:-$ROOT/iqfiles/$IQ_BASENAME}"
MONITOR_ENV_FILE="${RK3568_MONITOR_ENV_FILE:-/etc/default/rk3568-monitor}"
MONITOR_STARTUP_TIMEOUT="${RK3568_MONITOR_STARTUP_TIMEOUT:-5}"
TZ="${TZ:-Asia/Shanghai}"
export TZ

usage() {
    cat <<EOF
Usage: $0 [start|stop|restart|status]

Default command: start
EOF
}

info() {
    printf '[start_all] %s\n' "$*"
}

warn() {
    printf '[start_all] WARN: %s\n' "$*" >&2
}

die() {
    printf '[start_all] ERROR: %s\n' "$*" >&2
    exit 1
}

ensure_root() {
    [ "$(id -u)" -eq 0 ] || die "run as root on the board"
}

ensure_layout() {
    [ -x "$BIN" ] || die "missing executable: $BIN"
    [ -f "$SENSOR_CONFIG" ] || die "missing config: $SENSOR_CONFIG"
    mkdir -p "$RUN_DIR"
}

install_packaged_iq() {
    [ -f "$PACKAGED_IQ_FILE" ] || return 0
    if [ -f "$IQ_FILE" ] && cmp -s "$PACKAGED_IQ_FILE" "$IQ_FILE"; then
        return 0
    fi

    info "installing IMX415 IQ file: $IQ_FILE"
    mkdir -p /etc/iqfiles
    install -m 0644 "$PACKAGED_IQ_FILE" "$IQ_FILE"
    sync
}

pid_list() {
    name="$1"
    pidof "$name" 2>/dev/null || true
}

pid_list_names() {
    pids=""
    for name in "$@"; do
        found=$(pid_list "$name")
        [ -n "$found" ] && pids="$pids $found"
    done
    printf '%s\n' "$pids" | sed 's/^ *//;s/ *$//'
}

is_running_name() {
    [ -n "$(pid_list "$1")" ]
}

monitor_pid_list() {
    # shellcheck disable=SC2086 # intentional word splitting for process-name list
    pid_list_names $MONITOR_PROCESS_NAMES
}

is_monitor_running() {
    [ -n "$(monitor_pid_list)" ]
}

process_state() {
    pid="$1"
    [ -r "/proc/$pid/stat" ] || return 1
    awk '{ print $3 }' "/proc/$pid/stat" 2>/dev/null || return 1
}

is_alive_pid() {
    pid="$1"
    [ -n "$pid" ] || return 1
    kill -0 "$pid" 2>/dev/null || return 1
    state=$(process_state "$pid" 2>/dev/null || true)
    [ "$state" != "Z" ]
}

write_first_pid() {
    name="$1"
    pidfile="$2"
    pids=$(pid_list "$name")
    if [ -n "$pids" ]; then
        set -- $pids
        printf '%s\n' "$1" > "$pidfile"
    fi
}

write_first_monitor_pid() {
    pids=$(monitor_pid_list)
    if [ -n "$pids" ]; then
        set -- $pids
        printf '%s\n' "$1" > "$MONITOR_PIDFILE"
    fi
}

terminate_name() {
    name="$1"
    pids=$(pid_list "$name")
    [ -n "$pids" ] || return 0

    info "stopping $name: $pids"
    kill $pids 2>/dev/null || true

    i=0
    while [ "$i" -lt 20 ]; do
        sleep 0.5
        pids=$(pid_list "$name")
        [ -z "$pids" ] && return 0
        i=$((i + 1))
    done

    warn "$name did not exit after SIGTERM; sending SIGKILL"
    kill -KILL $pids 2>/dev/null || true
}

terminate_monitor() {
    pids=$(monitor_pid_list)
    [ -n "$pids" ] || return 0

    info "stopping Qt monitor: $pids"
    kill $pids 2>/dev/null || true

    i=0
    while [ "$i" -lt 20 ]; do
        sleep 0.5
        pids=$(monitor_pid_list)
        [ -z "$pids" ] && return 0
        i=$((i + 1))
    done

    warn "Qt monitor did not exit after SIGTERM; sending SIGKILL"
    kill -KILL $pids 2>/dev/null || true
}

normalize_env_value() {
    value="$1"
    case "$value" in
        \"*\")
            value=${value#\"}
            value=${value%\"}
            ;;
        \'*\')
            value=${value#\'}
            value=${value%\'}
            ;;
    esac
    printf '%s\n' "$value"
}

is_env_set() {
    key="$1"
    eval '[ -n "${'"$key"'+x}" ]'
}

load_monitor_env_file() {
    [ -f "$MONITOR_ENV_FILE" ] || return 0

    while IFS= read -r line || [ -n "$line" ]; do
        case "$line" in
            ''|\#*) continue ;;
        esac

        key=${line%%=*}
        [ "$key" != "$line" ] || continue
        value=${line#*=}
        case "$key" in
            export\ *) key=${key#export } ;;
        esac

        case "$key" in
            DISPLAY|XAUTHORITY|QT_QPA_PLATFORM|QT_QPA_FONTDIR|QT_LOGGING_RULES|RK3568_MONITOR_FB|RK3568_METRICS_FILE)
                value=$(normalize_env_value "$value")
                if ! is_env_set "$key"; then
                    export "$key=$value"
                fi
                ;;
        esac
    done < "$MONITOR_ENV_FILE"
}

detect_x_display() {
    if [ -S /tmp/.X11-unix/X0 ]; then
        printf ':0\n'
        return 0
    fi
    return 1
}

detect_xauthority() {
    for candidate in \
        /var/run/lightdm/root/:0 \
        /run/lightdm/root/:0 \
        /root/.Xauthority
    do
        if [ -r "$candidate" ]; then
            printf '%s\n' "$candidate"
            return 0
        fi
    done
    return 1
}

ensure_monitor_env() {
    load_monitor_env_file
    if [ -z "${QT_QPA_PLATFORM:-}" ]; then
        if x_display=$(detect_x_display) && x_authority=$(detect_xauthority); then
            QT_QPA_PLATFORM="xcb"
            DISPLAY="${DISPLAY:-$x_display}"
            XAUTHORITY="${XAUTHORITY:-$x_authority}"
        else
            QT_QPA_PLATFORM="linuxfb:fb=${RK3568_MONITOR_FB:-/dev/fb0}"
        fi
    fi
    if [ "$QT_QPA_PLATFORM" = "xcb" ]; then
        if [ -z "${DISPLAY:-}" ]; then
            DISPLAY=$(detect_x_display || true)
        fi
        if [ -z "${XAUTHORITY:-}" ]; then
            XAUTHORITY=$(detect_xauthority || true)
        fi
    fi
    if [ -z "${QT_QPA_FONTDIR:-}" ]; then
        QT_QPA_FONTDIR="/usr/share/fonts"
    fi
    if [ -z "${QT_LOGGING_RULES:-}" ]; then
        QT_LOGGING_RULES="qt.qpa.input=false"
    fi
    export QT_QPA_PLATFORM QT_QPA_FONTDIR QT_LOGGING_RULES
    if [ -n "${DISPLAY:-}" ]; then
        export DISPLAY
    fi
    if [ -n "${XAUTHORITY:-}" ]; then
        export XAUTHORITY
    fi
}

monitor_framebuffer() {
    platform="${QT_QPA_PLATFORM:-linuxfb:fb=${RK3568_MONITOR_FB:-/dev/fb0}}"
    case "$platform" in
        linuxfb:*fb=*)
            fb=${platform#*fb=}
            fb=${fb%%:*}
            printf '%s\n' "$fb"
            ;;
        linuxfb)
            printf '%s\n' "${RK3568_MONITOR_FB:-/dev/fb0}"
            ;;
        *)
            printf '\n'
            ;;
    esac
}

tail_monitor_log() {
    [ -s "$MONITOR_LOG" ] || return 0
    warn "last monitor log lines:"
    tail -n 30 "$MONITOR_LOG" >&2 || true
}

wait_for_monitor_pid() {
    pid="$1"
    timeout="$2"
    case "$timeout" in
        ''|*[!0-9]*) timeout=5 ;;
    esac

    i=0
    while [ "$i" -lt "$timeout" ]; do
        sleep 1
        if ! is_alive_pid "$pid"; then
            return 1
        fi
        i=$((i + 1))
    done
    return 0
}

start_system_dependencies() {
    install_packaged_iq

    if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
        if systemctl cat mosquitto.service >/dev/null 2>&1; then
            systemctl start mosquitto.service 2>/dev/null || true
        else
            warn "mosquitto.service not installed; MQTT upload will stay offline"
        fi
    fi

    if is_running_name rkaiq_3A_server; then
        info "rkaiq_3A already running: $(pid_list rkaiq_3A_server)"
        return 0
    fi

    if [ ! -x /usr/bin/rkaiq_3A_server ]; then
        warn "rkaiq_3A_server not found; IMX415 3A will not run"
        return 0
    fi
    if [ ! -f "$IQ_FILE" ]; then
        warn "IMX415 IQ file missing: $IQ_FILE"
        return 0
    fi

    if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
        if systemctl start rkaiq_3A.service 2>/dev/null; then
            sleep 2
            if is_running_name rkaiq_3A_server; then
                info "rkaiq_3A started by systemd: $(pid_list rkaiq_3A_server)"
                return 0
            fi
            warn "rkaiq_3A.service returned success but no rkaiq_3A_server process is running"
        fi
        warn "systemd failed to start rkaiq_3A.service; falling back to nohup"
    fi

    nohup /usr/bin/rkaiq_3A_server >> /tmp/rkaiq_3A_live.log 2>&1 &
    sleep 2
    info "rkaiq_3A started by nohup: $(pid_list rkaiq_3A_server)"
}

start_app() {
    if is_running_name "$APP_NAME"; then
        write_first_pid "$APP_NAME" "$APP_PIDFILE"
        info "$APP_NAME already running: $(pid_list "$APP_NAME")"
        return 0
    fi

    info "starting video program"
    (
        cd "$ROOT"
        export EDGE_SENSOR_CONFIG="$SENSOR_CONFIG"
        export LD_LIBRARY_PATH="$ROOT/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
        nohup "$BIN" >> "$APP_LOG" 2>&1 &
        printf '%s\n' "$!" > "$APP_PIDFILE"
    )
    sleep 2
    is_running_name "$APP_NAME" || die "$APP_NAME failed to start; see $APP_LOG"
    info "$APP_NAME started: $(pid_list "$APP_NAME")"
}

start_monitor() {
    ensure_monitor_env

    if [ ! -x "$MONITOR_BIN" ]; then
        warn "Qt monitor executable missing: $MONITOR_BIN"
        return 0
    fi
    fb=$(monitor_framebuffer)
    if [ -n "$fb" ] && [ ! -e "$fb" ]; then
        warn "$fb not found; Qt monitor skipped (QT_QPA_PLATFORM=$QT_QPA_PLATFORM)"
        return 0
    fi
    if is_monitor_running; then
        write_first_monitor_pid
        info "$MONITOR_NAME already running: $(monitor_pid_list)"
        return 0
    fi

    monitor_metrics_file="${RK3568_METRICS_FILE:-$METRICS_FILE}"
    info "starting Qt monitor: $MONITOR_BIN"
    info "Qt platform: $QT_QPA_PLATFORM"
    if [ -n "${DISPLAY:-}" ]; then
        info "Qt display: $DISPLAY"
    fi
    if [ -n "${XAUTHORITY:-}" ]; then
        info "Qt xauthority: $XAUTHORITY"
    fi
    (
        cd "$ROOT"
        nohup "$MONITOR_BIN" --metrics "$monitor_metrics_file" >> "$MONITOR_LOG" 2>&1 &
        printf '%s\n' "$!" > "$MONITOR_PIDFILE"
    )
    monitor_pid=$(cat "$MONITOR_PIDFILE" 2>/dev/null || true)
    if ! wait_for_monitor_pid "$monitor_pid" "$MONITOR_STARTUP_TIMEOUT"; then
        tail_monitor_log
        die "$MONITOR_NAME failed to stay running as pid $monitor_pid; see $MONITOR_LOG"
    fi
    info "$MONITOR_NAME started: $(monitor_pid_list)"
}

show_status() {
    ensure_monitor_env
    fb=$(monitor_framebuffer)
    info "root: $ROOT"
    info "video pids: $(pid_list "$APP_NAME")"
    info "monitor pids: $(monitor_pid_list)"
    info "monitor binary: $MONITOR_BIN"
    info "monitor platform: $QT_QPA_PLATFORM"
    if [ -n "${DISPLAY:-}" ]; then
        info "monitor display: $DISPLAY"
    fi
    if [ -n "${XAUTHORITY:-}" ]; then
        info "monitor xauthority: $XAUTHORITY"
    fi
    if [ -n "$fb" ]; then
        info "monitor framebuffer: $fb"
    fi
    if [ -f "$IQ_FILE" ]; then
        info "IMX415 IQ: installed"
    else
        info "IMX415 IQ: missing ($IQ_FILE)"
    fi
    info "rkaiq pids: $(pid_list rkaiq_3A_server)"
    for pid in $(monitor_pid_list); do
        state=$(process_state "$pid" 2>/dev/null || true)
        exe=$(readlink "/proc/$pid/exe" 2>/dev/null || true)
        cmdline=$(tr '\000' ' ' < "/proc/$pid/cmdline" 2>/dev/null || true)
        info "$MONITOR_NAME[$pid] state=${state:-?} exe=${exe:-?}"
        if [ -n "$cmdline" ]; then
            info "$MONITOR_NAME[$pid] cmd: $cmdline"
        fi
    done
    if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
        if systemctl cat rkaiq_3A.service >/dev/null 2>&1; then
            info "rkaiq_3A.service: $(systemctl is-active rkaiq_3A.service 2>/dev/null || true)"
        else
            info "rkaiq_3A.service: not-installed"
        fi
        if systemctl cat mosquitto.service >/dev/null 2>&1; then
            info "mosquitto.service: $(systemctl is-active mosquitto.service 2>/dev/null || true)"
        else
            info "mosquitto.service: not-installed"
        fi
    fi
    info "app log: $APP_LOG"
    info "monitor log: $MONITOR_LOG"
}

start_all() {
    ensure_root
    ensure_layout
    start_system_dependencies
    start_app
    start_monitor
    show_status
}

stop_all() {
    ensure_root
    terminate_monitor
    terminate_name "$APP_NAME"
    rm -f "$APP_PIDFILE" "$MONITOR_PIDFILE" 2>/dev/null || true
    show_status
}

cmd="${1:-start}"
case "$cmd" in
    start)
        start_all
        ;;
    stop)
        stop_all
        ;;
    restart)
        stop_all
        start_all
        ;;
    status)
        show_status
        ;;
    -h|--help|help)
        usage
        ;;
    *)
        usage >&2
        exit 2
        ;;
esac
