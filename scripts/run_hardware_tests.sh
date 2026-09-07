#!/usr/bin/env bash
set -euo pipefail

DREX_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
readonly DREX_ROOT

build_directory="$DREX_ROOT/build/standard"

usage() {
    cat <<'EOF'
Usage: run_hardware_tests.sh [--build-dir PATH]

Runs CTest tests labelled `hardware`. A missing test, skipped prerequisite, or
test failure is an acceptance failure. Configure and build the selected tree
before invoking this script.
EOF
}

while (($# > 0)); do
    case "$1" in
    --build-dir)
        if (($# < 2)); then
            usage >&2
            exit 2
        fi
        build_directory="$2"
        shift 2
        ;;
    --build-dir=*)
        build_directory="${1#*=}"
        shift
        ;;
    -h | --help)
        usage
        exit 0
        ;;
    *)
        echo "ERROR: unknown option: $1" >&2
        usage >&2
        exit 2
        ;;
    esac
done

if [[ ! -d "$build_directory" ]]; then
    echo "ERROR: build directory does not exist: $build_directory" >&2
    exit 2
fi

set +e
output="$(ctest --test-dir "$build_directory" -L hardware --output-on-failure 2>&1)"
status=$?
set -e
printf '%s\n' "$output"

if ((status != 0)); then
    exit "$status"
fi
if [[ "$output" == *"No tests were found"* ||
    "$output" == *"The following tests did not run"* ||
    "$output" == *"***Skipped"* ]]; then
    echo "ERROR: hardware acceptance requires every hardware test to run" >&2
    exit 1
fi

echo "hardware acceptance: all labelled tests passed"
