#!/usr/bin/env bash

set -Eeuo pipefail
umask 077
export LC_ALL=C

readonly TASK_ID="P0-008"
readonly SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
readonly REPO_ROOT="$(cd -- "${SCRIPT_DIR}/.." && pwd -P)"
readonly BUILD_DIR="${REPO_ROOT}/build-aarch64"
readonly EVIDENCE_PARENT="${BUILD_DIR}/evidence"
readonly EVIDENCE_DIR="${EVIDENCE_PARENT}/${TASK_ID}"
readonly TOOLCHAIN_FILE="${REPO_ROOT}/cmake/toolchains/rk3568-debian11.cmake"
readonly SDK_ROOT="${RK3568_SDK_ROOT:-/home/saturday/rk3568_linux_sdk}"
readonly SYSROOT="${SDK_ROOT}/debian/binary"
readonly TOOLCHAIN_ROOT="${SDK_ROOT}/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu"
readonly CXX_COMPILER="${TOOLCHAIN_ROOT}/bin/aarch64-none-linux-gnu-g++"
readonly BINARY="${BUILD_DIR}/rk3568_inspection_terminal"
readonly CONFIG_FILE="${REPO_ROOT}/config/sensors.ini"

readonly CONFIGURE_LOG="${EVIDENCE_DIR}/configure.log"
readonly BUILD_LOG="${EVIDENCE_DIR}/build.log"
readonly CTEST_LOG="${EVIDENCE_DIR}/ctest.log"
readonly INSPECTION_LOG="${EVIDENCE_DIR}/artifact-inspection.log"
readonly TOOLCHAIN_LOG="${EVIDENCE_DIR}/toolchain.log"
readonly STATUS_FILE="${EVIDENCE_DIR}/command-status.tsv"
readonly MANIFEST="${EVIDENCE_DIR}/manifest.txt"

evidence_created=0
capture_finished=0

die() {
    printf 'ERROR: %s\n' "$*" >&2
    exit 1
}

on_exit() {
    local status=$?
    if (( evidence_created == 1 && capture_finished == 0 )); then
        printf 'task_id=%s\nexit_status=%s\nstate=INCOMPLETE\n' \
            "${TASK_ID}" "${status}" >"${EVIDENCE_DIR}/capture-failure.txt"
    fi
}
trap on_exit EXIT

relative_path() {
    local path=$1
    if [[ "${path}" == "${REPO_ROOT}/"* ]]; then
        printf '%s' "${path#"${REPO_ROOT}/"}"
    else
        printf '%s' "${path}"
    fi
}

shell_join() {
    local arg
    local separator=""
    for arg in "$@"; do
        printf '%s%q' "${separator}" "${arg}"
        separator=" "
    done
}

require_file() {
    local path=$1
    [[ -f "${path}" ]] || die "required file is missing: ${path}"
}

require_command() {
    local command_name=$1
    command -v "${command_name}" >/dev/null 2>&1 ||
        die "required command is unavailable: ${command_name}"
}

sha256_file() {
    local output
    output="$(sha256sum -- "$1")"
    printf '%s' "${output%% *}"
}

sha256_stdin() {
    sha256sum | awk '{print $1}'
}

