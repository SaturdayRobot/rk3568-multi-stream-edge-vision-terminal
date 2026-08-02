#!/bin/sh
# Fast operational health probe for the RK3568 deployment.
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)

CONFIG="${EDGE_SENSOR_CONFIG:-$ROOT/config/sensors.ini}"
METRICS_FILE="${RK3568_METRICS_FILE:-/tmp/rk3568_app_metrics.json}"
IQ_FILE="/etc/iqfiles/imx415_CMK-OT1522-FG3_CS-P1150-IRC-8M-FAU.json"
FAILS=0
WARNS=0

section_value() {
    section="$1"
    key="$2"
    awk -F= -v section="$section" -v key="$key" '
        /^[[:space:]]*#/ { next }
        /^[[:space:]]*\[/ {
            in_section = ($0 ~ "\\[" section "\\]")
            next
        }
        in_section {
            lhs=$1
            gsub(/^[[:space:]]+|[[:space:]]+$/, "", lhs)
            if (lhs == key) {
                rhs=$0
                sub(/^[^=]*=/, "", rhs)
                sub(/[[:space:]]+#.*$/, "", rhs)
                gsub(/^[[:space:]]+|[[:space:]]+$/, "", rhs)
                print rhs
                exit
            }
        }
    ' "$CONFIG"
}

ok() {
    printf '[OK] %s\n' "$*"
}

warn() {
    WARNS=$((WARNS + 1))
    printf '[WARN] %s\n' "$*" >&2
}

fail() {
    FAILS=$((FAILS + 1))
    printf '[FAIL] %s\n' "$*" >&2
}

require_process() {
    name="$1"
    pids=$(pidof "$name" 2>/dev/null || true)
    if [ -n "$pids" ]; then
        ok "$name running: $pids"
    else
        fail "$name is not running"
    fi
}

check_metrics() {
    if [ ! -s "$METRICS_FILE" ]; then
        fail "metrics file missing or empty: $METRICS_FILE"
        return
    fi

    now=$(date +%s)
    mtime=$(stat -c %Y "$METRICS_FILE" 2>/dev/null || echo 0)
    age=$((now - mtime))
    if [ "$age" -le 10 ]; then
        ok "metrics fresh: ${age}s"
    else
        fail "metrics stale: ${age}s"
    fi

    stream_status_found=0
    for idx in 1 2 3 4 5 6; do
        if grep -Eq "\"stream_${idx}_status\"[[:space:]]*:[[:space:]]*\"online\"" "$METRICS_FILE"; then
            stream_status_found=1
            ok "stream_${idx} online"
        elif grep -Eq "\"stream_${idx}_status\"[[:space:]]*:" "$METRICS_FILE"; then
            stream_status_found=1
            fail "stream_${idx} offline in metrics"
        fi
    done

    if [ "$stream_status_found" -eq 0 ]; then
        if grep -Eq '"external_rtsp_online"[[:space:]]*:[[:space:]]*true' "$METRICS_FILE"; then
            ok "external RTSP online"
        else
            fail "external RTSP offline in metrics"
        fi
        if grep -Eq '"imx415_online"[[:space:]]*:[[:space:]]*true' "$METRICS_FILE"; then
            ok "IMX415 online"
        else
            fail "IMX415 offline in metrics"
        fi
    fi

    if grep -Eq '"mqtt"[[:space:]]*:[[:space:]]*\{' "$METRICS_FILE"; then
        ok "MQTT metrics present"
    else
        warn "MQTT metrics missing in $METRICS_FILE"
    fi
}

check_rtsp_output() {
    url=$(section_value stream_output url)
    if [ -z "$url" ]; then
        fail "stream_output.url is empty"
        return
    fi

    if ! command -v ffprobe >/dev/null 2>&1; then
        warn "ffprobe not found; cannot verify output stream $url"
        return
    fi

    tmp=${TMPDIR:-/tmp}/rk3568_ffprobe_$$.txt
    if ffprobe -v error -rtsp_transport tcp -read_intervals %+5 \
        -count_frames -select_streams v:0 \
        -show_entries stream=codec_name,width,height,avg_frame_rate,nb_read_frames \
        -of default=nw=1 "$url" > "$tmp" 2>&1; then
        if grep -q '^codec_name=h264$' "$tmp" &&
           grep -q '^width=1920$' "$tmp" &&
           grep -q '^height=1080$' "$tmp" &&
           grep -q '^avg_frame_rate=30/1$' "$tmp"; then
            frames=$(awk -F= '$1=="nb_read_frames"{print $2}' "$tmp")
            ok "output RTSP healthy: $url frames=${frames:-unknown}"
        else
            fail "output RTSP format mismatch: $(tr '\n' ' ' < "$tmp")"
        fi
    else
        fail "output RTSP probe failed: $url: $(tr '\n' ' ' < "$tmp")"
    fi
}

check_imx415_3a() {
    [ -f "$IQ_FILE" ] && ok "IMX415 IQ installed" || fail "IMX415 IQ missing: $IQ_FILE"
    require_process rkaiq_3A_server

    if command -v v4l2-ctl >/dev/null 2>&1 && [ -e /dev/video0 ]; then
        controls=$(v4l2-ctl -d /dev/video0 --get-ctrl exposure,analogue_gain 2>/dev/null || true)
        if [ -n "$controls" ]; then
            printf '%s\n' "$controls" | sed 's/^/[INFO] /'
            gain=$(printf '%s\n' "$controls" | awk -F: '$1 ~ /analogue_gain/{gsub(/ /,"",$2); print $2}')
            if [ -n "$gain" ] && [ "$gain" -gt 0 ]; then
                ok "IMX415 analogue gain is active"
            else
                warn "IMX415 analogue gain is zero or unknown"
            fi
        else
            warn "cannot read IMX415 V4L2 controls"
        fi
    else
        warn "v4l2-ctl or /dev/video0 unavailable"
    fi
}

check_mqtt() {
    mqtt_enable=$(section_value mqtt enable)
    [ "$mqtt_enable" = "true" ] || {
        ok "MQTT disabled by config"
        return
    }

    host=$(section_value mqtt host)
    port=$(section_value mqtt port)
    host=${host:-127.0.0.1}
    port=${port:-1883}

    if command -v systemctl >/dev/null 2>&1 && [ -d /run/systemd/system ]; then
        if systemctl cat mosquitto.service >/dev/null 2>&1; then
            active=$(systemctl is-active mosquitto.service 2>/dev/null || true)
            [ "$active" = "active" ] && ok "mosquitto.service active" || warn "mosquitto.service is $active"
        else
            warn "mosquitto.service not installed"
        fi
    fi

    if command -v nc >/dev/null 2>&1; then
        if nc -z -w 2 "$host" "$port" >/dev/null 2>&1; then
            ok "MQTT broker reachable: $host:$port"
        else
            warn "MQTT broker unreachable: $host:$port"
        fi
    else
        warn "nc not found; MQTT TCP reachability skipped"
    fi
}

require_process rk3568_inspection_terminal
if pidof rk3568_monitor >/dev/null 2>&1 || pidof rk_m >/dev/null 2>&1; then
    ok "Qt monitor running: $(pidof rk3568_monitor 2>/dev/null || true) $(pidof rk_m 2>/dev/null || true)"
else
    warn "Qt monitor is not running"
fi
check_imx415_3a
check_metrics
check_rtsp_output
check_mqtt

printf '[SUMMARY] fails=%s warns=%s\n' "$FAILS" "$WARNS"
[ "$FAILS" -eq 0 ]
