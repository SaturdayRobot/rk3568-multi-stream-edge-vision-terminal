#!/bin/sh
# RK3568 board runtime only.
# =============================================================================
# RK3568 巡检机器人综合监控脚本
# =============================================================================
# 功能：
#   1. 硬件状态：CPU/RAM/NPU/RGA/温度/频率/服务状态
#   2. 应用指标：管道延迟、推理耗时、资源使用情况
#   3. 六路推理状态：各路 FPS、队列深度、丢帧统计
# =============================================================================
set -u
cd /

# -------------------------------- 配置 --------------------------------
METRICS_FILE="/tmp/rk3568_app_metrics.json"
METRICS_LOCK="/tmp/rk3568_metrics.lock"
SAMPLE_INTERVAL=0.1
SAMPLE_COUNT=5
APP_NAME="rk_video_ai"
sample_window_sec=$(awk -v interval="$SAMPLE_INTERVAL" -v count="$SAMPLE_COUNT" \
    'BEGIN { printf "%.3f", interval * count }')

# -------------------------------- 辅助函数 --------------------------------

# 从文件读取第一行有效内容
read_first() {
    label=$1
    shift
    for path in "$@"; do
        if [ -r "$path" ]; then
            value=$(head -n 1 "$path" 2>/dev/null || true)
            [ -n "$value" ] && printf '%-24s %s\n' "$label" "$value" && return 0
        fi
    done
    printf '%-24s %s\n' "$label" "N/A"
}

# 获取 CPU 快照
cpu_snapshot() {
    awk '/^cpu / {
        total = 0;
        for (i = 2; i <= 9; ++i) total += $i;
        print total, $5 + $6;
        exit;
    }' /proc/stat
}

# 获取进程 CPU tick
process_ticks() {
    pid=$1
    if [ "$pid" -gt 0 ] 2>/dev/null && [ -r "/proc/$pid/stat" ]; then
        awk '{ print $14 + $15 }' "/proc/$pid/stat"
    else
        echo 0
    fi
}

# -------------------------------- 硬件指标采集 --------------------------------

app_pid=$(systemctl show -p MainPID --value ${APP_NAME}.service 2>/dev/null || echo 0)
case "$app_pid" in ''|*[!0-9]*) app_pid=0 ;; esac
cpu_count=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)
clock_ticks=$(getconf CLK_TCK 2>/dev/null || echo 100)

# CPU 采样前快照
set -- $(cpu_snapshot)
cpu_total_before=$1
cpu_idle_before=$2
app_ticks_before=$(process_ticks "$app_pid")

# NPU 采样
npu_path=
for path in /sys/kernel/debug/rknpu/load /proc/rknpu/load; do
    [ -r "$path" ] && npu_path=$path && break
done
npu_current=N/A
npu_peak=0
sample=0
while [ "$sample" -lt "$SAMPLE_COUNT" ]; do
    if [ -n "$npu_path" ]; then
        current=$(head -n 1 "$npu_path" 2>/dev/null | sed -n 's/[^0-9]*\([0-9][0-9]*\)%.*/\1/p')
        [ -n "$current" ] && {
            npu_current=$current
            [ "$current" -gt "$npu_peak" ] && npu_peak=$current
        }
    fi
    sample=$((sample + 1))
    sleep "$SAMPLE_INTERVAL"
done

# CPU 采样后快照
set -- $(cpu_snapshot)
cpu_total_after=$1
cpu_idle_after=$2
app_ticks_after=$(process_ticks "$app_pid")

# 计算 CPU 使用率
system_cpu=$(awk -v t0="$cpu_total_before" -v t1="$cpu_total_after" \
                  -v i0="$cpu_idle_before" -v i1="$cpu_idle_after" \
    'BEGIN { dt=t1-t0; di=i1-i0; printf "%.1f", (dt>0 ? 100*(dt-di)/dt : 0) }')

app_cpu_one=$(awk -v p0="$app_ticks_before" -v p1="$app_ticks_after" \
                   -v hz="$clock_ticks" -v window="$sample_window_sec" \
    'BEGIN { dp=p1-p0; printf "%.1f", (dp>0 && window>0 ? 100*dp/(hz*window) : 0) }')

app_cpu_board=$(awk -v value="$app_cpu_one" -v cores="$cpu_count" \
    'BEGIN { printf "%.1f", (cores>0 ? value/cores : value) }')

