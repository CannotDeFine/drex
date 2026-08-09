#!/bin/bash
set -euo pipefail

batch_size=${1:-1}
device_name=${2:-dynamic}
duration_sec=${3:-120}
window_sec=${4:-5}

TESTCASE_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
DEFAULT_MODEL_PREFIX="${TESTCASE_ROOT}/models/resnet152"
MODEL_PREFIX=${GPU_TOKEN_UP_MODEL_PREFIX:-${GPU_DYNAMIC_UP_MODEL_PREFIX:-"${DEFAULT_MODEL_PREFIX}"}}
RESULT_DIR="${TESTCASE_ROOT}/results"
BUILD_DIR="${TESTCASE_ROOT}/build"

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
        return
    fi
    if [[ -z "${current}" ]]; then
        printf '%s' "${path}"
        return
    fi
    printf '%s:%s' "${path}" "${current}"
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
    if [[ -z "${XSCHED_CUDA_LIB}" ]]; then
        if [[ -f /usr/lib/x86_64-linux-gnu/libcuda.so.1 ]]; then
            XSCHED_CUDA_LIB=/usr/lib/x86_64-linux-gnu/libcuda.so.1
        elif [[ -f /usr/lib64/libcuda.so.1 ]]; then
            XSCHED_CUDA_LIB=/usr/lib64/libcuda.so.1
        elif [[ -f /usr/lib/wsl/lib/libcuda.so.1 ]]; then
            XSCHED_CUDA_LIB=/usr/lib/wsl/lib/libcuda.so.1
        fi
    fi

    if [[ -n "${XSCHED_CUDA_LIB}" ]]; then
        export XSCHED_CUDA_LIB
    else
        echo "[gpu_dynamic_up] warning: XSCHED_CUDA_LIB is not set; shim may fail to forward CUDA calls" >&2
    fi
}

if [[ ! -f "${MODEL_PREFIX}.onnx" ]]; then
    echo "Missing model file: ${MODEL_PREFIX}.onnx" >&2
    echo "Set GPU_TOKEN_UP_MODEL_PREFIX or GPU_DYNAMIC_UP_MODEL_PREFIX" >&2
    exit 1
fi

mkdir -p "${RESULT_DIR}"
export GPU_TOKEN_UP_TOKEN_THROTTLE=${GPU_TOKEN_UP_TOKEN_THROTTLE:-1}
export GPU_TOKEN_UP_ENABLE_XSCHED=${GPU_TOKEN_UP_ENABLE_XSCHED:-0}

if [[ ! -x "${BUILD_DIR}/up_loop" ]]; then
    bash "${TESTCASE_ROOT}/scripts/build.sh"
fi

if [[ "${GPU_TOKEN_UP_REBUILD_ENGINE:-1}" == "1" ]]; then
    rm -f "${MODEL_PREFIX}.engine"
    env \
        -u XSCHED_SCHEDULER \
        -u XSCHED_AUTO_XQUEUE \
        -u XSCHED_AUTO_XQUEUE_UTILIZATION \
        -u XSCHED_AUTO_XQUEUE_PRIORITY \
        -u XSCHED_AUTO_XQUEUE_TIMESLICE \
        GPU_TOKEN_UP_TOKEN_THROTTLE=0 \
        GPU_TOKEN_UP_BUILD_ENGINE_ONLY=1 \
        "${BUILD_DIR}/up_loop" \
        "${MODEL_PREFIX}" \
        "${batch_size}" \
        "${RESULT_DIR}/engine_build_${device_name}.csv" \
        "1" \
        "1"
fi

if [[ "${GPU_TOKEN_UP_ENABLE_XSCHED}" == "1" ]]; then
    configure_xsched_preload
else
    unset XSCHED_SCHEDULER
    unset XSCHED_AUTO_XQUEUE
    unset XSCHED_AUTO_XQUEUE_UTILIZATION
    unset XSCHED_AUTO_XQUEUE_PRIORITY
    unset XSCHED_AUTO_XQUEUE_TIMESLICE
fi

exec "${BUILD_DIR}/up_loop" \
    "${MODEL_PREFIX}" \
    "${batch_size}" \
    "${RESULT_DIR}/up_loop_${device_name}.csv" \
    "${duration_sec}" \
    "${window_sec}"