ini_value() {
    local section=$1
    local key=$2
    local file=$3
    awk -F= -v wanted_section="${section}" -v wanted_key="${key}" '
        /^[[:space:]]*\[/ {
            current = $0
            gsub(/^[[:space:]]*\[|\][[:space:]]*$/, "", current)
            active = (current == wanted_section)
            next
        }
        active {
            candidate = $1
            gsub(/^[[:space:]]+|[[:space:]]+$/, "", candidate)
            if (candidate == wanted_key) {
                value = substr($0, index($0, "=") + 1)
                sub(/[[:space:]]*[#;].*$/, "", value)
                gsub(/^[[:space:]]+|[[:space:]]+$/, "", value)
                print value
                exit
            }
        }
    ' "${file}"
}

resolve_repo_config_path() {
    local configured_path=$1
    local resolved
    [[ -n "${configured_path}" ]] || die "configured artifact path is empty"
    resolved="$(realpath -m -- "$(dirname -- "${CONFIG_FILE}")/${configured_path}")"
    [[ "${resolved}" == "${REPO_ROOT}/"* ]] ||
        die "configured artifact escapes the repository: ${configured_path}"
    printf '%s' "${resolved}"
}

capture_untracked_manifest() {
    local output_file=$1
    local relative
    local digest
    local kind
    local target

    : >"${output_file}"
    while IFS= read -r -d '' relative; do
        if [[ -L "${REPO_ROOT}/${relative}" ]]; then
            kind="symlink"
            target="$(readlink -- "${REPO_ROOT}/${relative}")"
            digest="$(printf '%s' "${target}" | sha256_stdin)"
        elif [[ -f "${REPO_ROOT}/${relative}" ]]; then
            kind="file"
            digest="$(sha256_file "${REPO_ROOT}/${relative}")"
        else
            die "untracked path is not a regular file or symlink: ${relative}"
        fi
        printf '%s\t%s\t%q\n' "${digest}" "${kind}" "${relative}" >>"${output_file}"
    done < <(git -C "${REPO_ROOT}" ls-files --others --exclude-standard -z |
        sort -z)
}

capture_source_state() {
    local prefix=$1
    local head
    local tracked_diff_sha
    local untracked_manifest_sha
    local components_file="${prefix}.components"
    local untracked_file="${prefix}.untracked-files.sha256"

    head="$(git -C "${REPO_ROOT}" rev-parse HEAD)"
    tracked_diff_sha="$(
        git -C "${REPO_ROOT}" diff --binary HEAD -- . |
            sha256_stdin
    )"
    capture_untracked_manifest "${untracked_file}"
    untracked_manifest_sha="$(sha256_file "${untracked_file}")"

    {
        printf 'format=p0-008-source-fingerprint-v1\n'
        printf 'head=%s\n' "${head}"
        printf 'tracked_diff_sha256=%s\n' "${tracked_diff_sha}"
        printf 'untracked_manifest_sha256=%s\n' "${untracked_manifest_sha}"
    } >"${components_file}"

    sha256_file "${components_file}" >"${prefix}.sha256"
}

run_logged() {
    local step=$1
    local log_file=$2
    shift 2
    local status

    {
        printf 'task_id=%s\n' "${TASK_ID}"
        printf 'step=%s\n' "${step}"
        printf 'command='
        shell_join "$@"
        printf '\n'
    } >"${log_file}"

    set +e
    "$@" >>"${log_file}" 2>&1
    status=$?
    set -e

    printf 'exit_status=%s\n' "${status}" >>"${log_file}"
    printf '%s\t%s\t%s\n' \
        "${step}" "${status}" "$(relative_path "${log_file}")" >>"${STATUS_FILE}"
    return "${status}"
}

record_skipped() {
    local step=$1
    local log_file=$2
    local reason=$3
    {
        printf 'task_id=%s\n' "${TASK_ID}"
        printf 'step=%s\n' "${step}"
        printf 'state=SKIPPED\n'
        printf 'reason=%s\n' "${reason}"
        printf 'exit_status=125\n'
    } >"${log_file}"
    printf '%s\t125\t%s\n' \
        "${step}" "$(relative_path "${log_file}")" >>"${STATUS_FILE}"
}

cache_value() {
    local key=$1
    sed -n "s/^${key}:[^=]*=//p" "${BUILD_DIR}/CMakeCache.txt" | tail -n 1
}

append_fingerprint() {
    local output_file=$1
    local prefix=$2
    local path=$3
    local resolved
    local description
    local build_id
    local soname

    if [[ ! -e "${path}" ]]; then
        printf '%s.status=MISSING\n' "${prefix}" >>"${output_file}"
        return 1
    fi

    resolved="$(realpath -- "${path}")"
    description="$(file -Lb -- "${resolved}")"
    build_id="$(
        readelf -n -- "${resolved}" 2>/dev/null |
            awk '/Build ID:/ {print $3; exit}'
    )"
    soname="$(
        readelf -d -- "${resolved}" 2>/dev/null |
            sed -n 's/^.*(SONAME).*\\[\\(.*\\)\\].*$/\\1/p' |
            head -n 1
    )"

    printf '%s.status=PRESENT\n' "${prefix}" >>"${output_file}"
    printf '%s.path=%q\n' "${prefix}" "$(relative_path "${path}")" >>"${output_file}"
    printf '%s.realpath=%q\n' "${prefix}" "$(relative_path "${resolved}")" >>"${output_file}"
    printf '%s.sha256=%s\n' "${prefix}" "$(sha256_file "${resolved}")" >>"${output_file}"
    printf '%s.size_bytes=%s\n' "${prefix}" "$(stat -c '%s' -- "${resolved}")" >>"${output_file}"
    printf '%s.file=%q\n' "${prefix}" "${description}" >>"${output_file}"
    printf '%s.elf_build_id=%s\n' "${prefix}" "${build_id:-NOT_AVAILABLE}" >>"${output_file}"
    printf '%s.elf_soname=%q\n' "${prefix}" "${soname:-NOT_AVAILABLE}" >>"${output_file}"
}

