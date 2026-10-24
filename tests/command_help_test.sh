#!/usr/bin/env bash
set -euo pipefail

if (($# < 2 || $# % 2 != 0)); then
    echo "Usage: $0 <binary> <marker> [<binary> <marker> ...]" >&2
    exit 2
fi

while (($# > 0)); do
    binary="$1"
    marker="$2"
    shift 2

    if [[ ! -x "$binary" ]]; then
        echo "program help test binary is not executable: $binary" >&2
        exit 1
    fi

    set +e
    output="$("$binary" --helpfull 2>&1)"
    status=$?
    set -e

    if ((status != 0 && status != 1)); then
        echo "program help returned unexpected status $status: $binary" >&2
        exit 1
    fi
    if [[ "$output" != *"$marker"* ]]; then
        echo "program help is missing its usage marker: $binary" >&2
        printf '%s\n' "$output" >&2
        exit 1
    fi
    if [[ "$output" == *"SetProgramUsageMessage() never called"* ]]; then
        echo "program help still uses the Abseil fallback: $binary" >&2
        exit 1
    fi
done
