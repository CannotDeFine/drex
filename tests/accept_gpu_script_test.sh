#!/usr/bin/env bash
set -euo pipefail

fake_client() {
    local command="${1:-}"
    shift || true

    case "$command" in
    nodes)
        printf '%s\n' \
            '{"nodes":[{"node":{"accepts_tasks":true,"execution_model_version":1,"compute_resources":[{"resource_id":"gpu-0","kind":"COMPUTE_KIND_GPU","profile":"nvidia-gpu","labels":{"drex.control.backend":"xsched-cuda-up","drex.control.share":"weighted"}}]},"compute_resources":[{"resource_id":"gpu-0","accepts_tasks":true}],"health":"NODE_HEALTH_HEALTHY"}]}'
        ;;
    submit)
        printf '%s\0' "$@" >"${DREX_FAKE_CLIENT_STATE}/submit-arguments"
        printf '%s\n' '{"state":"TASK_STATE_ALLOCATED"}'
        ;;
    get)
        local count=0
        if [[ -f "${DREX_FAKE_CLIENT_STATE}/get-count" ]]; then
            read -r count <"${DREX_FAKE_CLIENT_STATE}/get-count"
        fi
        count=$((count + 1))
        printf '%s\n' "$count" >"${DREX_FAKE_CLIENT_STATE}/get-count"
        if ((count == 1)); then
            printf '%s\n' '{"state":"TASK_STATE_RUNNING"}'
        else
            printf '%s\n' \
                '{"state":"TASK_STATE_RUNNING","compute_share_update":{"state":"TASK_COMPUTE_SHARE_UPDATE_STATE_APPLIED"}}'
        fi
        ;;
    share)
        printf '%s\0' "$@" >"${DREX_FAKE_CLIENT_STATE}/share-arguments"
        printf '%s\n' \
            '{"compute_share_update":{"state":"TASK_COMPUTE_SHARE_UPDATE_STATE_PENDING"}}'
        ;;
    wait)
        printf '%s\n' '{"state":"TASK_STATE_SUCCEEDED"}'
        ;;
    cancel)
        : >"${DREX_FAKE_CLIENT_STATE}/cancelled"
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
    echo "Usage: $0 --run-test <accept-gpu-script>" >&2
    exit 2
fi

readonly acceptance_script="$1"
test_directory="$(mktemp -d /tmp/drex-accept-gpu-script-test.XXXXXX)"
readonly test_directory
cleanup() {
    if [[ "$test_directory" == /tmp/drex-accept-gpu-script-test.* &&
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
    --executable=/srv/drex/bin/gpu-workload \
    --hold-seconds=2 \
    --lease-duration-ms=3000 \
    --poll-interval-ms=1 \
    --wait-timeout-ms=1000 \
    --client-binary="$0")"

if [[ "$output" != *'PASS: GPU task '*' ran with XSched UP share 40 -> 70'* ]]; then
    echo "GPU acceptance script did not complete the simulated run" >&2
    printf '%s\n' "$output" >&2
    exit 1
fi
for expected in --cpu_core_count=0 --memory_bytes=0; do
    if ! tr '\0' '\n' <"${DREX_FAKE_CLIENT_STATE}/submit-arguments" | grep -qx -- "$expected"; then
        echo "GPU-only acceptance must not implicitly reserve host resources" >&2
        exit 1
    fi
done
if ! tr '\0' '\n' <"${DREX_FAKE_CLIENT_STATE}/submit-arguments" |
    grep -qx -- '--gpu_share=40'; then
    echo "GPU acceptance script did not submit its initial share" >&2
    exit 1
fi
if ! tr '\0' '\n' <"${DREX_FAKE_CLIENT_STATE}/share-arguments" |
    grep -qx -- '--compute_share=70'; then
    echo "GPU acceptance script did not request its runtime share" >&2
    exit 1
fi
if [[ -e "${DREX_FAKE_CLIENT_STATE}/cancelled" ]]; then
    echo "GPU acceptance script canceled a workload after it succeeded" >&2
    exit 1
fi

set +e
"$acceptance_script" \
    --controller-address=controller.invalid:8070 \
    --working-directory=/srv/drex/workspaces/acceptance \
    --executable=/srv/drex/bin/gpu-workload \
    --gpu-share=50 \
    --updated-gpu-share=50 \
    --hold-seconds=2 \
    --lease-duration-ms=3000 \
    --client-binary="$0" >/dev/null 2>&1
same_share_status=$?
set -e
if ((same_share_status == 0)); then
    echo "GPU acceptance script accepted an unchanged runtime share" >&2
    exit 1
fi