# -------------------------------- 应用指标采集 --------------------------------

# 读取应用指标文件（带锁保护）
read_app_metrics() {
    if [ -f "$METRICS_FILE" ] && [ -r "$METRICS_FILE" ]; then
        cat "$METRICS_FILE" 2>/dev/null
    else
        echo "{}"
    fi
}

# 解析 JSON 中的字段（简单实现）
json_get() {
    local json="$1"
    local key="$2"
    echo "$json" | sed -n 's/.*"'"$key"'"[[:space:]]*:[[:space:]]*\([^,}]*\).*/\1/p' | head -n 1 | tr -d ' "'
}

json_get_str() {
    local json="$1"
    local key="$2"
    echo "$json" | sed -n 's/.*"'"$key"'"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' | head -n 1
}

# 读取应用指标
APP_METRICS=$(read_app_metrics)

# -------------------------------- 输出报告 --------------------------------

printf '\n'
printf '╔══════════════════════════════════════════════════════════════════════╗\n'
printf '║        RK3568 巡检机器人综合监控  %s                ║\n' "$(date '+%Y-%m-%d %H:%M:%S')"
printf '╚══════════════════════════════════════════════════════════════════════╝\n'

# ====================== 硬件状态 ======================
printf '\n%s\n' '[ 硬件状态 / Hardware ]'
printf '%s\n' '------------------------------------------------------------'

printf '%-24s %s%% of %s cores\n' 'System CPU' "$system_cpu" "$cpu_count"
printf '%-24s %s%% one-core | %s%% board\n' "App CPU (${sample_window_sec}s)" "$app_cpu_one" "$app_cpu_board"

if [ "$app_pid" -gt 0 ] 2>/dev/null && [ -r "/proc/$app_pid/status" ]; then
    app_rss=$(awk '/^VmRSS:/ { printf "%.1f MiB", $2/1024; exit }' "/proc/$app_pid/status" 2>/dev/null)
    app_vsiz=$(awk '/^VmSize:/ { printf "%.1f MiB", $2/1024; exit }' "/proc/$app_pid/status" 2>/dev/null)
    printf '%-24s %s (RSS) | %s (VSZ)\n' 'App Memory' "${app_rss:-N/A}" "${app_vsiz:-N/A}"
else
    printf '%-24s %s\n' 'App Memory' 'N/A'
fi

awk '/MemTotal:/ { total=$2 } /MemAvailable:/ { avail=$2 }
     END { printf "%-24s %.0f / %.0f MiB (%.1f%%)\n", "Memory used", (total-avail)/1024,
                  total/1024, (total>0 ? 100*(total-avail)/total : 0) }' /proc/meminfo

awk '{ printf "%-24s %s %s %s\n", "Load average", $1, $2, $3 }' /proc/loadavg

# NPU / RGA
if [ "$npu_current" = N/A ]; then
    printf '%-24s %s\n' 'NPU load / peak' 'N/A'
else
    printf '%-24s %s%% / %s%% (%ss)\n' 'NPU load / peak' "$npu_current" "$npu_peak" "$sample_window_sec"
fi
read_first 'NPU version' /sys/kernel/debug/rknpu/version /proc/rknpu/version

if [ -r /sys/kernel/debug/rkrga/load ]; then
    rga_load=$(sed -n 's/.*load[[:space:]]*=[[:space:]]*\([0-9][0-9]*%\).*/\1/p' \
        /sys/kernel/debug/rkrga/load | head -n 1)
    printf '%-24s %s\n' 'RGA load' "${rga_load:-N/A}"
fi
read_first 'DDR load' /sys/class/devfreq/dmc/load

# 温度
printf '\n%s\n' '[ 温度 / Temperature ]'
printf '%s\n' '------------------------------------------------------------'
for zone in /sys/class/thermal/thermal_zone*; do
    [ -d "$zone" ] || continue
    type=$(cat "$zone/type" 2>/dev/null || basename "$zone")
    raw=$(cat "$zone/temp" 2>/dev/null || echo 0)
    awk -v name="$type" -v value="$raw" 'BEGIN { printf "%-24s %.1f C\n", name, value/1000 }'
done

