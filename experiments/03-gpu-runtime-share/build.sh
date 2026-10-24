#!/usr/bin/env bash
set -euo pipefail

experiment_directory="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [[ "${1:-}" == --help || "${1:-}" == -h ]]; then
    echo "Usage: bash experiments/03-gpu-runtime-share/build.sh [CMake configure arguments]"
    echo "V100 example: -DCMAKE_CUDA_ARCHITECTURES=70"
    exit 0
fi

cmake -S "$experiment_directory" -B "$experiment_directory/build" \
    -DCMAKE_BUILD_TYPE=Release "$@"
cmake --build "$experiment_directory/build" --parallel "${DREX_JOBS:-4}"
