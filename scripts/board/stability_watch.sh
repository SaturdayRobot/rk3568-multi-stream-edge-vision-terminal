#!/bin/sh
# Periodic board evidence collector. Use systemd/nohup for long runs.
set -eu

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)

DURATION_SEC="${1:-3600}"
INTERVAL_SEC="${2:-300}"
RUN_ID="${RK3568_STABILITY_RUN_ID:-stability-$(date +%Y%m%d-%H%M%S)}"
OUT_DIR="${RK3568_STABILITY_DIR:-$ROOT/data/stability/$RUN_ID}"
METRICS_FILE="${RK3568_METRICS_FILE:-/tmp/rk3568_app_metrics.json}"

case "$DURATION_SEC" in ''|*[!0-9]*) echo "duration must be seconds" >&2; exit 2 ;; esac
case "$INTERVAL_SEC" in ''|*[!0-9]*) echo "interval must be seconds" >&2; exit 2 ;; esac

mkdir -p "$OUT_DIR"
START_EPOCH=$(date +%s)
END_EPOCH=$((START_EPOCH + DURATION_SEC))

cat > "$OUT_DIR/manifest.txt" <<EOF
run_id=$RUN_ID
root=$ROOT
start_epoch=$START_EPOCH
duration_sec=$DURATION_SEC
interval_sec=$INTERVAL_SEC
metrics_file=$METRICS_FILE
EOF

sample_once() {
    ts=$(date +%Y%m%d-%H%M%S)
    sample_dir="$OUT_DIR/$ts"
    mkdir -p "$sample_dir"

    date -Ins > "$sample_dir/time.txt"
    "$ROOT/start_all.sh" status > "$sample_dir/start_all_status.txt" 2>&1 || true
    "$ROOT/scripts/board/health_probe.sh" > "$sample_dir/health_probe.txt" 2>&1 || true
    cp "$METRICS_FILE" "$sample_dir/runtime_metrics.json" 2>/dev/null || true

    for name in rk3568_inspection_terminal rk3568_monitor rk_m rkaiq_3A_server; do
        pids=$(pidof "$name" 2>/dev/null || true)
        for pid in $pids; do
            {
                echo "process=$name pid=$pid"
                cat "/proc/$pid/status" 2>/dev/null || true
                echo
                cat "/proc/$pid/smaps_rollup" 2>/dev/null || true
            } > "$sample_dir/${name}_${pid}_status.txt"
        done
    done

    df -h / /userdata > "$sample_dir/df.txt" 2>&1 || true
    free -m > "$sample_dir/free.txt" 2>&1 || true
    cat /proc/loadavg > "$sample_dir/loadavg.txt" 2>/dev/null || true
    if command -v v4l2-ctl >/dev/null 2>&1 && [ -e /dev/video0 ]; then
        v4l2-ctl -d /dev/video0 --get-ctrl exposure,analogue_gain \
            > "$sample_dir/imx415_controls.txt" 2>&1 || true
    fi

    if grep -q '^\[FAIL\]' "$sample_dir/health_probe.txt"; then
        touch "$OUT_DIR/FAILED"
    fi
}

write_summary() {
    status="$1"
    sample_count=$(find "$OUT_DIR" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | wc -l)
    latest_sample=$(find "$OUT_DIR" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | sort | tail -n 1)
    health_fail_count=0
    if [ "$sample_count" -gt 0 ]; then
        health_fail_count=$(grep -Rhc '^\[FAIL\]' "$OUT_DIR"/*/health_probe.txt 2>/dev/null |
            awk '{ total += $1 } END { print total + 0 }')
    fi
    {
        echo "run_id=$RUN_ID"
        echo "status=$status"
        echo "root=$ROOT"
        echo "start_epoch=$START_EPOCH"
        echo "end_epoch=$(date +%s)"
        echo "duration_sec=$DURATION_SEC"
        echo "interval_sec=$INTERVAL_SEC"
        echo "sample_count=$sample_count"
        echo "health_fail_count=$health_fail_count"
        echo "latest_sample=$latest_sample"
        if [ -n "$latest_sample" ] && [ -s "$latest_sample/runtime_metrics.json" ]; then
            echo
            echo "[latest_metrics]"
            grep -E \
                '"health_level"|"mosaic_sent_fps"|"total_e2e_avg_ms"|"stream_[1-6]_status"|"mqtt"[[:space:]]*:' \
                "$latest_sample/runtime_metrics.json" || true
        fi
    } > "$OUT_DIR/summary.txt"
}

while [ "$(date +%s)" -lt "$END_EPOCH" ]; do
    sample_once
    sleep "$INTERVAL_SEC"
done

sample_once
if [ -f "$OUT_DIR/FAILED" ]; then
    echo "status=FAILED" >> "$OUT_DIR/manifest.txt"
    write_summary FAILED
    exit 1
fi
echo "status=PASS" >> "$OUT_DIR/manifest.txt"
write_summary PASS