# CPU 频率
printf '\n%s\n' '[ CPU 频率 / CPU Freq ]'
printf '%s\n' '------------------------------------------------------------'
for cpu in /sys/devices/system/cpu/cpu[0-9]*; do
    [ -r "$cpu/cpufreq/scaling_cur_freq" ] || continue
    khz=$(cat "$cpu/cpufreq/scaling_cur_freq")
    awk -v name="$(basename "$cpu")" -v value="$khz" 'BEGIN { printf "%-24s %.0f MHz\n", name, value/1000 }'
done

# ====================== 应用指标 ======================

# 解析应用指标
if [ -s "$METRICS_FILE" ]; then
    # 管道延迟统计
    PERSON_AVG=$(json_get "$APP_METRICS" "person_avg_latency_ms")
    PERSON_P99=$(json_get "$APP_METRICS" "person_p99_latency_ms")
    PPE_AVG=$(json_get "$APP_METRICS" "ppe_avg_latency_ms")
    PPE_P99=$(json_get "$APP_METRICS" "ppe_p99_latency_ms")
    DECODE_AVG=$(json_get "$APP_METRICS" "decode_avg_latency_ms")
    PREPROC_AVG=$(json_get "$APP_METRICS" "preprocess_avg_latency_ms")
    TOTAL_AVG=$(json_get "$APP_METRICS" "total_avg_latency_ms")

    # 推理统计
    PERSON_COUNT=$(json_get "$APP_METRICS" "person_count")
    PPE_COUNT=$(json_get "$APP_METRICS" "ppe_count")
    PERSON_FPS=$(json_get "$APP_METRICS" "person_fps")
    PPE_FPS=$(json_get "$APP_METRICS" "ppe_fps")
    PERSON_SUCCESS=$(json_get "$APP_METRICS" "person_success_rate")
    PPE_SUCCESS=$(json_get "$APP_METRICS" "ppe_success_rate")

    # 推理耗时
    PERSON_US=$(json_get "$APP_METRICS" "person_infer_us")
    PPE_US=$(json_get "$APP_METRICS" "ppe_infer_us")
    COCO_US=$(json_get "$APP_METRICS" "coco_infer_us")
    FIRE_US=$(json_get "$APP_METRICS" "fire_infer_us")

    # 队列状态
    SCHED_DEPTH=$(json_get "$APP_METRICS" "scheduler_depth")
    SCHED_CAP=$(json_get "$APP_METRICS" "scheduler_capacity")
    SCHED_UTIL=$(json_get "$APP_METRICS" "scheduler_utilization")

    # 帧统计
    FRAMES_IN=$(json_get "$APP_METRICS" "frames_in")
    FRAMES_PROCESSED=$(json_get "$APP_METRICS" "frames_processed")
    FRAMES_DROPPED=$(json_get "$APP_METRICS" "frames_dropped")
    FRAMES_SENT=$(json_get "$APP_METRICS" "frames_sent")

    # 队列深度
    DECODE_QUEUE=$(json_get "$APP_METRICS" "decode_queue_depth")
    DECODE_QUEUE_LIMIT=$(json_get "$APP_METRICS" "decode_queue_limit")
    DECODE_DROP=$(json_get "$APP_METRICS" "decode_drop_total")

    # T0~T4 管线阶段延迟（展平字段）
    SOURCE_ENC_AVG=$(json_get "$APP_METRICS" "source_enc_avg_ms")
    SOURCE_ENC_MAX=$(json_get "$APP_METRICS" "source_enc_max_ms")
    NET_DEC_AVG=$(json_get "$APP_METRICS" "net_dec_avg_ms")
    NET_DEC_MAX=$(json_get "$APP_METRICS" "net_dec_max_ms")
    DEC_TO_SELECT_AVG=$(json_get "$APP_METRICS" "dec_to_select_avg_ms")
    DEC_TO_SELECT_MAX=$(json_get "$APP_METRICS" "dec_to_select_max_ms")
    CAPTURE_TO_SELECT_AVG=$(json_get "$APP_METRICS" "capture_to_select_avg_ms")
    CAPTURE_TO_SELECT_MAX=$(json_get "$APP_METRICS" "capture_to_select_max_ms")
    SELECT_TO_RENDER_AVG=$(json_get "$APP_METRICS" "select_to_render_avg_ms")
    SELECT_TO_RENDER_MAX=$(json_get "$APP_METRICS" "select_to_render_max_ms")
    TOTAL_E2E_AVG=$(json_get "$APP_METRICS" "total_e2e_avg_ms")
    TOTAL_E2E_MAX=$(json_get "$APP_METRICS" "total_e2e_max_ms")

    # 健康状态
    HEALTH_LEVEL=$(json_get_str "$APP_METRICS" "health_level")
    HEALTH_MESSAGE=$(json_get_str "$APP_METRICS" "health_message")