inspect_binary() {
    local binary=$1
    file -L -- "${binary}"
    sha256sum -- "${binary}"
    readelf -h -- "${binary}"
    readelf -d -- "${binary}"
    readelf -n -- "${binary}"
}

for command_name in \
    awk cmake cmp cp ctest date file git grep head nproc readelf readlink \
    realpath sed sha256sum sort stat tail
do
    require_command "${command_name}"
done

require_file "${TOOLCHAIN_FILE}"
require_file "${CXX_COMPILER}"
require_file "${CONFIG_FILE}"
[[ -d "${SDK_ROOT}" ]] || die "RK3568 SDK root is missing: ${SDK_ROOT}"
[[ -d "${SYSROOT}" ]] || die "RK3568 target sysroot is missing: ${SYSROOT}"
[[ ! -L "${BUILD_DIR}" ]] || die "build directory must not be a symlink: ${BUILD_DIR}"
git -C "${REPO_ROOT}" rev-parse --is-inside-work-tree >/dev/null 2>&1 ||
    die "repository root is not a Git work tree: ${REPO_ROOT}"

readonly COCO_MODEL="$(
    resolve_repo_config_path "$(ini_value visible_inference model_coco "${CONFIG_FILE}")"
)"
readonly PPE_MODEL="$(
    resolve_repo_config_path "$(ini_value visible_inference model_ppe "${CONFIG_FILE}")"
)"
readonly COCO_LABELS="$(
    resolve_repo_config_path "$(ini_value visible_inference label_coco "${CONFIG_FILE}")"
)"
readonly PPE_LABELS="$(
    resolve_repo_config_path "$(ini_value visible_inference label_ppe "${CONFIG_FILE}")"
)"

for required_artifact in \
    "${COCO_MODEL}" "${PPE_MODEL}" "${COCO_LABELS}" "${PPE_LABELS}" \
    "${REPO_ROOT}/lib/rknn/lib/librknnrt.so" \
    "${REPO_ROOT}/lib/mpp/lib/librockchip_mpp.so" \
    "${REPO_ROOT}/lib/rga/lib/librga.so"
do
    require_file "${required_artifact}"
done

mkdir -p -- "${EVIDENCE_PARENT}"
if ! mkdir -- "${EVIDENCE_DIR}"; then
    die "evidence directory already exists; refusing to overwrite: ${EVIDENCE_DIR}"
fi
evidence_created=1

printf 'step\texit_status\tlog_path\n' >"${STATUS_FILE}"
git -C "${REPO_ROOT}" status --porcelain=v2 --branch \
    >"${EVIDENCE_DIR}/git-status-porcelain-v2.txt"

capture_source_state "${EVIDENCE_DIR}/source-before"
readonly SOURCE_DATE_EPOCH="$(
    git -C "${REPO_ROOT}" show -s --format=%ct HEAD
)"
readonly JOBS="${BASELINE_BUILD_JOBS:-$(nproc)}"
[[ "${JOBS}" =~ ^[1-9][0-9]*$ ]] ||
    die "BASELINE_BUILD_JOBS must be a positive integer"

configure_status=0
build_status=125
ctest_status=125
inspection_status=125

configure_command=(
    env "SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH}"
    cmake
    -S "${REPO_ROOT}"
    -B "${BUILD_DIR}"
    "-DCMAKE_TOOLCHAIN_FILE=${TOOLCHAIN_FILE}"
    "-DRK3568_SDK_ROOT=${SDK_ROOT}"
    -DCMAKE_BUILD_TYPE=Release
    -DENABLE_SQLITE=ON
    -DENABLE_MQTT=ON
    -DENABLE_REMOTE_MANAGEMENT=OFF
)
if run_logged configure "${CONFIGURE_LOG}" "${configure_command[@]}"; then
    configure_status=0
