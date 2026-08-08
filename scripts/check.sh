#!/usr/bin/env bash
set -euo pipefail

DREX_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
readonly DREX_ROOT
DREX_JOBS="${DREX_JOBS:-$(nproc)}"
readonly DREX_JOBS

if [[ -t 1 && -z "${NO_COLOR:-}" ]]; then
    COLOR_BOLD=$'\033[1m'
    COLOR_CYAN=$'\033[1;36m'
    COLOR_GREEN=$'\033[1;32m'
    COLOR_YELLOW=$'\033[1;33m'
    COLOR_RESET=$'\033[0m'
else
    COLOR_BOLD=''
    COLOR_CYAN=''
    COLOR_GREEN=''
    COLOR_YELLOW=''
    COLOR_RESET=''
fi
readonly COLOR_BOLD COLOR_CYAN COLOR_GREEN COLOR_YELLOW COLOR_RESET

repository_only=0
commit_message_file=""

section() {
    local title="$1"
    local title_length=${#title}
    local content_width=56
    local index

    if ((title_length + 2 > content_width)); then
        content_width=$((title_length + 2))
    fi
    local left_padding=$(((content_width - title_length - 2) / 2))
    local right_padding=$((content_width - title_length - 2 - left_padding))

    printf '\n%s%s╭' "$COLOR_BOLD" "$COLOR_CYAN"
    for ((index = 0; index < content_width; index++)); do
        printf '─'
    done
    printf '╮%s\n' "$COLOR_RESET"

    printf '%s%s│' "$COLOR_BOLD" "$COLOR_CYAN"
    for ((index = 0; index < left_padding; index++)); do
        printf ' '
    done
    printf ' %s ' "$title"
    for ((index = 0; index < right_padding; index++)); do
        printf ' '
    done
    printf '│%s\n' "$COLOR_RESET"

    printf '%s%s╰' "$COLOR_BOLD" "$COLOR_CYAN"
    for ((index = 0; index < content_width; index++)); do
        printf '─'
    done
    printf '╯%s\n' "$COLOR_RESET"
}

warning() {
    printf '%sWARNING:%s %s\n' "$COLOR_YELLOW" "$COLOR_RESET" "$*" >&2
}

success() {
    printf '\n%s%s%s%s\n' "$COLOR_BOLD" "$COLOR_GREEN" "$*" "$COLOR_RESET"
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

run_build_and_tests() {
    local preset="$1"
    section "$preset: configure"
    cmake --preset "$preset"
    section "$preset: build"
    cmake --build --preset "$preset" --parallel "$DREX_JOBS"
    if [[ "$preset" != "lint" ]]; then
        section "$preset: tests"
        ctest --preset "$preset"
    fi
}

check_commit_range() {
    local base="${DREX_COMMIT_BASE:-}"
    if [[ -z "$base" ]]; then
        warning "commit range skipped; set DREX_COMMIT_BASE to validate commits"
        return
    fi
    if [[ "$base" =~ ^0+$ ]]; then
        warning "commit range skipped because the event has no parent commit"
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
        */build/* | */models/* | */output/* | */results/* | *.a | *.cubin | *.engine | *.log | *.o | *.onnx | *.so | .env)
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

section "repository: whitespace"
git diff --check

section "repository: conflict markers"
if rg -n --hidden \
    -g '!3rdparty/**' -g '!build/**' -g '!xsched/**' -g '!Heterogenous-ResourcePool/**' \
    '^(<<<<<<<|>>>>>>>)' .; then
    echo "ERROR: unresolved merge-conflict marker found." >&2
    exit 1
fi

section "repository: artifact policy"
check_changed_artifacts

section "repository: RPC stack policy"
python3 ./scripts/check_rpc_stack.py

section "repository: project configuration"
cmake --list-presets >/dev/null
if command -v ruby >/dev/null 2>&1; then
    ruby -e 'require "yaml"; YAML.safe_load(File.read(ARGV.fetch(0)), aliases: true)' .github/workflows/ci.yml
else
    warning "YAML syntax check skipped because ruby is not installed"
fi
python3 ./scripts/check_docs.py

section "repository: commit policy"
check_commit_range

section "repository: shell checks"
while IFS= read -r -d '' script; do
    bash -n "$script"
done < <(git ls-files -co --exclude-standard -z -- \
    ':(glob).githooks/*' \
    ':(glob)scripts/*.sh' \
    ':(glob)application/**/*.sh')

if command -v shellcheck >/dev/null 2>&1; then
    mapfile -d '' shell_scripts < <(git ls-files -co --exclude-standard -z -- \
        ':(glob).githooks/*' \
        ':(glob)scripts/*.sh')
    shellcheck "${shell_scripts[@]}"
else
    warning "ShellCheck skipped because shellcheck is not installed"
fi

section "repository: source formatting"
./scripts/format.sh --all --check

if ((repository_only)); then
    success "All DReX repository checks passed."
    exit 0
fi

run_build_and_tests standard
run_build_and_tests sanitizer

if command -v clang-tidy >/dev/null 2>&1; then
    run_build_and_tests lint
else
    warning "clang-tidy preset skipped because clang-tidy is not installed"
fi

section "CUDA: source checks"
./scripts/check_cuda.sh

success "All available DReX checks passed."