fi

# 设置默认值
PERSON_AVG=${PERSON_AVG:-0}
PERSON_P99=${PERSON_P99:-0}
PPE_AVG=${PPE_AVG:-0}
PPE_P99=${PPE_P99:-0}
DECODE_AVG=${DECODE_AVG:-0}
PREPROC_AVG=${PREPROC_AVG:-0}
TOTAL_AVG=${TOTAL_AVG:-0}
PERSON_COUNT=${PERSON_COUNT:-0}
PPE_COUNT=${PPE_COUNT:-0}
PERSON_FPS=${PERSON_FPS:-0}
PPE_FPS=${PPE_FPS:-0}
PERSON_SUCCESS=${PERSON_SUCCESS:-100}
PPE_SUCCESS=${PPE_SUCCESS:-100}
PERSON_US=${PERSON_US:-0}
PPE_US=${PPE_US:-0}
COCO_US=${COCO_US:-0}
FIRE_US=${FIRE_US:-0}
SCHED_DEPTH=${SCHED_DEPTH:-0}
SCHED_CAP=${SCHED_CAP:-24}
SCHED_UTIL=${SCHED_UTIL:-0}
FRAMES_IN=${FRAMES_IN:-0}
FRAMES_PROCESSED=${FRAMES_PROCESSED:-0}
FRAMES_DROPPED=${FRAMES_DROPPED:-0}
FRAMES_SENT=${FRAMES_SENT:-0}
DECODE_QUEUE=${DECODE_QUEUE:-0}
DECODE_QUEUE_LIMIT=${DECODE_QUEUE_LIMIT:-0}
DECODE_DROP=${DECODE_DROP:-0}

# T0~T4 管线延迟默认值
SOURCE_ENC_AVG=${SOURCE_ENC_AVG:-0}
SOURCE_ENC_MAX=${SOURCE_ENC_MAX:-0}
NET_DEC_AVG=${NET_DEC_AVG:-0}
NET_DEC_MAX=${NET_DEC_MAX:-0}
DEC_TO_SELECT_AVG=${DEC_TO_SELECT_AVG:-0}
DEC_TO_SELECT_MAX=${DEC_TO_SELECT_MAX:-0}
CAPTURE_TO_SELECT_AVG=${CAPTURE_TO_SELECT_AVG:-0}
CAPTURE_TO_SELECT_MAX=${CAPTURE_TO_SELECT_MAX:-0}
SELECT_TO_RENDER_AVG=${SELECT_TO_RENDER_AVG:-0}
SELECT_TO_RENDER_MAX=${SELECT_TO_RENDER_MAX:-0}
TOTAL_E2E_AVG=${TOTAL_E2E_AVG:-0}
TOTAL_E2E_MAX=${TOTAL_E2E_MAX:-0}

# 健康状态默认值
HEALTH_LEVEL=${HEALTH_LEVEL:-"unknown"}
HEALTH_MESSAGE=${HEALTH_MESSAGE:-""}

printf '\n%s\n' '[ 推理延迟 / Inference Latency ]'
printf '%s\n' '------------------------------------------------------------'
printf '%-24s %.2f ms (avg) | %.2f ms (p99)\n' 'Person (COCO)' "$PERSON_AVG" "$PERSON_P99"
printf '%-24s %.2f ms (avg) | %.2f ms (p99)\n' 'PPE' "$PPE_AVG" "$PPE_P99"
printf '%-24s %.2f ms\n' 'Decode' "$DECODE_AVG"
printf '%-24s %.2f ms\n' 'Preprocess (RGA)' "$PREPROC_AVG"