else
    configure_status=$?
fi

if (( configure_status == 0 )); then
    build_command=(
        env "SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH}"
        cmake --build "${BUILD_DIR}" --parallel "${JOBS}"
    )
    if run_logged build "${BUILD_LOG}" "${build_command[@]}"; then
        build_status=0
    else
        build_status=$?
    fi
else
    record_skipped build "${BUILD_LOG}" "configure failed"
fi

if (( build_status == 0 )); then
    ctest_command=(ctest --test-dir "${BUILD_DIR}" --output-on-failure)
    if run_logged ctest "${CTEST_LOG}" "${ctest_command[@]}"; then
        ctest_status=0
    else
        ctest_status=$?
    fi

    if run_logged artifact_inspection "${INSPECTION_LOG}" \
        inspect_binary "${BINARY}"; then
        inspection_status=0
    else
        inspection_status=$?
    fi
else
    record_skipped ctest "${CTEST_LOG}" "build failed or was skipped"
    record_skipped artifact_inspection "${INSPECTION_LOG}" \
        "build failed or was skipped"
fi

cache_status=0
if (( configure_status == 0 )); then
    declare -A required_cache=(
        [CMAKE_BUILD_TYPE]="Release"
        [CMAKE_TOOLCHAIN_FILE]="${TOOLCHAIN_FILE}"
        [ENABLE_SQLITE]="ON"
        [ENABLE_MQTT]="ON"
        [ENABLE_REMOTE_MANAGEMENT]="OFF"
        [RK3568_SDK_ROOT]="${SDK_ROOT}"
    )
    for cache_key in "${!required_cache[@]}"; do
        actual_value="$(cache_value "${cache_key}")"
        if [[ "${actual_value}" != "${required_cache[${cache_key}]}" ]]; then
            printf 'cache mismatch: %s expected=%q actual=%q\n' \
                "${cache_key}" "${required_cache[${cache_key}]}" "${actual_value}" \
                >>"${CONFIGURE_LOG}"
            cache_status=1
        fi
    done
else
    cache_status=125
fi
printf 'cmake_cache_validation\t%s\t%s\n' \
    "${cache_status}" "$(relative_path "${CONFIGURE_LOG}")" >>"${STATUS_FILE}"

architecture_status=0
if (( inspection_status == 0 )); then
    if ! file -Lb -- "${BINARY}" | grep -q 'ARM aarch64'; then
        printf 'binary architecture check failed: file did not report ARM aarch64\n' \
            >>"${INSPECTION_LOG}"
        architecture_status=1
    fi
    if ! readelf -h -- "${BINARY}" |
        awk -F: '/Machine:/ {gsub(/^[[:space:]]+/, "", $2); exit !($2 == "AArch64")}'
    then
        printf 'binary architecture check failed: readelf Machine is not AArch64\n' \
            >>"${INSPECTION_LOG}"
        architecture_status=1
    fi
else
    architecture_status=125
fi
printf 'aarch64_validation\t%s\t%s\n' \
    "${architecture_status}" "$(relative_path "${INSPECTION_LOG}")" >>"${STATUS_FILE}"

{
    printf 'cmake.path=%q\n' "$(command -v cmake)"
    printf 'cmake.version=%q\n' "$(cmake --version | head -n 1)"
    printf 'compiler.path=%q\n' "${CXX_COMPILER}"
    printf 'compiler.realpath=%q\n' "$(realpath -- "${CXX_COMPILER}")"
    printf 'compiler.sha256=%s\n' "$(sha256_file "$(realpath -- "${CXX_COMPILER}")")"
    printf 'compiler.dumpmachine=%q\n' "$("${CXX_COMPILER}" -dumpmachine)"
    printf 'compiler.dumpfullversion=%q\n' "$("${CXX_COMPILER}" -dumpfullversion)"
    printf '%s\n' 'compiler.version.begin'
    "${CXX_COMPILER}" --version
    printf '%s\n' 'compiler.version.end'
} >"${TOOLCHAIN_LOG}"

