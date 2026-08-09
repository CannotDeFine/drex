#!/usr/bin/env bash

if [[ -n "${DREX_CONSOLE_LOADED:-}" ]]; then
    return 0
fi

DREX_CONSOLE_LOADED=1
DREX_UI_RICH=0
if [[ -t 1 && -z "${NO_COLOR:-}" && "${TERM:-dumb}" != "dumb" ]]; then
    DREX_UI_RICH=1
fi

if ((DREX_UI_RICH)); then
    DREX_UI_BOLD=$'\033[1m'
    DREX_UI_CYAN=$'\033[1;36m'
    DREX_UI_GREEN=$'\033[1;32m'
    DREX_UI_YELLOW=$'\033[1;33m'
    DREX_UI_RED=$'\033[1;31m'
    DREX_UI_RESET=$'\033[0m'
else
    DREX_UI_BOLD=''
    DREX_UI_CYAN=''
    DREX_UI_GREEN=''
    DREX_UI_YELLOW=''
    DREX_UI_RED=''
    DREX_UI_RESET=''
fi

readonly DREX_CONSOLE_LOADED DREX_UI_RICH
readonly DREX_UI_BOLD DREX_UI_CYAN DREX_UI_GREEN
readonly DREX_UI_YELLOW DREX_UI_RED DREX_UI_RESET

DREX_UI_STEP=0
DREX_UI_PASS_COUNT=0
DREX_UI_SKIP_COUNT=0
DREX_UI_STARTED_SECONDS=$SECONDS
DREX_UI_PHASE_STARTED_SECONDS=$SECONDS

drex_ui_repeat() {
    local character="$1"
    local count="$2"
    local index
    for ((index = 0; index < count; index++)); do
        printf '%s' "$character"
    done
}

drex_ui_box_line() {
    local message="$1"
    printf '%s%s│  %-56.56s  │%s\n' \
        "$DREX_UI_BOLD" "$DREX_UI_CYAN" "$message" "$DREX_UI_RESET"
}

drex_ui_banner() {
    local gate_name="$1"
    local subtitle="$2"
    if ((DREX_UI_RICH)); then
        printf '\n%s%s╭' "$DREX_UI_BOLD" "$DREX_UI_CYAN"
        drex_ui_repeat '─' 60
        printf '╮%s\n' "$DREX_UI_RESET"
        drex_ui_box_line "DReX // $gate_name"
        drex_ui_box_line "$subtitle"
        printf '%s%s╰' "$DREX_UI_BOLD" "$DREX_UI_CYAN"
        drex_ui_repeat '─' 60
        printf '╯%s\n' "$DREX_UI_RESET"
    else
        printf '\nDReX // %s\n%s\n' "$gate_name" "$subtitle"
    fi
}

drex_ui_section() {
    local domain="$1"
    local title="$2"
    DREX_UI_STEP=$((DREX_UI_STEP + 1))
    DREX_UI_PHASE_STARTED_SECONDS=$SECONDS
    if ((DREX_UI_RICH)); then
        printf '\n  %s%s%02d%s  %-12s %s\n      ' \
            "$DREX_UI_BOLD" "$DREX_UI_CYAN" "$DREX_UI_STEP" \
            "$DREX_UI_RESET" "$domain" "$title"
        drex_ui_repeat '─' 54
        printf '\n'
    else
        printf '\n==> DReX [%02d] %s / %s\n' "$DREX_UI_STEP" "$domain" "$title"
    fi
}

drex_ui_detail() {
    local line="$1"
    if ((DREX_UI_RICH)); then
        printf '      %s│%s %s\n' "$DREX_UI_CYAN" "$DREX_UI_RESET" "$line"
    else
        printf '    %s\n' "$line"
    fi
}

drex_ui_run() {
    local line
    "$@" 2>&1 | while IFS= read -r line || [[ -n "$line" ]]; do
        drex_ui_detail "$line"
    done
}

drex_ui_pass() {
    local elapsed_seconds=$((SECONDS - DREX_UI_PHASE_STARTED_SECONDS))
    DREX_UI_PASS_COUNT=$((DREX_UI_PASS_COUNT + 1))
    if ((DREX_UI_RICH)); then
        printf '      %s╰─%s %s%sPASS%s  %ss\n' \
            "$DREX_UI_CYAN" "$DREX_UI_RESET" "$DREX_UI_BOLD" \
            "$DREX_UI_GREEN" "$DREX_UI_RESET" "$elapsed_seconds"
    else
        printf 'DReX [%02d] PASS (%ss)\n' "$DREX_UI_STEP" "$elapsed_seconds"
    fi
}