printf '\n%s\n' '[ T0~T4 管线延迟 / Pipeline Latency (FrameHub) ]'
printf '%s\n' '------------------------------------------------------------'
printf '%-24s %7.2f ms (avg) | %7.2f ms (max)\n' 'Source Enc (T1-T0)' "$SOURCE_ENC_AVG" "$SOURCE_ENC_MAX"
printf '%-24s %7.2f ms (avg) | %7.2f ms (max)\n' 'Net+Dec (T2-T1)' "$NET_DEC_AVG" "$NET_DEC_MAX"
printf '%-24s %7.2f ms (avg) | %7.2f ms (max)\n' 'Dec→Select (T3-T2)' "$DEC_TO_SELECT_AVG" "$DEC_TO_SELECT_MAX"
printf '%-24s %7.2f ms (avg) | %7.2f ms (max)\n' 'Capture→Select (T3-T0)' "$CAPTURE_TO_SELECT_AVG" "$CAPTURE_TO_SELECT_MAX"
printf '%-24s %7.2f ms (avg) | %7.2f ms (max)\n' 'Select→Render (T4-T3)' "$SELECT_TO_RENDER_AVG" "$SELECT_TO_RENDER_MAX"
printf '%-24s %7.2f ms (avg) | %7.2f ms (max)\n' 'Total E2E (T4-T0)' "$TOTAL_E2E_AVG" "$TOTAL_E2E_MAX"

printf '\n%s\n' '[ 健康状态 / Health Status ]'
printf '%s\n' '------------------------------------------------------------'
case "$HEALTH_LEVEL" in
    healthy) health_icon="✓" ;;
    warning) health_icon="⚠" ;;
    critical) health_icon="✗" ;;
    *) health_icon="?" ;;
esac
printf '%-24s %s %s\n' 'Overall' "$health_icon" "${HEALTH_MESSAGE:-N/A}"

printf '\n%s\n' '[ 推理性能 / Inference Performance ]'
printf '%s\n' '------------------------------------------------------------'
printf '%-24s %s fps (%.1f%% success)\n' 'Person (COCO)' "$PERSON_FPS" "$PERSON_SUCCESS"
printf '%-24s %s fps (%.1f%% success)\n' 'PPE' "$PPE_FPS" "$PPE_SUCCESS"
printf '%-24s %s inferences\n' 'Person total' "$PERSON_COUNT"
printf '%-24s %s inferences\n' 'PPE total' "$PPE_COUNT"

printf '\n%s\n' '[ 模型耗时 / Model Timing (us) ]'
printf '%s\n' '------------------------------------------------------------'
printf '%-24s %s us (last) | avg: %s us\n' 'COCO/Person' "$PERSON_US" "$(json_get "$APP_METRICS" "coco_avg_us")"
printf '%-24s %s us (last) | avg: %s us\n' 'PPE' "$PPE_US" "$(json_get "$APP_METRICS" "ppe_avg_us")"
printf '%-24s %s us (last)\n' 'Fire' "$FIRE_US"
printf '%-24s %s us (max)\n' 'COCO max' "$(json_get "$APP_METRICS" "coco_max_us")"
printf '%-24s %s us (max)\n' 'PPE max' "$(json_get "$APP_METRICS" "ppe_max_us")"

printf '\n%s\n' '[ 调度器状态 / Scheduler ]'
printf '%s\n' '------------------------------------------------------------'
printf '%-24s %s / %s (%.1f%%)\n' 'Queue depth' "$SCHED_DEPTH" "$SCHED_CAP" "$SCHED_UTIL"
printf '%-24s %s\n' 'Accepted' "$(json_get "$APP_METRICS" "scheduler_accepted")"
printf '%-24s %s\n' 'Taken' "$(json_get "$APP_METRICS" "scheduler_taken")"
printf '%-24s %s\n' 'Expired' "$(json_get "$APP_METRICS" "scheduler_expired")"
printf '%-24s %s\n' 'Replaced' "$(json_get "$APP_METRICS" "scheduler_replaced")"
printf '%-24s %s\n' 'Capacity rejects' "$(json_get "$APP_METRICS" "scheduler_capacity_rejects")"

printf '\n%s\n' '[ 帧处理统计 / Frame Statistics ]'
printf '%s\n' '------------------------------------------------------------'
printf '%-24s %s (in) / %s (processed) / %s (dropped)\n' 'Total frames' "$FRAMES_IN" "$FRAMES_PROCESSED" "$FRAMES_DROPPED"
printf '%-24s %s\n' 'Frames sent' "$FRAMES_SENT"
printf '%-24s %s / %s (%.1f%% full)\n' 'Decode queue' "$DECODE_QUEUE" "$DECODE_QUEUE_LIMIT" \
    "$(awk -v d="$DECODE_QUEUE" -v l="$DECODE_QUEUE_LIMIT" 'BEGIN { printf "%.1f", (l>0 ? 100*d/l : 0) }')"