capture_source_state "${EVIDENCE_DIR}/source-after"
source_stability_status=0
if ! cmp -s \
    "${EVIDENCE_DIR}/source-before.components" \
    "${EVIDENCE_DIR}/source-after.components"
then
    source_stability_status=1
fi
printf 'source_stability\t%s\t%s\n' \
    "${source_stability_status}" \
    "$(relative_path "${EVIDENCE_DIR}/source-after.components")" >>"${STATUS_FILE}"

cp -- "${EVIDENCE_DIR}/source-after.untracked-files.sha256" \
    "${EVIDENCE_DIR}/untracked-files.sha256"
cp -- "${EVIDENCE_DIR}/source-after.components" \
    "${EVIDENCE_DIR}/source-fingerprint.components"
cp -- "${EVIDENCE_DIR}/source-after.sha256" \
    "${EVIDENCE_DIR}/source-fingerprint.sha256"

rootfs_pretty_name="NOT_AVAILABLE"
rootfs_version_id="NOT_AVAILABLE"
if [[ -f "${SYSROOT}/etc/os-release" ]]; then
    rootfs_pretty_name="$(
        sed -n 's/^PRETTY_NAME=//p' "${SYSROOT}/etc/os-release" |
            head -n 1 |
            sed 's/^"//; s/"$//'
    )"
    rootfs_version_id="$(
        sed -n 's/^VERSION_ID=//p' "${SYSROOT}/etc/os-release" |
            head -n 1 |
            sed 's/^"//; s/"$//'
    )"
fi

sdk_git_head="NOT_A_GIT_WORK_TREE"
if git -C "${SDK_ROOT}" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    sdk_git_head="$(git -C "${SDK_ROOT}" rev-parse HEAD)"
fi

overall_status=0
for status in \
    "${configure_status}" "${build_status}" "${ctest_status}" \
    "${inspection_status}" "${cache_status}" "${architecture_status}" \
    "${source_stability_status}"
do
    if (( status != 0 )); then
        overall_status=1
    fi
done

