#!/bin/bash
set -euo pipefail

task_name=${1:-task}
duration_sec=${2:-120}
window_sec=${3:-5}

TESTCASE_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
BUILD_DIR="${TESTCASE_ROOT}/build"
RESULT_DIR="${TESTCASE_ROOT}/results"

detect_xsched_root() {
    if [[ -n "${XSCHED_ROOT:-}" ]]; then
        printf '%s' "${XSCHED_ROOT}"
        return
    fi

    local drex_root
    drex_root=$(cd "${TESTCASE_ROOT}/../.." && pwd -P)
    printf '%s' "${drex_root}/xsched"
}

XSCHED_ROOT=$(detect_xsched_root)
XSCHED_LIB_DIR=${XSCHED_LIB_DIR:-${XSCHED_ROOT}/output/lib}
XSCHED_CUDA_LIB=${XSCHED_CUDA_LIB:-/usr/lib/x86_64-linux-gnu/libcuda.so.1}

prepend_path() {
    local path="$1"
    local current="${2:-}"
    if [[ -z "${path}" ]]; then
        printf '%s' "${current}"
    elif [[ -z "${current}" ]]; then
        printf '%s' "${path}"
    else
        printf '%s:%s' "${path}" "${current}"
    fi
}

configure_xsched_preload() {
    local lib_dir=""
    if [[ -n "${XSCHED_LIB_DIR}" && -f "${XSCHED_LIB_DIR}/libshimcuda.so" ]]; then
        lib_dir="${XSCHED_LIB_DIR}"
    elif [[ -f "${XSCHED_ROOT}/output/lib/libshimcuda.so" ]]; then
        lib_dir="${XSCHED_ROOT}/output/lib"
    fi

    if [[ -z "${lib_dir}" ]]; then
        echo "WARNING: xsched CUDA shim directory not found under ${XSCHED_ROOT}; running without shim." >&2
        return
    fi

    local library_path
    library_path="$(prepend_path "${lib_dir}" "${LD_LIBRARY_PATH:-}")"
    export LD_LIBRARY_PATH="${library_path}"
    export XSCHED_CUDA_LIB
    export XSCHED_AUTO_XQUEUE_LEVEL=${XSCHED_AUTO_XQUEUE_LEVEL:-1}
    export XSCHED_AUTO_XQUEUE_THRESHOLD=${XSCHED_AUTO_XQUEUE_THRESHOLD:-16}
    export XSCHED_AUTO_XQUEUE_BATCH_SIZE=${XSCHED_AUTO_XQUEUE_BATCH_SIZE:-8}
}

detect_gpu_perf() {
    local gpu_name=""
    if command -v nvidia-smi >/dev/null 2>&1; then
        gpu_name=$(nvidia-smi --query-gpu=name --format=csv,noheader 2>/dev/null | head -n 1 || true)
    fi

    case "${gpu_name}" in
        *A100*) printf '%s' "${GPU_TRANSPARENT_CUDA_PERF_A100:-15.0}" ;;
        *V100*) printf '%s' "${GPU_TRANSPARENT_CUDA_PERF_V100:-7.6}" ;;
        *) printf '%s' "" ;;
    esac
}

calibrate_xsched_utilization() {
    if [[ "${GPU_TRANSPARENT_CUDA_CALIBRATE_UTILIZATION:-1}" != "1" ]]; then
        return
    fi
    if [[ -z "${XSCHED_AUTO_XQUEUE_UTILIZATION:-}" ]]; then
        return
    fi

    local requested="${XSCHED_AUTO_XQUEUE_UTILIZATION}"
    local device_perf
    device_perf=$(detect_gpu_perf)
    if [[ -z "${device_perf}" ]]; then
        echo "[gpu_transparent_cuda] calibration skipped: unknown GPU model" >&2
        return
    fi

    local baseline_perf="${GPU_TRANSPARENT_CUDA_BASELINE_PERF:-${GPU_TRANSPARENT_CUDA_PERF_V100:-7.6}}"
    local calibrated
    calibrated=$(awk -v req="${requested}" -v base="${baseline_perf}" -v dev="${device_perf}" '
        BEGIN {
            if (req <= 0 || base <= 0 || dev <= 0) {
                print req;
                exit;
            }
            value = int(req * base / dev + 0.999999);
            if (value < 1) value = 1;
            if (value > 100) value = 100;
            print value;
        }')

    export XSCHED_AUTO_XQUEUE_UTILIZATION="${calibrated}"
    echo "[gpu_transparent_cuda] calibrated utilization: requested=${requested} internal=${calibrated} baseline_perf=${baseline_perf} device_perf=${device_perf}"
}

if [[ "${GPU_TRANSPARENT_CUDA_FORCE_REBUILD:-1}" == "1" ]]; then
    make -C "${TESTCASE_ROOT}" clean >/dev/null 2>&1 || true
fi

mkdir -p "${RESULT_DIR}"

if [[ "${GPU_TRANSPARENT_CUDA_FORCE_REBUILD:-1}" == "1" || ! -x "${BUILD_DIR}/transparent_cuda_loop" ]]; then
    make -C "${TESTCASE_ROOT}"
fi

if [[ "${GPU_TRANSPARENT_CUDA_ENABLE_XSCHED:-1}" == "1" ]]; then
    configure_xsched_preload
    calibrate_xsched_utilization
else
    unset XSCHED_SCHEDULER
    unset XSCHED_AUTO_XQUEUE
    unset XSCHED_AUTO_XQUEUE_UTILIZATION
    unset XSCHED_AUTO_XQUEUE_PRIORITY
    unset XSCHED_AUTO_XQUEUE_TIMESLICE
fi

exec "${BUILD_DIR}/transparent_cuda_loop" \
    "${RESULT_DIR}/transparent_cuda_${task_name}.csv" \
    "${duration_sec}" \
    "${window_sec}"
