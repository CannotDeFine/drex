#!/usr/bin/env bash
set -euo pipefail

DREX_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
readonly DREX_ROOT

check_only=0
all_files=0

usage() {
    echo "Usage: $0 [--check] [--all]"
}

for arg in "$@"; do
    case "$arg" in
    --check)
        check_only=1
        ;;
    --all)
        all_files=1
        ;;
    -h | --help)
        usage
        exit 0
        ;;
    *)
        usage >&2
        exit 2
        ;;
    esac
done

if ! command -v clang-format >/dev/null 2>&1; then
    echo "ERROR: clang-format is required." >&2
    exit 1
fi

is_managed_source() {
    local path="$1"
    case "$path" in
    controller/* | agent/* | common/* | compute/* | python/* | application/* | adapters/* | tests/* | experiments/*)
        case "$path" in
        *.c | *.cc | *.cpp | *.h | *.hpp | *.cu | *.cuh)
            return 0
            ;;
        esac
        ;;
    esac
    return 1
}

declare -a files=()

append_file() {
    local path="$1"
    if is_managed_source "$path" && [[ -f "$DREX_ROOT/$path" ]]; then
        files+=("$path")
    fi
}

cd "$DREX_ROOT"
if ((all_files)); then
    # Experiment sources are managed independently from generated builds and
    # results. CUDA compilation is checked separately by check_cuda.sh.
    source_roots=(controller agent common compute python application adapters tests experiments)
    existing_roots=()
    for root in "${source_roots[@]}"; do
        if [[ -d "$root" ]]; then
            existing_roots+=("$root")
        fi
    done
    while IFS= read -r -d '' path; do
        append_file "${path#./}"
    done < <(find "${existing_roots[@]}" \
        -type f \( -name '*.c' -o -name '*.cc' -o -name '*.cpp' -o -name '*.h' -o -name '*.hpp' -o -name '*.cu' -o -name '*.cuh' \) \
        -not -path '*/build/*' -not -path '*/output/*' -not -path '*/results/*' -print0 2>/dev/null)
else
    if [[ -n "${DREX_FORMAT_BASE:-}" ]]; then
        if ! git cat-file -e "${DREX_FORMAT_BASE}^{commit}" 2>/dev/null; then
            echo "ERROR: DREX_FORMAT_BASE is not a commit: $DREX_FORMAT_BASE" >&2
            exit 1
        fi
        while IFS= read -r -d '' path; do
            append_file "$path"
        done < <(git diff --name-only --diff-filter=ACMR -z "${DREX_FORMAT_BASE}...HEAD")
    fi
    while IFS= read -r -d '' path; do
        append_file "$path"
    done < <(git diff --name-only --diff-filter=ACMR -z HEAD)
    while IFS= read -r -d '' path; do
        append_file "$path"
    done < <(git ls-files --others --exclude-standard -z)
fi

if ((${#files[@]} == 0)); then
    echo "format: no changed first-party source files"
    exit 0
fi

mapfile -t files < <(printf '%s\n' "${files[@]}" | sort -u)

if ((check_only)); then
    clang-format --dry-run --Werror "${files[@]}"
    echo "format: ${#files[@]} file(s) passed"
else
    clang-format -i "${files[@]}"
    echo "format: updated ${#files[@]} file(s)"
fi