{
    printf 'manifest_format=p0-008-baseline-manifest-v1\n'
    printf 'task_id=%s\n' "${TASK_ID}"
    printf 'capture_time_utc=%s\n' "$(date -u +'%Y-%m-%dT%H:%M:%SZ')"
    printf 'capture_status=%s\n' "$(
        if (( overall_status == 0 )); then
            printf 'PASS'
        else
            printf 'FAIL'
        fi
    )"
    printf 'evidence_level_cap=L2\n'
    printf 'repo_root=%q\n' "${REPO_ROOT}"
    printf 'git_head=%s\n' "$(cat "${EVIDENCE_DIR}/source-after.components" |
        sed -n 's/^head=//p')"
    printf 'tracked_diff_sha256=%s\n' "$(
        sed -n 's/^tracked_diff_sha256=//p' \
            "${EVIDENCE_DIR}/source-after.components"
    )"
    printf 'untracked_manifest_sha256=%s\n' "$(
        sed -n 's/^untracked_manifest_sha256=//p' \
            "${EVIDENCE_DIR}/source-after.components"
    )"
    printf 'combined_source_fingerprint_sha256=%s\n' "$(
        cat "${EVIDENCE_DIR}/source-after.sha256"
    )"
    printf 'source_unchanged_during_capture=%s\n' "$(
        if (( source_stability_status == 0 )); then
            printf 'true'
        else
            printf 'false'
        fi
    )"
    printf 'source_date_epoch=%s\n' "${SOURCE_DATE_EPOCH}"
    printf 'build_jobs=%s\n' "${JOBS}"
    printf 'configure_command=%q\n' "$(shell_join "${configure_command[@]}")"
    if declare -p build_command >/dev/null 2>&1; then
        printf 'build_command=%q\n' "$(shell_join "${build_command[@]}")"
    else
        printf 'build_command=SKIPPED\n'
    fi
    if declare -p ctest_command >/dev/null 2>&1; then
        printf 'ctest_command=%q\n' "$(shell_join "${ctest_command[@]}")"
    else
        printf 'ctest_command=SKIPPED\n'
    fi
    printf 'configure_exit_status=%s\n' "${configure_status}"
    printf 'build_exit_status=%s\n' "${build_status}"
    printf 'ctest_exit_status=%s\n' "${ctest_status}"
    printf 'artifact_inspection_exit_status=%s\n' "${inspection_status}"
    printf 'cmake_cache_validation_exit_status=%s\n' "${cache_status}"
    printf 'aarch64_validation_exit_status=%s\n' "${architecture_status}"
    printf 'configure_log=%q\n' "$(relative_path "${CONFIGURE_LOG}")"
    printf 'build_log=%q\n' "$(relative_path "${BUILD_LOG}")"
    printf 'ctest_log=%q\n' "$(relative_path "${CTEST_LOG}")"
    printf 'artifact_inspection_log=%q\n' "$(relative_path "${INSPECTION_LOG}")"
    printf 'command_status_file=%q\n' "$(relative_path "${STATUS_FILE}")"
    printf 'toolchain_file=%q\n' "$(relative_path "${TOOLCHAIN_FILE}")"
    printf 'sdk_root=%q\n' "${SDK_ROOT}"
    printf 'sdk_git_head=%s\n' "${sdk_git_head}"
    printf 'target_sysroot=%q\n' "${SYSROOT}"
    printf 'target_rootfs_pretty_name=%q\n' "${rootfs_pretty_name}"
    printf 'target_rootfs_version_id=%q\n' "${rootfs_version_id}"
    if [[ -f "${SYSROOT}/etc/os-release" ]]; then
        printf 'target_rootfs_os_release_sha256=%s\n' \
            "$(sha256_file "${SYSROOT}/etc/os-release")"
    else
        printf 'target_rootfs_os_release_sha256=NOT_AVAILABLE\n'
    fi
    printf 'cmake_path=%q\n' "$(command -v cmake)"
    printf 'cmake_version=%q\n' "$(cmake --version | head -n 1)"
    printf 'cxx_compiler=%q\n' "${CXX_COMPILER}"
    printf 'cxx_compiler_sha256=%s\n' \
        "$(sha256_file "$(realpath -- "${CXX_COMPILER}")")"
    printf 'cxx_compiler_target=%q\n' "$("${CXX_COMPILER}" -dumpmachine)"
    printf 'cxx_compiler_version=%q\n' "$("${CXX_COMPILER}" -dumpfullversion)"
    if (( configure_status == 0 )); then
        printf 'cmake_cache.CMAKE_BUILD_TYPE=%q\n' \
            "$(cache_value CMAKE_BUILD_TYPE)"
        printf 'cmake_cache.CMAKE_TOOLCHAIN_FILE=%q\n' \
            "$(cache_value CMAKE_TOOLCHAIN_FILE)"
        printf 'cmake_cache.RK3568_SDK_ROOT=%q\n' \
            "$(cache_value RK3568_SDK_ROOT)"
        printf 'cmake_cache.ENABLE_SQLITE=%q\n' \
            "$(cache_value ENABLE_SQLITE)"
        printf 'cmake_cache.ENABLE_MQTT=%q\n' \
            "$(cache_value ENABLE_MQTT)"
        printf 'cmake_cache.ENABLE_REMOTE_MANAGEMENT=%q\n' \
            "$(cache_value ENABLE_REMOTE_MANAGEMENT)"
    fi
    printf 'board_runtime_version=NOT_VERIFIED_P0-010\n'
    printf 'board_rknpu_driver_version=NOT_VERIFIED_P0-010\n'
    printf 'board_kernel_version=NOT_VERIFIED_P0-010\n'
    printf 'board_rootfs_version=NOT_VERIFIED_P0-010\n'
    printf 'board_verification_note=%q\n' \
        "P0-008 is host-side L2 evidence only; P0-010 must verify the actual board runtime, driver, kernel, and rootfs before deployment."
} >"${MANIFEST}"

artifact_status=0
append_fingerprint "${MANIFEST}" binary "${BINARY}" || artifact_status=1
append_fingerprint "${MANIFEST}" config_sensors_ini "${CONFIG_FILE}" || artifact_status=1
append_fingerprint "${MANIFEST}" model_coco "${COCO_MODEL}" || artifact_status=1
append_fingerprint "${MANIFEST}" model_ppe "${PPE_MODEL}" || artifact_status=1
append_fingerprint "${MANIFEST}" labels_coco "${COCO_LABELS}" || artifact_status=1
append_fingerprint "${MANIFEST}" labels_ppe "${PPE_LABELS}" || artifact_status=1
append_fingerprint "${MANIFEST}" runtime_librknnrt \
    "${REPO_ROOT}/lib/rknn/lib/librknnrt.so" || artifact_status=1
