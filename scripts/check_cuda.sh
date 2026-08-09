#!/usr/bin/env bash
set -euo pipefail

DREX_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
readonly DREX_ROOT

cd "$DREX_ROOT"

if ! command -v clang-format >/dev/null 2>&1; then
    echo "ERROR: clang-format is required for CUDA source checks" >&2
    exit 1
fi

mapfile -d '' cuda_files < <(find application -type f \
    \( -name '*.cu' -o -name '*.cuh' \) \
    -not -path '*/build/*' -not -path '*/output/*' -print0 | sort -z)

if ((${#cuda_files[@]} == 0)); then
    echo "cuda: no CUDA source files"
    exit 0
fi

clang-format --dry-run --Werror "${cuda_files[@]}"

mapfile -d '' cuda_sources < <(find application -type f -name '*.cu' \
    -not -path '*/build/*' -not -path '*/output/*' -print0 | sort -z)

if ! command -v nvcc >/dev/null 2>&1; then
    echo "SKIP: CUDA compilation (${#cuda_sources[@]} translation unit(s); nvcc is not installed)"
    exit 0
fi

cuda_build_dir="$(mktemp -d /tmp/drex-cuda-check.XXXXXX)"
trap 'rm -rf "$cuda_build_dir"' EXIT

index=0
for source in "${cuda_sources[@]}"; do
    object="$cuda_build_dir/$index.o"
    nvcc \
        -std=c++14 \
        -Xcompiler=-Wall,-Wextra,-Werror \
        -c "$source" \
        -o "$object"
    index=$((index + 1))
done

echo "cuda: ${#cuda_files[@]} file(s) passed formatting; ${#cuda_sources[@]} translation unit(s) compiled"