printf '%-24s %s\n' 'Decode drops' "$DECODE_DROP"
printf '%-24s %s\n' 'Descriptor in-use' "$(json_get "$APP_METRICS" "descriptor_in_use")"
printf '%-24s %s\n' 'Descriptor peak' "$(json_get "$APP_METRICS" "descriptor_peak")"
printf '%-24s %s\n' 'Descriptor exhausted' "$(json_get "$APP_METRICS" "descriptor_exhausted")"
printf '%-24s %s bytes\n' 'MPP buffer used' "$(json_get "$APP_METRICS" "mpp_buffer_usage")"

# ====================== 六路流状态 ======================

printf '\n%s\n' '[ 六路流状态 / Six Stream Status ]'
printf '%s\n' '------------------------------------------------------------'
printf '%-8s %-6s %-6s %-6s %-6s %-8s %-8s %-8s\n' \
    'Stream' 'FPS' 'IFPS' 'Queue' 'Drop' 'Person' 'PPE' 'Status'
printf '%s\n' '------------------------------------------------------------'

# 解析各路流状态
STREAM_NAMES="Camera1 Camera2 Camera3 Camera4 Camera5 IMX415"
for i in 1 2 3 4 5 6; do
    stream_key="stream_$i"
    stream_fps=$(json_get "$APP_METRICS" "${stream_key}_fps")
    stream_ifps=$(json_get "$APP_METRICS" "${stream_key}_infer_fps")
    stream_queue=$(json_get "$APP_METRICS" "${stream_key}_queue")
    stream_drop=$(json_get "$APP_METRICS" "${stream_key}_dropped")
    stream_person=$(json_get "$APP_METRICS" "${stream_key}_person")
    stream_ppe=$(json_get "$APP_METRICS" "${stream_key}_ppe")
    stream_status=$(json_get "$APP_METRICS" "${stream_key}_status")

    stream_fps=${stream_fps:-0}
    stream_ifps=${stream_ifps:-0}
    stream_queue=${stream_queue:-0}
    stream_drop=${stream_drop:-0}
    stream_person=${stream_person:-0}
    stream_ppe=${stream_ppe:-0}
    stream_status=${stream_status:-"N/A"}

    # 根据状态设置颜色提示
    case "$stream_status" in
        "online"|"healthy") status_icon="✓" ;;
        "warning") status_icon="⚠" ;;
        "offline"|"error") status_icon="✗" ;;
        *) status_icon="-" ;;
    esac

    printf '%-8s %-6s %-6s %-6s %-6s %-8s %-8s %-8s\n' \
        "$status_icon $(echo $STREAM_NAMES | awk -v n=$i '{print $n}')" \
        "$stream_fps" "$stream_ifps" "$stream_queue" "$stream_drop" \
        "$stream_person" "$stream_ppe" "$stream_status"
done

# ====================== 服务状态 ======================

printf '\n%s\n' '[ 服务状态 / Services ]'
printf '%s\n' '------------------------------------------------------------'
for unit in rk_video_ai rkaiq_3A mosquitto; do
    active=$(systemctl is-active "$unit.service" 2>/dev/null || true)
    enabled=$(systemctl is-enabled "$unit.service" 2>/dev/null || true)
    case "$active" in
        active) icon="✓" ;;
        inactive|failed) icon="✗" ;;
        *) icon="?" ;;
    esac
    printf '%-24s %s %-9s boot=%s\n' "$unit" "$icon" "${active:-unknown}" "${enabled:-unknown}"
done

# ====================== 进程排行 ======================

printf '\n%s\n' '[ Top 进程 / Top Processes (100%%=1 core) ]'
printf '%s\n' '------------------------------------------------------------'
ps -eo pid,comm,%cpu,%mem --sort=-%cpu 2>/dev/null | head -n 9

# ====================== 告警信息 ======================

ALERTS=$(json_get_str "$APP_METRICS" "alerts")
if [ -n "$ALERTS" ] && [ "$ALERTS" != "null" ]; then
    printf '\n%s\n' '[ 告警 / Alerts ]'
    printf '%s\n' '------------------------------------------------------------'
    printf '%s\n' "$ALERTS"
fi

printf '\n%s\n' '============================================================'
printf 'Metrics file: %s\n' "$METRICS_FILE"
printf 'Last update: %s\n' "$(stat -c '%y' "$METRICS_FILE" 2>/dev/null || echo 'N/A')"
printf '============================================================\n'