append_fingerprint "${MANIFEST}" runtime_mpp \
    "${REPO_ROOT}/lib/mpp/lib/librockchip_mpp.so" || artifact_status=1
append_fingerprint "${MANIFEST}" runtime_rga \
    "${REPO_ROOT}/lib/rga/lib/librga.so" || artifact_status=1

runtime_inventory="${EVIDENCE_DIR}/runtime-artifacts.txt"
: >"${runtime_inventory}"
runtime_paths=(
    "${REPO_ROOT}/lib/ffmpeg-debian11/lib/libavcodec.so"
    "${REPO_ROOT}/lib/ffmpeg-debian11/lib/libavformat.so"
    "${REPO_ROOT}/lib/ffmpeg-debian11/lib/libavutil.so"
    "${REPO_ROOT}/lib/ffmpeg-debian11/lib/libswscale.so"
    "${REPO_ROOT}/lib/ffmpeg-debian11/lib/libswresample.so"
    "${REPO_ROOT}/lib/opencv-debian11/lib/aarch64-linux-gnu/libopencv_core.so"
    "${REPO_ROOT}/lib/opencv-debian11/lib/aarch64-linux-gnu/libopencv_imgproc.so"
    "${REPO_ROOT}/lib/rknn/lib/librknnrt.so"
    "${REPO_ROOT}/lib/mpp/lib/librockchip_mpp.so"
    "${REPO_ROOT}/lib/rga/lib/librga.so"
    "${REPO_ROOT}/lib/debian11-extra/usr/lib/aarch64-linux-gnu/libmosquitto.so.1"
    "${SYSROOT}/usr/lib/aarch64-linux-gnu/libsqlite3.so.0"
)
runtime_index=0
for runtime_path in "${runtime_paths[@]}"; do
    append_fingerprint "${runtime_inventory}" \
        "runtime_${runtime_index}" "${runtime_path}" || artifact_status=1
    runtime_index=$((runtime_index + 1))
done
printf 'runtime_artifact_inventory=%q\n' \
    "$(relative_path "${runtime_inventory}")" >>"${MANIFEST}"
printf 'runtime_artifact_inventory_sha256=%s\n' \
    "$(sha256_file "${runtime_inventory}")" >>"${MANIFEST}"

printf 'artifact_manifest_validation\t%s\t%s\n' \
    "${artifact_status}" "$(relative_path "${MANIFEST}")" >>"${STATUS_FILE}"
if (( artifact_status != 0 )); then
    overall_status=1
    sed -i 's/^capture_status=.*/capture_status=FAIL/' "${MANIFEST}"
fi

sha256sum -- "${MANIFEST}" |
    sed "s#${EVIDENCE_DIR}/##" >"${EVIDENCE_DIR}/manifest.sha256"
sha256sum -- \
    "${CONFIGURE_LOG}" "${BUILD_LOG}" "${CTEST_LOG}" \
    "${INSPECTION_LOG}" "${TOOLCHAIN_LOG}" "${STATUS_FILE}" |
    sed "s#${EVIDENCE_DIR}/##" >"${EVIDENCE_DIR}/evidence-logs.sha256"

{
    printf 'task_id=%s\n' "${TASK_ID}"
    printf 'exit_status=%s\n' "${overall_status}"
    printf 'state=%s\n' "$(
        if (( overall_status == 0 )); then
            printf 'CAPTURED'
        else
            printf 'FAILED'
        fi
    )"
} >"${EVIDENCE_DIR}/capture-result.txt"

capture_finished=1
printf 'P0-008 evidence: %s\n' "${EVIDENCE_DIR}"
printf 'manifest: %s\n' "${MANIFEST}"
printf 'combined source fingerprint: %s\n' "$(
    cat "${EVIDENCE_DIR}/source-fingerprint.sha256"
)"
printf 'capture exit status: %s\n' "${overall_status}"
exit "${overall_status}"
