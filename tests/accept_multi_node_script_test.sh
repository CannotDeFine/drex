#!/usr/bin/env bash
set -euo pipefail

fake_client() {
    local command="${1:-}"
    shift || true
    local task_id=""
    local argument
    for argument in "$@"; do
        case "$argument" in
        --task_id=*)
            task_id="${argument#*=}"
            ;;
        esac
    done
    if [[ -z "$task_id" ]]; then
        echo "fake client requires --task_id" >&2
        return 2
    fi

    local task_file="${DREX_FAKE_CLIENT_STATE}/${task_id}"
    case "$command" in
    submit)
        local count=0
        if [[ -f "${DREX_FAKE_CLIENT_STATE}/submit-count" ]]; then
            read -r count <"${DREX_FAKE_CLIENT_STATE}/submit-count"
        fi
        count=$((count + 1))
        printf '%s\n' "$count" >"${DREX_FAKE_CLIENT_STATE}/submit-count"
        if ((count == 1)); then
            printf '%s\n' "$task_id" >"${DREX_FAKE_CLIENT_STATE}/first-task"
            printf '{"state":"TASK_STATE_PENDING"}\n'
            return
        fi
        printf 'node-b\n' >"${task_file}.node"
        printf '{"state":"TASK_STATE_RUNNING","allocation":{"node_id":"node-b"}}\n'
        ;;
    get)
        if [[ -f "${task_file}.canceled" ]]; then
            printf '{"state":"TASK_STATE_CANCELED"}\n'
            return
        fi
        if [[ ! -f "${task_file}.node" ]]; then
            printf 'node-a\n' >"${task_file}.node"
            : >"${DREX_FAKE_CLIENT_STATE}/pending-observed"
        fi
        local node_id
        read -r node_id <"${task_file}.node"
        printf '{"state":"TASK_STATE_RUNNING","allocation":{"node_id":"%s"}}\n' \
            "$node_id"
        ;;
    cancel)
        : >"${task_file}.canceled"
        printf '{"state":"TASK_STATE_CANCELED"}\n'
        ;;
    *)
        echo "unsupported fake client command: $command" >&2
        return 2
        ;;
    esac
}

if [[ "${1:-}" != "--run-test" ]]; then
    fake_client "$@"
    exit $?
fi
shift

if (($# != 1)); then
    echo "Usage: $0 --run-test <accept-multi-node-script>" >&2
    exit 2
fi

readonly acceptance_script="$1"
test_directory="$(mktemp -d /tmp/drex-accept-script-test.XXXXXX)"
readonly test_directory
cleanup() {
    if [[ "$test_directory" == /tmp/drex-accept-script-test.* &&
        -d "$test_directory" ]]; then
        rm -rf -- "$test_directory"
    fi
}
trap cleanup EXIT

export DREX_FAKE_CLIENT_STATE="$test_directory/state"
mkdir -p "$DREX_FAKE_CLIENT_STATE"

output="$("$acceptance_script" \
    --controller-address=controller.invalid:8070 \
    --working-directory=/srv/drex/workspaces/acceptance \
    --executable=/bin/sleep \
    --cpu-core-count=1 \
    --memory-bytes=1024 \
    --max-tasks=2 \
    --hold-seconds=2 \
    --lease-duration-ms=3000 \
    --poll-interval-ms=10 \
    --wait-timeout-ms=1000 \
    --client-binary="$0")"

if [[ ! -f "$DREX_FAKE_CLIENT_STATE/pending-observed" ]]; then
    echo "acceptance script did not wait for a pending allocation" >&2
    exit 1
fi
if [[ "$output" != *"PASS: 2 task(s) ran across 2 CPU nodes"* ]]; then
    echo "acceptance script did not complete the simulated two-node run" >&2
    printf '%s\n' "$output" >&2
    exit 1
fi
