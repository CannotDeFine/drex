#!/usr/bin/env bash
set -euo pipefail

if (($# != 1)); then
    echo "Usage: $0 <console-library>" >&2
    exit 2
fi

readonly console_library="$1"
output="$(bash -c '
    set -euo pipefail
    source "$1"
    drex_ui_banner "DEVELOPMENT GATE" "Heterogeneous Resource Fabric"
    drex_ui_section "REPOSITORY" "whitespace"
    drex_ui_run printf "policy detail\\n"
    drex_ui_pass
    drex_ui_section "ANALYSIS" "optional tool"
    drex_ui_skip "tool is unavailable"
    drex_ui_complete "READY" "All checks passed."
' _ "$console_library")"

required_fragments=(
    "DReX // DEVELOPMENT GATE"
    "Heterogeneous Resource Fabric"
    "==> DReX [01] REPOSITORY / whitespace"
    "    policy detail"
    "DReX [01] PASS"
    "DReX [02] SKIP"
    "DReX RESULT: READY"
    "1 passed"
    "1 skipped"
)
for fragment in "${required_fragments[@]}"; do
    if [[ "$output" != *"$fragment"* ]]; then
        echo "console output is missing: $fragment" >&2
        printf '%s\n' "$output" >&2
        exit 1
    fi
done

if [[ "$output" == *$'\033'* || "$output" == *'╭'* || "$output" == *'─'* ]]; then
    echo "redirected console output must not contain terminal decoration" >&2
    exit 1
fi

set +e
failure_output="$(bash -c '
    set -euo pipefail
    source "$1"
    drex_ui_enable_error_trap
    drex_ui_section "TEST" "failure reporting"
    drex_ui_run bash -c "exit 7"
' _ "$console_library" 2>&1)"
failure_status=$?
set -e

if ((failure_status != 7)); then
    echo "console failure wrapper did not preserve the exit status" >&2
    exit 1
fi
if [[ "$failure_output" != *"DReX [01] FAIL: exit 7"* ]]; then
    echo "console failure wrapper did not report the failing phase" >&2
    printf '%s\n' "$failure_output" >&2
    exit 1
fi
