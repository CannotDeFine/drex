#!/usr/bin/env bash
set -euo pipefail

DREX_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
readonly DREX_ROOT
DREX_JOBS="${DREX_JOBS:-}"
if [[ -z "$DREX_JOBS" ]]; then
    if command -v nproc >/dev/null 2>&1; then
        DREX_JOBS="$(nproc)"
    else
        DREX_JOBS=1
    fi
fi
readonly DREX_JOBS

# shellcheck source=scripts/lib/console.sh
source "$DREX_ROOT/scripts/lib/console.sh"
# shellcheck source=scripts/lib/rdma_checks.sh
source "$DREX_ROOT/scripts/lib/rdma_checks.sh"

if [[ ! "$DREX_JOBS" =~ ^[1-9][0-9]*$ ]]; then
    drex_ui_error "DREX_JOBS must be a positive integer"
    exit 2
fi

repository_only=0
commit_message_file=""
commit_policy_skip_reason=""
policy_change_base=""

warning() {
    drex_ui_warning "$@"
}

require_tool() {
    local tool="$1"
    if ! command -v "$tool" >/dev/null 2>&1; then
        drex_ui_error "required tool is not installed: $tool"
        exit 1
    fi
}

initialize_policy_change_base() {
    policy_change_base="${DREX_COMMIT_BASE:-${DREX_FORMAT_BASE:-}}"
    if [[ -z "$policy_change_base" || "$policy_change_base" =~ ^0+$ ]]; then
        policy_change_base=""
        return
    fi
    if ! git cat-file -e "${policy_change_base}^{commit}" 2>/dev/null; then
        drex_ui_error "repository policy base is not a commit: $policy_change_base"
        exit 1
    fi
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

require_tool git
require_tool cmake
require_tool python3
require_tool rg
require_tool clang-format

drex_ui_enable_error_trap
drex_ui_banner "DEVELOPMENT GATE" "Heterogeneous Resource Fabric"
initialize_policy_change_base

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

    # A pull request is checked out as a generated merge commit whose subject
    # holds two full hashes. Only authored commits follow the message policy.
    local count=0
    while IFS= read -r commit; do
        git show --quiet --format=%B "$commit" >"$message_file"
        ./scripts/check_commit_message.sh "$message_file"
        count=$((count + 1))
    done < <(git rev-list --reverse --no-merges "${base}..HEAD")
    echo "commit policy: $count commit(s) passed"
}

check_changed_artifacts() {
    local failed=0
    while IFS= read -r -d '' path; do
        case "$path" in
        3rdparty/brpc | 3rdparty/protobuf)
            continue
            ;;
        build/* | */build/* | */models/* | */output/* | */results/* | \
            */__pycache__/* | *.a | *.cubin | *.engine | *.log | *.o | \
            *.onnx | *.pyc | *.so | .env | */.env | compile_commands.json | \
            */compile_commands.json | CMakeUserPresets.json)
            echo "ERROR: generated or local artifact must not be committed: $path" >&2
            failed=1
            ;;
        3rdparty/* | xsched/* | Heterogenous-ResourcePool/*)
            echo "ERROR: unmanaged external source must not be committed: $path" >&2
            failed=1
            ;;
        esac
    done < <(
        if [[ -n "$policy_change_base" ]]; then
            git diff --name-only --diff-filter=ACMR -z \
                "${policy_change_base}...HEAD"
        fi
        git diff --name-only --diff-filter=ACMR -z HEAD
        git ls-files --others --exclude-standard -z
    )
    if ((failed)); then
        exit 1
    fi
}

drex_ui_section "REPOSITORY" "whitespace"
if [[ -n "$policy_change_base" ]]; then
    drex_ui_run git diff --check "${policy_change_base}...HEAD"
fi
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
if command -v actionlint >/dev/null 2>&1; then
    drex_ui_run actionlint
else
    warning "GitHub Actions lint skipped because actionlint is not installed"
fi
drex_ui_run python3 ./scripts/check_docs.py
drex_ui_run python3 ./scripts/check_source_text.py
drex_ui_pass

drex_ui_section "REPOSITORY" "commit policy"
check_commit_range
if [[ -n "$commit_policy_skip_reason" ]]; then
    drex_ui_skip "$commit_policy_skip_reason"
else
    drex_ui_pass
fi

drex_ui_section "REPOSITORY" "shell checks"
shell_scripts=()
while IFS= read -r -d '' script; do
    if [[ -f "$script" ]]; then
        bash -n "$script"
        shell_scripts+=("$script")
    fi
done < <(git ls-files -co --exclude-standard -z -- \
    demo-u55c \
    ':(glob).githooks/*' \
    ':(glob)scripts/*.sh' \
    ':(glob)scripts/**/*.sh' \
    ':(glob)tests/*.sh' \
    ':(glob)experiments/**/*.sh')

if command -v shellcheck >/dev/null 2>&1; then
    if ((${#shell_scripts[@]} != 0)); then
        shellcheck "${shell_scripts[@]}"
    fi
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

drex_ui_section "TRANSPORT" "optional RDMA build"
if [[ -n "${DREX_RDMA_BUILD_DIR:-}" ]]; then
    drex_check_rdma_build "$DREX_ROOT" "$DREX_RDMA_BUILD_DIR" "$DREX_JOBS"
    drex_ui_pass
else
    drex_ui_skip 'set DREX_RDMA_BUILD_DIR to validate an RDMA-enabled build; this is not physical RDMA acceptance'
fi

case "${DREX_RUN_THREAD_SANITIZER:-0}" in
0)
    drex_ui_section "CONCURRENCY" "thread sanitizer"
    drex_ui_skip "set DREX_RUN_THREAD_SANITIZER=1 to run the ThreadSanitizer suite"
    ;;
1)
    run_build_and_tests thread-sanitizer "CONCURRENCY"
    ;;
*)
    drex_ui_error "DREX_RUN_THREAD_SANITIZER must be 0 or 1"
    exit 2
    ;;
esac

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
