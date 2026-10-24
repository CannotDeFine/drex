#!/usr/bin/env bash
set -euo pipefail

DREX_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
readonly DREX_ROOT

cd "$DREX_ROOT"

if ! command -v clang-format >/dev/null 2>&1; then
    echo "ERROR: clang-format is required for CUDA source checks" >&2
    exit 1
fi

cuda_roots=()
if [[ -d experiments ]]; then
    cuda_roots+=(experiments)
fi
if ((${#cuda_roots[@]} == 0)); then
    echo "cuda: no CUDA source files"
    exit 0
fi

cuda_build_dir="$(mktemp -d /tmp/drex-cuda-check.XXXXXX)"
trap 'rm -rf -- "$cuda_build_dir"' EXIT
# Keep scan errors in the main shell: process substitution would hide a failed
# find/sort command and could report success without checking every source.
find "${cuda_roots[@]}" -type f \
    \( -name '*.cu' -o -name '*.cuh' \) \
    -not -path '*/build/*' -not -path '*/output/*' -not -path '*/results/*' \
    -print0 >"$cuda_build_dir/sources"
sort -z "$cuda_build_dir/sources" -o "$cuda_build_dir/sources"
mapfile -d '' cuda_files <"$cuda_build_dir/sources"

if ((${#cuda_files[@]} == 0)); then
    echo "cuda: no CUDA source files"
    exit 0
fi

clang-format --dry-run --Werror "${cuda_files[@]}"

cuda_sources=()
for source in "${cuda_files[@]}"; do
    if [[ "$source" == *.cu ]]; then
        cuda_sources+=("$source")
    fi
done

if ! command -v nvcc >/dev/null 2>&1; then
    echo "SKIP: CUDA compilation (${#cuda_sources[@]} translation unit(s); nvcc is not installed)"
    exit 0
fi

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
