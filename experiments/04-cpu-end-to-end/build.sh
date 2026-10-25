#!/usr/bin/env bash
set -euo pipefail
experiment_directory="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cmake -S "$experiment_directory" -B "$experiment_directory/build" \
    -DCMAKE_BUILD_TYPE=Release "$@"
cmake --build "$experiment_directory/build" --parallel "${DREX_JOBS:-4}"