drex_ui_skip() {
    local reason="$1"
    local elapsed_seconds=$((SECONDS - DREX_UI_PHASE_STARTED_SECONDS))
    DREX_UI_SKIP_COUNT=$((DREX_UI_SKIP_COUNT + 1))
    drex_ui_detail "$reason"
    if ((DREX_UI_RICH)); then
        printf '      %s╰─%s %s%sSKIP%s  %ss\n' \
            "$DREX_UI_CYAN" "$DREX_UI_RESET" "$DREX_UI_BOLD" \
            "$DREX_UI_YELLOW" "$DREX_UI_RESET" "$elapsed_seconds"
    else
        printf 'DReX [%02d] SKIP (%ss)\n' "$DREX_UI_STEP" "$elapsed_seconds"
    fi
}

drex_ui_warning() {
    if ((DREX_UI_STEP > 0 && DREX_UI_RICH)); then
        printf '      %s│%s %s%sWARNING:%s %s\n' \
            "$DREX_UI_CYAN" "$DREX_UI_RESET" "$DREX_UI_YELLOW" \
            "$DREX_UI_BOLD" "$DREX_UI_RESET" "$*" >&2
    elif ((DREX_UI_STEP > 0)); then
        printf '    WARNING: %s\n' "$*" >&2
    elif ((DREX_UI_RICH)); then
        printf '%s%sWARNING:%s %s\n' "$DREX_UI_YELLOW" "$DREX_UI_BOLD" \
            "$DREX_UI_RESET" "$*" >&2
    else
        printf 'WARNING: %s\n' "$*" >&2
    fi
}

drex_ui_error() {
    if ((DREX_UI_RICH)); then
        printf '%s%sERROR:%s %s\n' \
            "$DREX_UI_RED" "$DREX_UI_BOLD" "$DREX_UI_RESET" "$*" >&2
    else
        printf 'ERROR: %s\n' "$*" >&2
    fi
}

drex_ui_handle_error() {
    local exit_code="$1"
    local line_number="$2"
    trap - ERR
    if ((DREX_UI_STEP > 0)); then
        if ((DREX_UI_RICH)); then
            printf '      %s╰─%s %s%sFAIL%s  exit %s · line %s\n' \
                "$DREX_UI_CYAN" "$DREX_UI_RESET" "$DREX_UI_BOLD" \
                "$DREX_UI_RED" "$DREX_UI_RESET" "$exit_code" \
                "$line_number" >&2
        else
            printf 'DReX [%02d] FAIL: exit %s at line %s\n' \
                "$DREX_UI_STEP" "$exit_code" "$line_number" >&2
        fi
    fi
    exit "$exit_code"
}

drex_ui_enable_error_trap() {
    set -E
    trap 'drex_ui_handle_error "$?" "$LINENO"' ERR
}

drex_ui_note() {
    local label="$1"
    local value="$2"
    printf '  %-12s %s\n' "$label" "$value"
}

drex_ui_complete() {
    local status="$1"
    local message="$2"
    local elapsed_seconds=$((SECONDS - DREX_UI_STARTED_SECONDS))
    local details="${DREX_UI_PASS_COUNT} passed"
    if ((DREX_UI_SKIP_COUNT > 0)); then
        details+=" · ${DREX_UI_SKIP_COUNT} skipped"
    fi
    details+=" · ${elapsed_seconds}s"

    if ((DREX_UI_RICH)); then
        printf '\n%s%s╭' "$DREX_UI_BOLD" "$DREX_UI_CYAN"
        drex_ui_repeat '─' 60
        printf '╮%s\n' "$DREX_UI_RESET"
        drex_ui_box_line "RESULT  $status"
        drex_ui_box_line "$message"
        drex_ui_box_line "$details"
        printf '%s%s╰' "$DREX_UI_BOLD" "$DREX_UI_CYAN"
        drex_ui_repeat '─' 60
        printf '╯%s\n' "$DREX_UI_RESET"
    else
        printf '\nDReX RESULT: %s\n%s\n%s\n' "$status" "$message" "$details"
    fi
}
