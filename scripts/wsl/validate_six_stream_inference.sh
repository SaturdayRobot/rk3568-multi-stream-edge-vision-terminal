#!/usr/bin/env bash
set -Eeuo pipefail

SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
REPO_ROOT="$(cd -- "${SCRIPT_DIR}/../.." && pwd -P)"
CONFIG_PATH="${REPO_ROOT}/config/sensors.ini"
DOCS_DIR="${REPO_ROOT}/docs/six_stream_inference"

usage() {
    printf 'Usage: %s [--config PATH] [--docs-dir PATH]\n' "${0##*/}"
}

while (($# > 0)); do
    case "$1" in
        --config)
            (($# >= 2)) || { printf 'ERROR: --config requires a path\n' >&2; exit 2; }
            CONFIG_PATH="$2"
            shift 2
            ;;
        --docs-dir)
            (($# >= 2)) || { printf 'ERROR: --docs-dir requires a path\n' >&2; exit 2; }
            DOCS_DIR="$2"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            printf 'ERROR: unknown argument: %s\n' "$1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

readonly CONFIG_PATH DOCS_DIR REPO_ROOT
readonly PLAN_DOC="${DOCS_DIR}/SIX_STREAM_INFERENCE_LATENCY_REMOTE_OPS_PLAN.md"
readonly TODO_DOC="${DOCS_DIR}/IMPLEMENTATION_AND_OPERATIONS_TODO.md"
readonly ENTRY_DOC="${DOCS_DIR}/README.md"
readonly BOARD_DOC="${DOCS_DIR}/AGENT_EXECUTION_CONTROL_BOARD.md"
readonly -a DOC_FILES=("${ENTRY_DOC}" "${PLAN_DOC}" "${TODO_DOC}" "${BOARD_DOC}")
DOCS_AVAILABLE=1
for doc in "${DOC_FILES[@]}"; do
    [[ -f "${doc}" ]] || DOCS_AVAILABLE=0
done
readonly DOCS_AVAILABLE

checks=0
failures=0

pass() {
    checks=$((checks + 1))
    printf 'PASS: %s\n' "$1"
}

fail() {
    checks=$((checks + 1))
    failures=$((failures + 1))
    printf 'FAIL: %s\n' "$1" >&2
}

require_file() {
    local path="$1"
    local description="$2"
    if [[ -f "${path}" ]]; then
        pass "${description}"
    else
        fail "${description}: missing ${path}"
    fi
}

search_q() {
    local pattern="$1"
    local path="$2"
    if command -v rg >/dev/null 2>&1; then
        rg -q -- "${pattern}" "${path}"
    else
        grep -q -E -- "${pattern}" "${path}"
    fi
}

require_contains() {
    local path="$1"
    local pattern="$2"
    local description="$3"
    if search_q "${pattern}" "${path}"; then
        pass "${description}"
    else
        fail "${description}: pattern not found in ${path}"
    fi
}

require_absent() {
    local path="$1"
    local pattern="$2"
    local description="$3"
    if search_q "${pattern}" "${path}"; then
        fail "${description}: forbidden pattern found in ${path}"
    else
        pass "${description}"
    fi
}

ini_section_count() {
    local section="$1"
    awk -v wanted="${section}" '
        {
            sub(/\r$/, "")
            if ($0 ~ /^[[:space:]]*[#;]/) next
            if (match($0, /^[[:space:]]*\[([^]]+)\][[:space:]]*$/, item) &&
                item[1] == wanted) count++
        }
        END { print count + 0 }
    ' "${CONFIG_PATH}"
}

ini_values() {
    local section="$1"
    local key="$2"
    awk -v wanted_section="${section}" -v wanted_key="${key}" '
        function trim(value) {
            sub(/^[[:space:]]+/, "", value)
            sub(/[[:space:]]+$/, "", value)
            return value
        }
        {
            sub(/\r$/, "")
            if ($0 ~ /^[[:space:]]*[#;]/) next
            if (match($0, /^[[:space:]]*\[([^]]+)\][[:space:]]*$/, item)) {
                current_section = item[1]
                next
            }
            if (current_section != wanted_section) next
            separator = index($0, "=")
            if (separator == 0) next
            current_key = trim(substr($0, 1, separator - 1))
            if (current_key != wanted_key) next
            value = trim(substr($0, separator + 1))
            sub(/[[:space:]]+[;#].*$/, "", value)
            print trim(value)
        }
    ' "${CONFIG_PATH}"
}

check_section_once() {
    local section="$1"
    local count
    count="$(ini_section_count "${section}")"
    if [[ "${count}" == "1" ]]; then
        pass "INI section [${section}] occurs once"
    else
        fail "INI section [${section}] expected once, found ${count}"
    fi
}

check_ini_eq() {
    local section="$1"
    local key="$2"
    local expected="$3"
    local description="$4"
    local -a values=()
    mapfile -t values < <(ini_values "${section}" "${key}")
    if ((${#values[@]} == 1)) && [[ "${values[0]}" == "${expected}" ]]; then
        pass "${description}"
    else
        fail "${description}: expected '${expected}', found '${values[*]-<missing>}'"
    fi
}

check_ini_absent() {
    local section="$1"
    local key="$2"
    local description="$3"
    local -a values=()
    mapfile -t values < <(ini_values "${section}" "${key}")
    if ((${#values[@]} == 0)); then
        pass "${description}"
    else
        fail "${description}: found '${values[*]}'"
    fi
}

check_ini_matches() {
    local section="$1"
    local key="$2"
    local pattern="$3"
    local description="$4"
    local -a values=()
    mapfile -t values < <(ini_values "${section}" "${key}")
    if ((${#values[@]} == 1)) && [[ "${values[0]}" =~ ${pattern} ]]; then
        pass "${description}"
    else
        fail "${description}: value '${values[*]-<missing>}' does not match ${pattern}"
    fi
}

check_markdown_links() {
    local temp_file="$1"
    local doc base target normalized
    : > "${temp_file}"
    for doc in "${DOC_FILES[@]}"; do
        base="${doc%/*}"
        while IFS= read -r target; do
            target="${target%%#*}"
            target="${target#<}"
            target="${target%>}"
            case "${target}" in
                ""|http:*|https:*|mailto:*) continue ;;
            esac
            normalized="${base}/${target}"
            if [[ ! -e "${normalized}" ]]; then
                printf '%s -> %s\n' "${doc}" "${target}" >> "${temp_file}"
            fi
        done < <(perl -ne 'while (/\]\(([^)]+)\)/g) { print "$1\n" }' "${doc}")
    done
    if [[ ! -s "${temp_file}" ]]; then
        pass "all local Markdown links resolve"
    else
        fail "missing local Markdown links: $(tr '\n' ';' < "${temp_file}")"
    fi
}

check_markdown_fences() {
    local doc count
    local bad=0
    for doc in "${DOC_FILES[@]}"; do
        count="$(rg -c '^```' "${doc}" || true)"
        count="${count:-0}"
        if ((count % 2 != 0)); then
            printf 'unpaired fence count=%s file=%s\n' "${count}" "${doc}" >&2
            bad=1
        fi
    done
    if ((bad == 0)); then
        pass "Markdown code fences are paired"
    else
        fail "one or more Markdown files have unpaired code fences"
    fi
}

check_markdown_tables() {
    local doc
    local bad=0
    for doc in "${DOC_FILES[@]}"; do
        if ! awk '
            function pipe_count(line, copy) {
                copy = line
                gsub(/\\\|/, "", copy)
                return gsub(/\|/, "|", copy)
            }
            /^\|/ {
                count = pipe_count($0)
                if (!in_table) {
                    expected = count
                    in_table = 1
                } else if (count != expected) {
                    printf "%s:%d: expected %d pipes, found %d\n",
                           FILENAME, FNR, expected, count > "/dev/stderr"
                    invalid = 1
                }
                next
            }
            { in_table = 0 }
            END { exit invalid ? 1 : 0 }
        ' "${doc}"; then
            bad=1
        fi
    done
    if ((bad == 0)); then
        pass "Markdown table column counts are consistent"
    else
        fail "one or more Markdown tables have inconsistent column counts"
    fi
}

require_file "${CONFIG_PATH}" "required input exists: ${CONFIG_PATH}"
if ((DOCS_AVAILABLE)); then
    for required in "${DOC_FILES[@]}"; do
        require_file "${required}" "required input exists: ${required}"
    done
else
    pass "legacy six_stream_inference docs are absent; document-only checks skipped"
fi

check_section_once "visible_inference"
check_ini_eq "visible_inference" "external_models" "coco,ppe" \
    "external RTSP model set is exactly coco,ppe"
check_ini_eq "visible_inference" "imx415_models" "coco,ppe" \
    "IMX415 model set is exactly coco,ppe"
check_ini_absent "visible_inference" "external_models_per_frame" \
    "legacy external models_per_frame key is absent"
check_ini_absent "visible_inference" "imx415_models_per_frame" \
    "legacy IMX415 models_per_frame key is absent"
check_ini_eq "visible_inference" "external_reuse_enable" "false" \
    "cross-stream inference result reuse is disabled"
check_ini_eq "visible_inference" "model_fire" "" \
    "Fire/Smoke model path is empty"
check_ini_matches "record" "pending_event_capacity" '^[1-9][0-9]*$' \
    "record pending event pool has a positive hard capacity"
check_ini_matches "record" "ring_packet_capacity" '^[1-9][0-9]*$' \
    "record pre-event ring has a positive packet cap"
check_ini_matches "record" "ring_max_mb" '^[1-9][0-9]*$' \
    "record pre-event ring has a positive byte cap"
check_section_once "record_upload"
check_ini_eq "record_upload" "enable" "false" \
    "recording upload stays opt-in until credentials are provisioned"
check_ini_matches "record_upload" "max_pending_uploads" '^[1-9][0-9]*$' \
    "recording upload queue has a positive hard capacity"
check_ini_matches "record_upload" "max_file_size_mb" '^[1-9][0-9]*$' \
    "recording upload limits a single clip size"

external_sections=(
    "video_source_external"
    "video_source_external_2"
    "video_source_external_3"
    "video_source_external_4"
    "video_source_external_5"
)
for index in "${!external_sections[@]}"; do
    section="${external_sections[index]}"
    camera_number=$((index + 1))
    check_section_once "${section}"
    check_ini_eq "${section}" "type" "rtsp" "${section} type is rtsp"
    check_ini_eq "${section}" "enable" "true" "${section} is enabled"
    check_ini_matches "${section}" "url" "^rtsp://.*/camera${camera_number}$" \
        "${section} maps to camera${camera_number}"
done

check_section_once "video_source_imx415"
check_ini_eq "video_source_imx415" "type" "v4l2" "IMX415 source type is v4l2"
check_ini_eq "video_source_imx415" "enable" "true" "IMX415 source is enabled"

specific_names=("camera1" "camera2" "camera3" "camera4" "camera5" "imx415")
for name in "${specific_names[@]}"; do
    section="specific_task_${name}"
    check_section_once "${section}"
    check_ini_eq "${section}" "enable" "false" "${section} defaults to disabled"
    check_ini_eq "${section}" "task_id" "${name}_specific" "${section} has an isolated task_id"
    check_ini_eq "${section}" "model_path" "" "${section} has no implicit model fallback"
    check_ini_eq "${section}" "failure_policy" "keep_person_ppe" \
        "${section} failure preserves person/PPE"
done

temporary_root="$(mktemp -d "${TMPDIR:-/tmp}/p0-009.XXXXXX")"
trap 'rm -rf -- "${temporary_root}"' EXIT
definitions="${temporary_root}/task-definitions.txt"
references="${temporary_root}/task-references.txt"
duplicates="${temporary_root}/task-duplicates.txt"
undefined="${temporary_root}/task-undefined.txt"

task_count=0
if ((DOCS_AVAILABLE)); then
if command -v rg >/dev/null 2>&1; then
    rg --no-filename -o '^- \[[^]]+\] `[A-Z][A-Z0-9]*-[0-9]+`' "${DOC_FILES[@]}" |
        sed -E 's/.*`([^`]+)`.*/\1/' | sort > "${definitions}"
    rg --no-filename -o '`[A-Z][A-Z0-9]*-[0-9]+`' "${DOC_FILES[@]}" |
        tr -d '`' | sort -u > "${references}"
else
    grep -hEo '^- \[[^]]+\] `[A-Z][A-Z0-9]*-[0-9]+`' "${DOC_FILES[@]}" |
        sed -E 's/.*`([^`]+)`.*/\1/' | sort > "${definitions}"
    grep -hEo '`[A-Z][A-Z0-9]*-[0-9]+`' "${DOC_FILES[@]}" |
        tr -d '`' | sort -u > "${references}"
fi
uniq -d "${definitions}" > "${duplicates}"
comm -13 <(sort -u "${definitions}") "${references}" > "${undefined}"
task_count="$(sort -u "${definitions}" | wc -l)"

if [[ ! -s "${duplicates}" ]]; then
    pass "task definitions are unique (${task_count} IDs)"
else
    fail "duplicate task definitions: $(tr '\n' ' ' < "${duplicates}")"
fi
if [[ ! -s "${undefined}" ]]; then
    pass "all exact task ID references resolve"
else
    fail "undefined task references: $(tr '\n' ' ' < "${undefined}")"
fi

check_markdown_links "${temporary_root}/missing-links.txt"
check_markdown_fences
check_markdown_tables

for gate in G0 G1 G2 G3 G4 G5 G6; do
    require_contains "${TODO_DOC}" "\\| ${gate} " "TODO defines ${gate}"
done

require_contains "${PLAN_DOC}" '默认 batch \\| batch=1|默认 batch.*batch=1' \
    "production default remains batch=1"
require_contains "${TODO_DOC}" 'COCO 与 PPE.*禁止.*同一 tensor batch' \
    "COCO and PPE cannot share one tensor batch"
require_contains "${TODO_DOC}" 'batch=2/3.*batch=6' \
    "Batch candidates follow 2/3 then optional 6"
require_contains "${TODO_DOC}" '未凑满达到等待预算后直接执行 batch=1' \
    "incomplete Batch assembly falls back to batch=1"
require_contains "${TODO_DOC}" 'RKNN 输出.*预分配|RKNN output get/release' \
    "RKNN output preallocation is required"
require_contains "${TODO_DOC}" '输入和输出都在模型 context 初始化时一次性分配' \
    "Batch tensor memory is allocated during model initialization"
require_contains "${TODO_DOC}" '有界对象池|固定容量对象池' \
    "bounded inference object pools are required"
require_contains "${TODO_DOC}" '所有运行时队列建立容量和满载策略' \
    "all runtime queues require capacity and overload policies"
require_contains "${TODO_DOC}" 'Mat::create\(\)' \
    "OpenCV buffers require Mat::create or fixed-buffer reuse"
require_contains "${TODO_DOC}" 'vector/string/Mat.*成员复用' \
    "large transient frame-path objects must be reused"
require_contains "${TODO_DOC}" 'DMA-BUF/CMA.*MPP' \
    "hardware buffers are monitored separately from process RSS"
require_contains "${TODO_DOC}" 'HLT-023.*HLT-025' \
    "jemalloc decision gate includes A/B, 72h, and rollback"
require_contains "${PLAN_DOC}" 'RemoteManager.*只在 edge-agent|`RemoteManager` 只在 edge-agent' \
    "RemoteManager ownership is isolated to edge-agent"
require_contains "${PLAN_DOC}" 'SO_PEERCRED' \
    "local IPC validates peer credentials"
require_contains "${TODO_DOC}" '请求队列有容量.*禁止阻塞视频实时线程' \
    "local IPC is bounded and does not block the video path"
require_contains "${TODO_DOC}" '禁止：跨进程传递或注入' \
    "cross-process inference pointers are forbidden"

unqualified_claims="${temporary_root}/unqualified-performance-claims.txt"
if rg -n \
    '板端性能(已经|已)达标|延迟(已经|已)达标|吞吐(已经|已)达标|稳定性(已经|已)通过|性能验收(已经|已)通过' \
    "${DOC_FILES[@]}" > "${unqualified_claims}"; then
    fail "unqualified achieved-performance claims: $(tr '\n' ';' < "${unqualified_claims}")"
else
    pass "no unqualified achieved-performance claim was found"
fi
else
    pass "legacy task-ID and Markdown checks skipped because ${DOCS_DIR} is not present"
fi

require_contains "${REPO_ROOT}/include/core/stream_identity.h" \
    'Invalid = 0' \
    "stable stream identity reserves zero as Invalid"
require_contains "${REPO_ROOT}/include/core/stream_identity.h" \
    'Imx415 = 6' \
    "stable stream identity maps IMX415 to six"
require_contains "${REPO_ROOT}/include/inference/runtime/inference_service.h" \
    'std::array<uint8_t, kInferencePolicyCount> policy_model_masks' \
    "inference configuration still has two policy route slots"
require_absent "${REPO_ROOT}/include/inference/runtime/inference_service.h" \
    'source_round_robin_|policy_models_per_frame' \
    "legacy InferenceService round-robin routing state is removed"
require_contains "${REPO_ROOT}/src/video/input/visible_rtsp_pipeline.cpp" \
    'desc.stream_id = stream_id_' \
    "external pipelines submit their own stable stream identity"
require_contains "${REPO_ROOT}/src/video/input/v4l2_camera_pipeline.cpp" \
    'StreamId::Imx415' \
    "IMX415 submits its explicit stable stream identity"
require_absent "${REPO_ROOT}/include" \
    'scheduler_slot' \
    "public headers no longer expose scheduler_slot"
require_absent "${REPO_ROOT}/src" \
    'scheduler_slot' \
    "runtime sources no longer use scheduler_slot"
require_contains "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'dims\[0\] != 1' \
    "current RKNN wrapper rejects non-batch1 input"
require_contains "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'dims\[0\] == 1' \
    "current RKNN wrapper requires batch1 output layout"
require_contains "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'rknn_outputs_get' \
    "current RKNN output path still uses outputs_get"
require_contains "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'rknn_outputs_release' \
    "current RKNN output path still uses outputs_release"
require_file "${REPO_ROOT}/include/platform/rockchip/rknn_preallocated_outputs.hpp" \
    "RKNN preallocated output owner exists"
require_contains "${REPO_ROOT}/include/platform/rockchip/rknn_preallocated_outputs.hpp" \
    'descriptor\.is_prealloc = 1' \
    "RKNN output descriptors use caller preallocation"
require_contains "${REPO_ROOT}/include/platform/rockchip/rknn_preallocated_outputs.hpp" \
    'descriptor\.size < logical_sizes_\[index\]' \
    "RKNN returned output size cannot underflow logical tensor bytes"
require_contains "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'output_buffers_\.initialize\(output_attrs, io_num\.n_output, false\)' \
    "RKNN output storage is allocated during model initialization"
require_contains "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'output_buffers_\.pointerView\(\)' \
    "FD inference path reuses the persistent output pointer view"
require_contains "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'int warmUp\(std::mutex\* npu_mutex = nullptr\)' \
    "RKNN wrapper has a bound-input warm-up entry"
require_absent "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'interf\(|ori_img|setSharedPreproc|getPreprocessedBuf|draw_result' \
    "legacy Mat/shared-preprocess RKNN pool API is removed"
require_absent "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'rknn_output outputs\[' \
    "RKNN frame path no longer creates an output VLA"
require_absent "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'std::vector<void\*> output_buffers' \
    "RKNN frame path no longer creates output pointer vectors"
require_file "${REPO_ROOT}/include/core/fixed_latest_slot_mailbox.h" \
    "fixed latest-slot mailbox exists"
require_file "${REPO_ROOT}/tests/fixed_latest_slot_mailbox_test.cpp" \
    "fixed latest-slot mailbox host test exists"
require_contains "${REPO_ROOT}/include/video/input/v4l2_camera_pipeline.h" \
    'kInferenceFrameSlotCount = 3' \
    "IMX415 inference mailbox has exactly three fixed slots"
require_contains "${REPO_ROOT}/include/video/input/v4l2_camera_pipeline.h" \
    'std::array<InferenceFrameSlot, kInferenceFrameSlotCount> inference_frames_' \
    "IMX415 inference frames use a fixed-size array"
require_contains "${REPO_ROOT}/src/video/input/v4l2_camera_pipeline.cpp" \
    'prepareInferenceBuffers\(\)' \
    "IMX415 fixed Mats are prepared before worker threads"
require_contains "${REPO_ROOT}/src/video/input/v4l2_camera_pipeline.cpp" \
    'ScopedMailboxProducerLease<Mailbox>' \
    "IMX415 producer slot is protected by an exception-safe scope lease"
require_contains "${REPO_ROOT}/src/video/input/v4l2_camera_pipeline.cpp" \
    'ScopedMailboxConsumerLease<Mailbox>' \
    "IMX415 consumer slot is protected by an exception-safe scope lease"
require_contains "${REPO_ROOT}/tests/fixed_latest_slot_mailbox_test.cpp" \
    'testProducerLeaseCancelsAfterException' \
    "producer exception fault injection is covered"
require_contains "${REPO_ROOT}/tests/fixed_latest_slot_mailbox_test.cpp" \
    'testConsumerLeaseReleasesAfterException' \
    "consumer exception fault injection is covered"
require_absent "${REPO_ROOT}/src/video/input/v4l2_camera_pipeline.cpp" \
    'cv::Mat retired_inference_frame|cv::Mat rotated|cv::Mat compact' \
    "IMX415 frame path no longer creates temporary large Mats"
require_absent "${REPO_ROOT}/src/video/input/v4l2_camera_pipeline.cpp" \
    'std::move\(inference_frame_\)|inference_frame_ = frame' \
    "IMX415 frame path no longer rotates Mat ownership"
require_file "${REPO_ROOT}/include/platform/rockchip/rknn_bound_input_plan.hpp" \
    "RKNN fixed input layout planner exists"
require_file "${REPO_ROOT}/tests/rknn_bound_input_plan_test.cpp" \
    "RKNN fixed input layout host test exists"
require_contains "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'makeRknnBoundInputPlan' \
    "RKNN input allocation uses the checked fixed layout plan"
require_contains "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'zero_copy_input_ready_ && input_mem_ != nullptr' \
    "model validity requires a fixed bound input tensor"
require_contains "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'input_mem_->fd < 0 \|\| !input_mem_->virt_addr' \
    "fixed RKNN input requires both DMA fd and CPU mapping"
require_absent "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'rknn_inputs_set\(' \
    "RKNN wrapper has no dynamic inputs_set fallback"
require_file "${REPO_ROOT}/include/core/fixed_ring_buffer.hpp" \
    "fixed non-growing ring buffer exists"
require_file "${REPO_ROOT}/tests/fixed_ring_buffer_test.cpp" \
    "fixed ring buffer host test exists"
require_contains "${REPO_ROOT}/include/storage/event_recorder.h" \
    'FixedRingBuffer<Event, kMaxPendingEventCapacity> pending_events_' \
    "pending recorder events use a fixed-capacity pool"
require_contains "${REPO_ROOT}/include/storage/event_recorder.h" \
    'FixedRingBuffer<std::shared_ptr<EncodedPacket>' \
    "pre-event packets use a fixed-capacity ring"
require_contains "${REPO_ROOT}/src/storage/event_recorder.cpp" \
    'ring_bytes_ > ring_bytes_capacity_ - packet_bytes' \
    "pre-event ring enforces a payload byte cap without overflow"
require_file "${REPO_ROOT}/include/storage/recorder_lifecycle_state.hpp" \
    "recorder lifecycle state reset exists"
require_file "${REPO_ROOT}/tests/recorder_lifecycle_state_test.cpp" \
    "recorder stop-start regression test exists"
require_absent "${REPO_ROOT}/CMakeLists.txt" \
    '[Ss][Qq][Ll]ite|sqlite' \
    "SQLite is absent from the application build"
require_file "${REPO_ROOT}/include/storage/recording_uploader.h" \
    "bounded recording uploader exists"
require_contains "${REPO_ROOT}/include/storage/recording_uploader.h" \
    'std::deque<std::shared_ptr<UploadTask>> task_queue_' \
    "recording uploader owns an explicit pending queue"
require_contains "${REPO_ROOT}/src/storage/recording_uploader.cpp" \
    'task_queue_\.size\(\) >= static_cast<size_t>\(config.max_pending_uploads\)' \
    "recording uploader rejects tasks after its configured capacity"
require_file "${REPO_ROOT}/include/video/input/fixed_descriptor_pool.hpp" \
    "fixed decoded descriptor pool exists"
require_file "${REPO_ROOT}/tests/fixed_descriptor_pool_test.cpp" \
    "fixed decoded descriptor pool host test exists"
require_contains "${REPO_ROOT}/include/video/input/stream_loader.h" \
    'FixedDescriptorPool<' \
    "RTSP decoded descriptors use a fixed-capacity pool"
require_absent "${REPO_ROOT}/include/video/input/stream_loader.h" \
    'out_desc_to_holder_|std::deque<uint64_t> ready_queue_' \
    "RTSP loader no longer owns growing descriptor containers"
require_absent "${REPO_ROOT}/src/video/input/stream_loader.cpp" \
    'make_shared<DecodedFrameSlot>|out_desc_to_holder_' \
    "RTSP frame callback no longer allocates descriptor holders"
require_contains "${REPO_ROOT}/src/video/input/stream_loader.cpp" \
    'descriptor_pool_\.exhaustedTotal\(\)' \
    "descriptor pool exhaustion is exposed as a runtime metric"
require_file "${REPO_ROOT}/tests/bounded_queue_test.cpp" \
    "preallocated bounded queue host test exists"
require_contains "${REPO_ROOT}/include/core/bounded_queue.hpp" \
    'std::vector<std::optional<T>> slots_' \
    "bounded queue allocates ring slots during construction"
require_absent "${REPO_ROOT}/include/core/bounded_queue.hpp" \
    'std::queue<T>|#include <queue>' \
    "bounded queue frame path no longer allocates STL queues"
require_contains "${REPO_ROOT}/src/inference/scheduling/inference_scheduler.cpp" \
    'config.capacity > kInferenceSchedulerMaxCapacity' \
    "inference scheduler configuration has a hard maximum"
require_contains "${REPO_ROOT}/src/video/output/encoded_media_service.cpp" \
    'clamp\(config_\.frame_queue_size, 1, 16\)' \
    "encoder frame queue configuration has a hard maximum"
require_file "${REPO_ROOT}/tests/postprocess_workspace_test.cpp" \
    "preallocated postprocess workspace host test exists"
require_contains "${REPO_ROOT}/include/inference/postprocess/postprocess.h" \
    'struct Yolov8PostprocessWorkspace' \
    "model-owned fixed postprocess workspace exists"
require_contains "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'postprocess_workspace_\.initialize' \
    "postprocess storage is allocated during model initialization"
require_contains "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'class_num, postprocess_workspace_' \
    "both RKNN paths reuse the model-owned postprocess workspace"
require_absent "${REPO_ROOT}/src/inference/postprocess/postprocess.cpp" \
    'std::set<int>|boxes\.insert|probabilities\.push_back|classes\.push_back|std::vector<int> order' \
    "postprocess frame path no longer grows candidate containers"
require_contains "${REPO_ROOT}/tests/postprocess_workspace_test.cpp" \
    'workspace\.boxes\.data\(\) == boxes_storage' \
    "postprocess workspace address stability is covered"
require_contains "${REPO_ROOT}/tests/postprocess_workspace_test.cpp" \
    'workspace\.labels\.data\(\) == labels_storage' \
    "postprocess label storage address stability is covered"
require_contains "${REPO_ROOT}/src/inference/runtime/inference_service.cpp" \
    'bool InferenceService::executeJob' \
    "InferenceService executeJob remains the production inference entry"
require_contains "${REPO_ROOT}/src/inference/runtime/inference_service.cpp" \
    'model->prepareFromFd' \
    "executeJob still prepares DMA-BUF input through RGA"
require_contains "${REPO_ROOT}/src/inference/runtime/inference_service.cpp" \
    'model->inferPrepared\(output, &npu_mutex_\)' \
    "executeJob still executes one prepared RKNN model"
require_absent "${REPO_ROOT}/src/inference/runtime/inference_service.cpp" \
    'executeInferenceCore|InferenceService::infer\(|InferenceService::inferFromFd' \
    "legacy aggregate InferenceService core entry points are removed"
require_contains "${REPO_ROOT}/include/video/output/encoded_media_service.h" \
    'RgaDmaComposeTaskArray dma_layers' \
    "six-stream DMA composition tasks use fixed slots"
require_contains "${REPO_ROOT}/src/platform/rockchip/rga_dma_operations.cpp" \
    'std::array<rga_buffer_handle_t, kMaxRgaDmaComposeTasks>' \
    "RGA source handles use fixed frame-path storage"
require_absent "${REPO_ROOT}/src/platform/rockchip/rga_dma_operations.cpp" \
    'std::vector<rga_buffer_handle_t>|std::vector<rga_buffer_t>|std::vector<im_rect>' \
    "RGA DMA compositor no longer allocates transient vectors"
require_absent "${REPO_ROOT}/src/video/composition/mosaic_stream_pipeline.cpp" \
    'output\.dma_layers\.reserve|output\.dma_layers\.push_back' \
    "mosaic DMA task submission no longer grows a per-frame vector"
require_contains "${REPO_ROOT}/src/video/composition/mosaic_stream_pipeline.cpp" \
    'overlay_plan\.items\[overlay_plan\.item_count\+\+\]' \
    "mosaic overlay candidates use fixed frame-path storage"
require_absent "${REPO_ROOT}/src/video/composition/mosaic_stream_pipeline.cpp" \
    'std::vector<Candidate>' \
    "mosaic overlay deduplication no longer allocates candidate vectors"
require_file "${REPO_ROOT}/include/video/composition/mosaic_overlay_plan.h" \
    "fixed mosaic overlay plan exists"
require_contains "${REPO_ROOT}/include/video/output/encoded_media_service.h" \
    'MosaicLumaOverlayPlan luma_overlay' \
    "composed frames carry fixed overlay storage"
require_absent "${REPO_ROOT}/include/video/output/encoded_media_service.h" \
    'std::function<void\\(cv::Mat&\\)>|draw_luma_overlay' \
    "composed frames no longer allocate captured overlay callbacks"
require_absent "${REPO_ROOT}/src/video/composition/mosaic_stream_pipeline.cpp" \
    'std::vector<OverlayItem>|std::vector<TileLabel>|auto draw_overlay = \[' \
    "mosaic direct path no longer builds transient overlay containers"
require_contains "${REPO_ROOT}/include/video/core/frame_hub.h" \
    'FixedRingBuffer<FrameSnapshot, kMaxFrameSyncQueueDepth>' \
    "FrameHub synchronization history uses fixed storage"
require_absent "${REPO_ROOT}/include/video/core/frame_hub.h" \
    'std::deque<FrameSnapshot>' \
    "FrameHub no longer allocates deque nodes for synchronization history"
require_contains "${REPO_ROOT}/src/video/core/frame_hub.cpp" \
    'std::clamp\(depth, size_t\{2\}, kMaxFrameSyncQueueDepth\)' \
    "FrameHub synchronization depth has a hard maximum"
require_contains "${REPO_ROOT}/include/video/core/frame_hub.h" \
    'using SnapshotArray = std::array<FrameSnapshot, kMosaicSourceCount>' \
    "six-stream snapshots use fixed storage"
require_contains "${REPO_ROOT}/include/video/core/frame_hub.h" \
    'std::array<uint64_t, kMosaicSourceCount> dropped' \
    "six-stream synchronization drop counters use fixed storage"
require_absent "${REPO_ROOT}/src/video/core/frame_hub.cpp" \
    'std::vector|\.push_back\(|\.reserve\(|\.emplace_back\(' \
    "FrameHub frame and synchronization paths no longer grow STL containers"
require_absent "${REPO_ROOT}/src/video/composition/mosaic_stream_pipeline.cpp" \
    'std::vector<FrameHub::FrameSnapshot>|std::vector<FrameSource> sources' \
    "mosaic frame path reuses fixed six-stream snapshot arrays"
require_contains "${REPO_ROOT}/include/storage/event_recorder.h" \
    'std::vector<uint8_t> data;' \
    "encoded packet payload is owned inline by the shared packet"
require_absent "${REPO_ROOT}/src/video/output/encoded_media_service.cpp" \
    'make_shared<std::vector<uint8_t>>' \
    "encoded frame path no longer allocates a second shared payload owner"
require_file "${REPO_ROOT}/tests/board_status_collector_test.cpp" \
    "process and hardware memory telemetry host test exists"
require_contains "${REPO_ROOT}/include/monitoring/board_status_collector.h" \
    'process_pss_kb' \
    "board telemetry exposes process PSS"
require_contains "${REPO_ROOT}/include/monitoring/board_status_collector.h" \
    'process_anon_rss_kb' \
    "board telemetry exposes anonymous resident memory"
require_contains "${REPO_ROOT}/src/monitoring/board_status_collector.cpp" \
    'dlsym\(RTLD_DEFAULT, "mallinfo2"\)' \
    "glibc heap telemetry probes mallinfo2 without a target ABI dependency"
require_contains "${REPO_ROOT}/src/monitoring/board_status_collector.cpp" \
    'stats\.allocated' \
    "board telemetry exposes jemalloc aggregate statistics when available"
require_contains "${REPO_ROOT}/include/monitoring/board_status_collector.h" \
    'cma_free_kb' \
    "board telemetry exposes CMA availability"
require_contains "${REPO_ROOT}/include/monitoring/board_status_collector.h" \
    'dmabuf_total_bytes' \
    "board telemetry exposes system DMA-BUF usage"
require_contains "${REPO_ROOT}/src/monitoring/board_status_collector.cpp" \
    '/proc/self/smaps_rollup' \
    "process private memory is sampled from smaps rollup"
require_contains "${REPO_ROOT}/src/monitoring/board_status_collector.cpp" \
    '/sys/kernel/dmabuf/buffers' \
    "DMA-BUF telemetry supports sysfs buffer statistics"
require_contains "${REPO_ROOT}/src/app/runtime_monitor.cpp" \
    'mpp_buffer_usage_bytes' \
    "each RTSP stream reports MPP buffer-group usage"
require_contains "${REPO_ROOT}/src/video/codec/mpp_decoder.cpp" \
    'mpp_buffer_group_usage' \
    "MPP decoder samples its configured buffer-group usage"
if awk '
    /ret = rknn_outputs_get\(/ { get_calls++ }
    /if \(rknn_outputs_release\(/ { release_calls++ }
    END { exit (get_calls == 2 && release_calls == 2) ? 0 : 1 }
' "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp"; then
    pass "both RKNN inference paths pair one outputs_get with one outputs_release"
else
    fail "RKNN output get/release call count is not exactly two paired paths"
fi
require_file "${REPO_ROOT}/include/inference/model/model_registry.h" \
    "ModelRegistry public header exists"
require_file "${REPO_ROOT}/include/inference/scheduling/inference_job.h" \
    "InferenceJob public header exists"
require_file "${REPO_ROOT}/src/inference/scheduling/inference_job.cpp" \
    "InferenceJob implementation exists"
require_file "${REPO_ROOT}/tests/inference_job_test.cpp" \
    "InferenceJob host test exists"
require_contains "${REPO_ROOT}/include/inference/scheduling/inference_job.h" \
    'ModelHandle model_handle' \
    "InferenceJob carries a stable model handle"
require_contains "${REPO_ROOT}/include/inference/scheduling/inference_job.h" \
    'std::uint32_t model_generation' \
    "InferenceJob carries an explicit model generation"
require_contains "${REPO_ROOT}/include/inference/scheduling/inference_job.h" \
    'Specific = 3' \
    "InferenceJob can express per-stream Specific work"
require_absent "${REPO_ROOT}/include/inference/scheduling/inference_job.h" \
    'model_id|model_version|std::string' \
    "InferenceJob does not own per-job model identity strings"
require_contains "${REPO_ROOT}/tests/inference_job_test.cpp" \
    'stream <= pipeline::kStreamCount' \
    "InferenceJob test covers all six stable streams"
require_contains "${REPO_ROOT}/src/inference/scheduling/inference_job.cpp" \
    'model_entry->generation != job.model_generation' \
    "InferenceJob rejects mismatched model generations"
require_contains "${REPO_ROOT}/CMakeLists.txt" \
    'src/inference/scheduling/inference_job.cpp' \
    "InferenceJob implementation is linked into the application"
require_file "${REPO_ROOT}/include/inference/scheduling/inference_scheduler.h" \
    "single InferenceScheduler public header exists"
require_file "${REPO_ROOT}/src/inference/scheduling/inference_scheduler.cpp" \
    "single InferenceScheduler implementation exists"
require_file "${REPO_ROOT}/tests/inference_scheduler_test.cpp" \
    "InferenceScheduler host test exists"
require_contains "${REPO_ROOT}/include/inference/scheduling/inference_scheduler.h" \
    'kStreamCount \* kInferenceTaskClassesPerStream' \
    "scheduler capacity covers six streams and four task classes"
require_contains "${REPO_ROOT}/include/inference/scheduling/inference_scheduler.h" \
    'std::array<Slot, kInferenceSchedulerMaxCapacity> slots_' \
    "scheduler jobs use fixed-capacity slots"
require_contains "${REPO_ROOT}/include/inference/scheduling/inference_scheduler.h" \
    'kInferenceSchedulerMaxCapacity> flow_high_water_' \
    "scheduler keeps a fixed high-water tombstone per flow"
require_absent "${REPO_ROOT}/include/inference/scheduling/inference_scheduler.h" \
    'std::vector|std::deque|std::list|std::unordered_map' \
    "scheduler does not own growing job containers"
require_contains "${REPO_ROOT}/src/inference/scheduling/inference_scheduler.cpp" \
    'validateInferenceJob\(job\)' \
    "scheduler validates every submitted job"
require_contains "${REPO_ROOT}/src/inference/scheduling/inference_scheduler.cpp" \
    'slot.job.stream_id == job.stream_id' \
    "scheduler latest-job flow includes stream identity"
require_contains "${REPO_ROOT}/src/inference/scheduling/inference_scheduler.cpp" \
    'slot.job.task_class == job.task_class' \
    "scheduler latest-job flow includes task class"
require_contains "${REPO_ROOT}/src/inference/scheduling/inference_scheduler.cpp" \
    'purgeExpiredLocked' \
    "scheduler purges expired jobs before selection"
require_contains "${REPO_ROOT}/src/inference/scheduling/inference_scheduler.cpp" \
    'now_mono_ns < job.capture_mono_ns' \
    "scheduler rejects submission before frame capture"
require_contains "${REPO_ROOT}/src/inference/scheduling/inference_scheduler.cpp" \
    '不能先用全局 EDF' \
    "scheduler core keeps fixed-task fairness before deadline tie-breaks"
require_absent "${REPO_ROOT}/src/inference/scheduling/inference_scheduler.cpp" \
    'rknn_|InferenceService|npu_mutex_' \
    "scheduler core does not bypass the future NPU worker"
require_contains "${REPO_ROOT}/tests/inference_scheduler_test.cpp" \
    'stream <= pipeline::kStreamCount' \
    "scheduler test covers all six streams"
require_contains "${REPO_ROOT}/tests/inference_scheduler_test.cpp" \
    'task <= pipeline::kInferenceTaskClassesPerStream' \
    "scheduler test covers all four task classes per stream"
require_contains "${REPO_ROOT}/tests/inference_scheduler_test.cpp" \
    'RejectedCapacity' \
    "scheduler test covers fixed-capacity rejection"
require_contains "${REPO_ROOT}/tests/inference_scheduler_test.cpp" \
    'stats.replacements == 594' \
    "scheduler test covers concurrent latest-job replacement"
require_contains "${REPO_ROOT}/tests/inference_scheduler_test.cpp" \
    'old_generation_after_take' \
    "scheduler test rejects old generation after take"
require_contains "${REPO_ROOT}/tests/inference_scheduler_test.cpp" \
    'old_generation_after_expiry' \
    "scheduler test rejects old generation after expiry purge"
require_contains "${REPO_ROOT}/tests/inference_scheduler_test.cpp" \
    'old_identity_after_take' \
    "scheduler test rejects old model identity after take"
require_contains "${REPO_ROOT}/tests/inference_scheduler_test.cpp" \
    'future_capture' \
    "scheduler test rejects submission before capture"
require_contains "${REPO_ROOT}/CMakeLists.txt" \
    'src/inference/scheduling/inference_scheduler.cpp' \
    "InferenceScheduler core is linked into the application"
require_file "${REPO_ROOT}/include/inference/scheduling/npu_inference_worker.h" \
    "single NPU inference worker header exists"
require_file "${REPO_ROOT}/src/inference/scheduling/npu_inference_worker.cpp" \
    "single NPU inference worker implementation exists"
require_file "${REPO_ROOT}/tests/npu_inference_worker_test.cpp" \
    "single NPU inference worker host test exists"
require_contains "${REPO_ROOT}/include/inference/scheduling/npu_inference_worker.h" \
    'std::thread worker_' \
    "NPU inference worker owns exactly one execution thread"
require_absent "${REPO_ROOT}/include/inference/scheduling/npu_inference_worker.h" \
    'std::vector|std::deque|BoundedQueue|std::queue' \
    "NPU worker does not create a second job queue"
require_contains "${REPO_ROOT}/src/inference/scheduling/npu_inference_worker.cpp" \
    'scheduler_->submit' \
    "NPU worker submits through the single scheduler"
require_contains "${REPO_ROOT}/src/inference/scheduling/npu_inference_worker.cpp" \
    'scheduler_->tryTake' \
    "NPU worker consumes only scheduler-selected jobs"
require_contains "${REPO_ROOT}/src/inference/scheduling/npu_inference_worker.cpp" \
    'scheduler_->nextReleaseNs' \
    "future-release jobs use scheduler wake timing"
require_contains "${REPO_ROOT}/src/inference/scheduling/npu_inference_worker.cpp" \
    'wake_cv_.wait_for' \
    "idle NPU worker uses interruptible waiting"
require_contains "${REPO_ROOT}/src/inference/scheduling/npu_inference_worker.cpp" \
    'std::lock_guard<std::mutex> lock\(wake_mutex_\)' \
    "wake sequence updates share the condition-variable mutex"
require_contains "${REPO_ROOT}/src/inference/scheduling/npu_inference_worker.cpp" \
    'worker_.get_id\(\) == std::this_thread::get_id\(\)' \
    "worker self-stop never attempts to join itself"
require_contains "${REPO_ROOT}/src/inference/scheduling/npu_inference_worker.cpp" \
    'pthread_setname_np\(pthread_self\(\), \"npu-infer\"\)' \
    "NPU worker has an observable thread name"
require_contains "${REPO_ROOT}/src/inference/scheduling/npu_inference_worker.cpp" \
    'result_store_->publish' \
    "worker publishes completed jobs to ResultStore"
require_contains "${REPO_ROOT}/src/inference/scheduling/npu_inference_worker.cpp" \
    'executor_exceptions_\.inc' \
    "executor exceptions are isolated and counted"
require_contains "${REPO_ROOT}/tests/npu_inference_worker_test.cpp" \
    'maximum_active.load\(\) == 1' \
    "worker test proves single execution concurrency"
require_contains "${REPO_ROOT}/tests/npu_inference_worker_test.cpp" \
    'stats.submitted == 11' \
    "worker test covers deterministic submitted count"
require_contains "${REPO_ROOT}/tests/npu_inference_worker_test.cpp" \
    'stats.executed == 10' \
    "worker test covers success and fault execution paths"
require_contains "${REPO_ROOT}/tests/npu_inference_worker_test.cpp" \
    'stats.publish_rejections == 1' \
    "worker test covers invalid result publication rejection"
require_contains "${REPO_ROOT}/tests/npu_inference_worker_test.cpp" \
    'self_stop_worker.stop\(\)' \
    "worker test covers executor-initiated self-stop"
require_contains "${REPO_ROOT}/tests/npu_inference_worker_test.cpp" \
    'frame <= 100' \
    "worker test stresses empty-wait wakeup transitions"
require_contains "${REPO_ROOT}/tests/npu_inference_worker_test.cpp" \
    'std::chrono::milliseconds\(500\)' \
    "wakeup stress test detects a lost 1000ms notification"
require_contains "${REPO_ROOT}/CMakeLists.txt" \
    'src/inference/scheduling/npu_inference_worker.cpp' \
    "single NPU inference worker is linked into the application"
require_file "${REPO_ROOT}/include/inference/results/result_store.h" \
    "fixed ResultStore public header exists"
require_file "${REPO_ROOT}/src/inference/results/result_store.cpp" \
    "fixed ResultStore implementation exists"
require_file "${REPO_ROOT}/tests/result_store_test.cpp" \
    "ResultStore host test exists"
require_contains "${REPO_ROOT}/include/inference/results/result_store.h" \
    'std::array<Slot, kResultStoreCapacity> slots_' \
    "ResultStore owns fixed-capacity slots"
require_absent "${REPO_ROOT}/include/inference/results/result_store.h" \
    'std::vector|std::deque|std::unordered_map' \
    "ResultStore does not own growing containers"
require_contains "${REPO_ROOT}/include/inference/results/result_store.h" \
    'ModelRegistry::EntryPtr model_entry' \
    "stored results retain immutable model metadata"
require_contains "${REPO_ROOT}/src/inference/results/result_store.cpp" \
    'slot.record.model_handle == model_handle' \
    "ResultStore queries require the exact model handle"
require_contains "${REPO_ROOT}/src/inference/results/result_store.cpp" \
    'slot.record.model_generation == model_generation' \
    "ResultStore queries require the exact model generation"
require_contains "${REPO_ROOT}/src/inference/results/result_store.cpp" \
    'job.frame_id <= current.frame_id' \
    "older results cannot replace a newer flow result"
require_contains "${REPO_ROOT}/src/inference/results/result_store.cpp" \
    'completed_mono_ns > job.expire_ns' \
    "expired inference results cannot enter ResultStore"
require_contains "${REPO_ROOT}/tests/result_store_test.cpp" \
    'stream <= pipeline::kStreamCount' \
    "ResultStore test covers all six stable streams"
require_contains "${REPO_ROOT}/tests/result_store_test.cpp" \
    'kResultStoreCapacity \+ 1' \
    "ResultStore test covers deterministic capacity overflow"
require_contains "${REPO_ROOT}/CMakeLists.txt" \
    'src/inference/results/result_store.cpp' \
    "ResultStore implementation is linked into the application"
require_absent "${REPO_ROOT}/CMakeLists.txt" \
    'src/inference/results/inference_result_collection.cpp' \
    "legacy aggregate inference collection implementation is not linked into the application"
require_file "${REPO_ROOT}/include/inference/results/inference_result_collection.h" \
    "fixed inference result collection header exists"
require_file "${REPO_ROOT}/src/inference/results/inference_result_collection.cpp" \
    "fixed inference result collection implementation exists"
require_file "${REPO_ROOT}/tests/inference_result_collection_test.cpp" \
    "inference result collection host test exists"
require_contains "${REPO_ROOT}/include/inference/results/inference_result_collection.h" \
    'std::array<CollectedInferenceResult,' \
    "inference results use fixed-capacity storage"
require_contains "${REPO_ROOT}/include/inference/results/inference_result_collection.h" \
    'kMaxCollectedInferenceResults = 8' \
    "result capacity covers Person, PPE and six Specific tasks"
require_absent "${REPO_ROOT}/include/inference/runtime/inference_service.h" \
    'struct InferenceResult|InferenceFrameDesc|inferFromFd|executeInferenceCore|InferenceResult infer\(' \
    "legacy aggregate InferenceService API is removed"
require_absent "${REPO_ROOT}/include/inference/runtime/inference_service.h" \
    'updated_mask|array<detect_result_group_t, kMaxInferenceModels> detections' \
    "InferenceResult no longer exposes an 8-bit mask or fixed model-slot array"
require_absent "${REPO_ROOT}/src/inference/runtime/inference_service.cpp" \
    'updated_mask|result\\.detections' \
    "inference producer no longer writes mask-indexed results"
require_absent "${REPO_ROOT}/src/video/input/visible_rtsp_pipeline.cpp" \
    'updated_mask|result\\.detections' \
    "RTSP consumers no longer read mask-indexed results"
require_absent "${REPO_ROOT}/src/video/input/v4l2_camera_pipeline.cpp" \
    'updated_mask|result\\.detections' \
    "IMX415 consumer no longer reads mask-indexed results"
require_contains "${REPO_ROOT}/tests/inference_result_collection_test.cpp" \
    'stream <= pipeline::kStreamCount' \
    "result collection test covers all six Specific stream identities"
require_contains "${REPO_ROOT}/tests/inference_result_collection_test.cpp" \
    'RejectedDuplicate' \
    "result collection rejects duplicate identities"
require_contains "${REPO_ROOT}/tests/inference_result_collection_test.cpp" \
    'RejectedFull' \
    "result collection rejects capacity overflow"
require_contains "${REPO_ROOT}/src/inference/results/inference_result_collection.cpp" \
    'item.task_class == task_class' \
    "result collection enforces one identity per stream and task"
require_contains "${REPO_ROOT}/src/inference/results/inference_result_collection.cpp" \
    'model_slot >= kCompatibleInferenceModelSlotCount' \
    "result collection rejects out-of-range compatibility slots"
require_contains "${REPO_ROOT}/tests/inference_result_collection_test.cpp" \
    'v1_then_v2' \
    "result collection rejects v2 after an existing flow result"
require_contains "${REPO_ROOT}/tests/inference_result_collection_test.cpp" \
    'v2_then_v1' \
    "result collection rejects a reverse-order old generation"
require_contains "${REPO_ROOT}/src/inference/results/inference_result_collection.cpp" \
    'model_slot == kNoInferenceModelSlot' \
    "sentinel model slots cannot be queried as real compatibility slots"
require_file "${REPO_ROOT}/include/inference/results/detection_result_cache.h" \
    "generation-aware fixed detection cache header exists"
require_file "${REPO_ROOT}/src/inference/results/detection_result_cache.cpp" \
    "generation-aware fixed detection cache implementation exists"
require_file "${REPO_ROOT}/tests/detection_result_cache_test.cpp" \
    "interleaved model-generation cache test exists"
require_contains "${REPO_ROOT}/src/inference/results/detection_result_cache.cpp" \
    'result.model_generation <= generations_\[slot\]' \
    "detection cache rejects late results from an older generation"
require_contains "${REPO_ROOT}/src/inference/results/detection_result_cache.cpp" \
    'clearPayloads\(\)' \
    "identity changes invalidate cached detection payloads"
require_contains "${REPO_ROOT}/tests/detection_result_cache_test.cpp" \
    'RejectedStaleGeneration' \
    "generation cache test covers interleaved stale-result rejection"
require_contains "${REPO_ROOT}/tests/detection_result_cache_test.cpp" \
    'generation\(pipeline::kPpeInferenceModelSlot\) == 2' \
    "generation tombstone survives another slot replacement"
require_contains "${REPO_ROOT}/tests/detection_result_cache_test.cpp" \
    'RejectedStaleIdentity' \
    "registration-order tombstone rejects an old model identity"
require_contains "${REPO_ROOT}/src/video/input/visible_rtsp_pipeline.cpp" \
    'detection_cache_.update' \
    "RTSP pipeline uses the shared generation-aware cache"
require_contains "${REPO_ROOT}/src/video/input/v4l2_camera_pipeline.cpp" \
    'detection_cache_.update' \
    "IMX415 pipeline uses the shared generation-aware cache"
require_contains "${REPO_ROOT}/CMakeLists.txt" \
    'src/inference/results/detection_result_cache.cpp' \
    "generation-aware detection cache is linked into the application"
require_file "${REPO_ROOT}/src/inference/model/model_registry.cpp" \
    "ModelRegistry implementation exists"
require_file "${REPO_ROOT}/tests/model_registry_test.cpp" \
    "ModelRegistry host test exists"
require_contains "${REPO_ROOT}/include/inference/model/model_registry.h" \
    'std::shared_ptr<const ModelRegistryEntry>' \
    "ModelRegistry exposes immutable entry snapshots"
require_contains "${REPO_ROOT}/include/inference/model/model_registry.h" \
    'beginReplacement' \
    "ModelRegistry defines generation replacement"
require_contains "${REPO_ROOT}/include/inference/model/model_registry.h" \
    'last_generation_by_id_' \
    "ModelRegistry retains per-model generation across clear"
require_contains "${REPO_ROOT}/src/inference/model/model_registry.cpp" \
    'replacement->generation = current->generation \+ 1' \
    "model replacement advances generation"
require_contains "${REPO_ROOT}/include/platform/rockchip/rknnPool.hpp" \
    'copyTensorAttributes' \
    "RKNN wrapper provides startup tensor attribute copies"
require_contains "${REPO_ROOT}/src/inference/runtime/inference_service.cpp" \
    'required_model_mask.*route_mask' \
    "startup model set is derived from active route masks"
require_contains "${REPO_ROOT}/src/inference/runtime/inference_service.cpp" \
    'must include both COCO/person and PPE models' \
    "each runtime policy requires both COCO/person and PPE"
require_contains "${REPO_ROOT}/src/inference/runtime/inference_service.cpp" \
    'outside current COCO/PPE scope' \
    "runtime policy rejects fixed Fire/Spare routing"
require_contains "${REPO_ROOT}/src/inference/runtime/inference_service.cpp" \
    'startup transaction rolled back' \
    "partial model startup is rolled back transactionally"
require_contains "${REPO_ROOT}/src/inference/runtime/inference_service.cpp" \
    'copyTensorDescriptors' \
    "RKNN tensor metadata is copied into registry descriptors"
require_absent "${REPO_ROOT}/src/inference/runtime/inference_service.cpp" \
    'any_loaded' \
    "startup no longer succeeds after only one model loads"
require_contains "${REPO_ROOT}/CMakeLists.txt" \
    'src/inference/model/model_registry.cpp' \
    "ModelRegistry implementation is linked into the application"

infer_impl_slice="${temporary_root}/inference-hot-path.cpp"
awk '
    /bool InferenceService::executeJob/ { in_function = 1 }
    in_function && /\/\/ shutdown:/ { exit }
    in_function { print }
' "${REPO_ROOT}/src/inference/runtime/inference_service.cpp" > "${infer_impl_slice}"
if search_q 'model_registry_|modelEntry|modelRegistrySnapshot' "${infer_impl_slice}"; then
    fail "ModelRegistry lookup is forbidden in executeJob hot path"
else
    pass "executeJob hot path does not query ModelRegistry"
fi
require_contains "${REPO_ROOT}/systemd/rk_video_ai.service" \
    '^Type=simple$' \
    "current video service remains Type=simple"

if awk '
    /option\(ENABLE_REMOTE_MANAGEMENT/ { in_option = 1; remaining = 4 }
    in_option && /^[[:space:]]*OFF\)/ { found = 1 }
    in_option && remaining-- <= 0 { in_option = 0 }
    END { exit found ? 0 : 1 }
' "${REPO_ROOT}/CMakeLists.txt"; then
    pass "remote management build option defaults to OFF"
else
    fail "remote management build option no longer defaults to OFF"
fi

printf 'SUMMARY: checks=%d passed=%d failed=%d task_ids=%s config=%s docs=%s\n' \
    "${checks}" "$((checks - failures))" "${failures}" "${task_count}" \
    "${CONFIG_PATH}" "${DOCS_DIR}"

if ((failures > 0)); then
    exit 1
fi
