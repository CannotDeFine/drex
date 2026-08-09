#!/usr/bin/env bash
set -euo pipefail

DREX_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
readonly DREX_ROOT
DREX_JOBS="${DREX_JOBS:-$(nproc)}"
readonly DREX_JOBS

# shellcheck source=scripts/lib/console.sh
source "$DREX_ROOT/scripts/lib/console.sh"

if [[ ! "$DREX_JOBS" =~ ^[1-9][0-9]*$ ]]; then
    drex_ui_error "DREX_JOBS must be a positive integer"
    exit 2
fi

repository_only=0
commit_message_file=""
commit_policy_skip_reason=""

warning() {
    drex_ui_warning "$@"
}

usage() {
    echo "Usage: $0 [--repository-only] [--commit-message-file <path>]"
}

while (($# > 0)); do
    case "$1" in
    --repository-only)
        repository_only=1
        shift
        ;;
    --commit-message-file)
        if (($# < 2)); then
            usage >&2
            exit 2
        fi
        commit_message_file="$2"
        shift 2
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

cd "$DREX_ROOT"

if [[ -n "$commit_message_file" ]]; then
    exec ./scripts/check_commit_message.sh "$commit_message_file"
fi

drex_ui_enable_error_trap
drex_ui_banner "DEVELOPMENT GATE" "Heterogeneous Resource Fabric"

run_build_and_tests() {
    local preset="$1"
    local domain="$2"
    drex_ui_section "$domain" "$preset configure"
    drex_ui_run cmake --preset "$preset"
    drex_ui_pass
    drex_ui_section "$domain" "$preset build"
    drex_ui_run cmake --build --preset "$preset" --parallel "$DREX_JOBS"
    drex_ui_pass
    if [[ "$preset" != "lint" ]]; then
        drex_ui_section "TEST" "$preset suite"
        drex_ui_run ctest --preset "$preset"
        drex_ui_pass
    fi
}

check_commit_range() {
    local base="${DREX_COMMIT_BASE:-}"
    if [[ -z "$base" ]]; then
        commit_policy_skip_reason="DREX_COMMIT_BASE is not set"
        return
    fi
    if [[ "$base" =~ ^0+$ ]]; then
        commit_policy_skip_reason="the event has no parent commit"
        return
    fi
    if ! git cat-file -e "${base}^{commit}" 2>/dev/null; then
        echo "ERROR: DREX_COMMIT_BASE is not a commit: $base" >&2
        exit 1
    fi

    local message_file
    message_file="$(mktemp /tmp/drex-commit-message.XXXXXX)"
    trap 'rm -f "$message_file"' RETURN

    local count=0
    while IFS= read -r commit; do
        git show --quiet --format=%B "$commit" >"$message_file"
        ./scripts/check_commit_message.sh "$message_file"
        count=$((count + 1))
    done < <(git rev-list --reverse "${base}..HEAD")
    echo "commit policy: $count commit(s) passed"
}

check_changed_artifacts() {
    local failed=0
    while IFS= read -r -d '' path; do
        case "$path" in
        3rdparty/* | build/* | xsched/* | Heterogenous-ResourcePool/*)
            continue
            ;;
        */build/* | */models/* | */output/* | */results/* | \
            */__pycache__/* | *.a | *.cubin | *.engine | *.log | *.o | \
            *.onnx | *.pyc | *.so | .env | */.env | compile_commands.json | \
            */compile_commands.json | CMakeUserPresets.json)
            echo "ERROR: generated or local artifact must not be committed: $path" >&2
            failed=1
            ;;
        esac
    done < <(
        git diff --name-only --diff-filter=ACMR -z HEAD
        git ls-files --others --exclude-standard -z
    )
    if ((failed)); then
        exit 1
    fi
}

drex_ui_section "REPOSITORY" "whitespace"
drex_ui_run git diff --check
drex_ui_pass

drex_ui_section "REPOSITORY" "conflict markers"
conflict_marker_status=0
drex_ui_run rg -n --hidden \
    -g '!3rdparty/**' -g '!build/**' -g '!xsched/**' -g '!Heterogenous-ResourcePool/**' \
    '^(<<<<<<<|>>>>>>>)' . || conflict_marker_status=$?
if ((conflict_marker_status == 0)); then
    echo "ERROR: unresolved merge-conflict marker found." >&2
    exit 1
fi
if ((conflict_marker_status != 1)); then
    echo "ERROR: conflict-marker scan failed with exit code $conflict_marker_status" >&2
    exit "$conflict_marker_status"
fi
drex_ui_pass

drex_ui_section "REPOSITORY" "artifact policy"
check_changed_artifacts
drex_ui_pass

drex_ui_section "REPOSITORY" "RPC stack policy"
drex_ui_run python3 ./scripts/check_rpc_stack.py
drex_ui_pass

drex_ui_section "REPOSITORY" "project configuration"
cmake --list-presets >/dev/null
if command -v ruby >/dev/null 2>&1; then
    drex_ui_run ruby -e \
        'require "yaml"; YAML.safe_load(File.read(ARGV.fetch(0)), aliases: true)' \
        .github/workflows/ci.yml
else
    warning "YAML syntax check skipped because ruby is not installed"
fi
drex_ui_run python3 ./scripts/check_docs.py
drex_ui_pass

drex_ui_section "REPOSITORY" "commit policy"
check_commit_range
if [[ -n "$commit_policy_skip_reason" ]]; then
    drex_ui_skip "$commit_policy_skip_reason"
else
    drex_ui_pass
fi

drex_ui_section "REPOSITORY" "shell checks"
while IFS= read -r -d '' script; do
    bash -n "$script"
done < <(git ls-files -co --exclude-standard -z -- \
    ':(glob).githooks/*' \
    ':(glob)scripts/*.sh' \
    ':(glob)scripts/**/*.sh' \
    ':(glob)tests/*.sh' \
    ':(glob)application/**/*.sh')

if command -v shellcheck >/dev/null 2>&1; then
    mapfile -d '' shell_scripts < <(git ls-files -co --exclude-standard -z -- \
        ':(glob).githooks/*' \
        ':(glob)scripts/*.sh' \
        ':(glob)scripts/**/*.sh' \
        ':(glob)tests/*.sh' \
        ':(glob)application/**/*.sh')
    shellcheck "${shell_scripts[@]}"
else
    warning "ShellCheck skipped because shellcheck is not installed"
fi
drex_ui_pass

drex_ui_section "REPOSITORY" "source formatting"
drex_ui_run ./scripts/format.sh --all --check
drex_ui_run ./scripts/format.sh --check
drex_ui_pass

if ((repository_only)); then
    drex_ui_complete "READY" "All DReX repository checks passed."
    exit 0
fi

run_build_and_tests standard "BUILD"
run_build_and_tests sanitizer "SANITIZER"

if command -v clang-tidy >/dev/null 2>&1; then
    run_build_and_tests lint "ANALYSIS"
else
    drex_ui_section "ANALYSIS" "clang-tidy"
    drex_ui_skip "clang-tidy is not installed"
fi

drex_ui_section "ACCELERATOR" "CUDA source checks"
if command -v nvcc >/dev/null 2>&1; then
    drex_ui_run ./scripts/check_cuda.sh
    drex_ui_pass
else
    drex_ui_run ./scripts/check_cuda.sh
    drex_ui_skip "CUDA compilation is unavailable because nvcc is not installed"
fi

drex_ui_complete "READY" "All available DReX checks passed."
