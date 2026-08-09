#!/usr/bin/env bash
set -euo pipefail

DREX_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
readonly DREX_ROOT

controller_address=""
working_directory=""
executable=""
cpu_core_count=""
memory_bytes=""
max_tasks=64
hold_seconds=120
lease_duration_ms=180000
poll_interval_ms=200
wait_timeout_ms=15000
client_binary="${DREX_CLIENT_BINARY:-${DREX_ROOT}/build/standard/client/drex-client}"

usage() {
    cat <<'EOF'
Usage: accept_multi_node.sh [options]

Required:
  --controller-address ADDRESS   Pool Controller address
  --working-directory PATH       Existing absolute path on every Agent
  --executable PATH              Allowed executable on every Agent; it must
                                 accept a sleep duration as argv[1]
  --cpu-core-count COUNT         CPU cores reserved by each holding task
  --memory-bytes BYTES           Memory reserved by each holding task

Optional:
  --max-tasks COUNT              Maximum holding tasks to submit (default: 64)
  --hold-seconds SECONDS         Holding-task duration (default: 120)
  --lease-duration-ms MS         Allocation lease duration (default: 180000)
  --poll-interval-ms MS          State polling interval (default: 200)
  --wait-timeout-ms MS           Per-state wait timeout (default: 15000)
  --client-binary PATH           Local drex-client executable
  -h, --help                     Show this help

The test leaves deployment lifecycle under operator control. It submits CPU
holding tasks until the Controller places work on two distinct node IDs,
verifies both tasks reach RUNNING, cancels every submitted task, and verifies
that they reach CANCELED. Run only on DReX's current trusted-network boundary.
EOF
}

require_positive_integer() {
    local name="$1"
    local value="$2"
    if [[ ! "$value" =~ ^[1-9][0-9]*$ ]]; then
        echo "ERROR: ${name} must be a positive integer" >&2
        exit 2
    fi
}

while (($# > 0)); do
    case "$1" in
    --controller-address | --working-directory | --executable | \
        --cpu-core-count | --memory-bytes | --max-tasks | --hold-seconds | \
        --lease-duration-ms | --poll-interval-ms | --wait-timeout-ms | \
        --client-binary)
        if (($# < 2)); then
            echo "ERROR: $1 requires a value" >&2
            exit 2
        fi
        ;;
    esac
    case "$1" in
    --controller-address=*)
        controller_address="${1#*=}"
        shift
        ;;
    --controller-address)
        controller_address="${2:-}"
        shift 2
        ;;
    --working-directory=*)
        working_directory="${1#*=}"
        shift
        ;;
    --working-directory)
        working_directory="${2:-}"
        shift 2
        ;;
    --executable=*)
        executable="${1#*=}"
        shift
        ;;
    --executable)
        executable="${2:-}"
        shift 2
        ;;
    --cpu-core-count=*)
        cpu_core_count="${1#*=}"
        shift
        ;;
    --cpu-core-count)
        cpu_core_count="${2:-}"
        shift 2
        ;;
    --memory-bytes=*)
        memory_bytes="${1#*=}"
        shift
        ;;
    --memory-bytes)
        memory_bytes="${2:-}"
        shift 2
        ;;
    --max-tasks=*)
        max_tasks="${1#*=}"
        shift
        ;;
    --max-tasks)
        max_tasks="${2:-}"
        shift 2
        ;;
    --hold-seconds=*)
        hold_seconds="${1#*=}"
        shift
        ;;
    --hold-seconds)
        hold_seconds="${2:-}"
        shift 2
        ;;
    --lease-duration-ms=*)
        lease_duration_ms="${1#*=}"
        shift
        ;;
    --lease-duration-ms)
        lease_duration_ms="${2:-}"
        shift 2
        ;;
    --poll-interval-ms=*)
        poll_interval_ms="${1#*=}"
        shift
        ;;
    --poll-interval-ms)
        poll_interval_ms="${2:-}"
        shift 2
        ;;
    --wait-timeout-ms=*)
        wait_timeout_ms="${1#*=}"
        shift
        ;;
    --wait-timeout-ms)
        wait_timeout_ms="${2:-}"
        shift 2
        ;;
    --client-binary=*)
        client_binary="${1#*=}"
        shift
        ;;
    --client-binary)
        client_binary="${2:-}"
        shift 2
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

if [[ -z "$controller_address" || -z "$working_directory" ||
    -z "$executable" || -z "$cpu_core_count" || -z "$memory_bytes" ]]; then
    usage >&2
    exit 2
fi
if [[ "$working_directory" != /* || "$executable" != /* ]]; then
    echo "ERROR: Agent working directory and executable must be absolute paths" >&2
    exit 2
fi
if [[ ! -x "$client_binary" ]]; then
    echo "ERROR: drex-client is not executable: $client_binary" >&2
    exit 2
fi
if ! command -v python3 >/dev/null 2>&1; then
    echo "ERROR: python3 is required to inspect protobuf JSON output" >&2
    exit 2
fi

require_positive_integer "--cpu-core-count" "$cpu_core_count"
require_positive_integer "--memory-bytes" "$memory_bytes"
require_positive_integer "--max-tasks" "$max_tasks"
require_positive_integer "--hold-seconds" "$hold_seconds"
require_positive_integer "--lease-duration-ms" "$lease_duration_ms"
require_positive_integer "--poll-interval-ms" "$poll_interval_ms"
require_positive_integer "--wait-timeout-ms" "$wait_timeout_ms"
if ((max_tasks < 2)); then
    echo "ERROR: --max-tasks must be at least 2" >&2
    exit 2
fi
if ((lease_duration_ms <= hold_seconds * 1000)); then
    echo "ERROR: lease duration must exceed the holding-task duration" >&2
    exit 2
fi
poll_interval_seconds="$(python3 - "$poll_interval_ms" <<'PY'
import sys
print(int(sys.argv[1]) / 1000)
PY
)"
readonly poll_interval_seconds

run_directory="$(mktemp -d /tmp/drex-multi-node-acceptance.XXXXXX)"
readonly run_directory
declare -a submitted_tasks=()
declare -a allocated_tasks=()
declare -A node_ids=()

cleanup() {
    local task_id
    for task_id in "${submitted_tasks[@]}"; do
        "$client_binary" cancel \
            --controller_address="$controller_address" \
            --task_id="$task_id" >/dev/null 2>&1 || true
    done
    if [[ "$run_directory" == /tmp/drex-multi-node-acceptance.* &&
        -d "$run_directory" ]]; then
        rm -rf -- "$run_directory"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

json_value() {
    local input_file="$1"
    local field_path="$2"
    python3 - "$input_file" "$field_path" <<'PY'
import json
import pathlib
import sys

value = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
for component in sys.argv[2].split("."):
    value = value[component]
print(value)
PY
}

json_optional_value() {
    local input_file="$1"
    local field_path="$2"
    python3 - "$input_file" "$field_path" <<'PY'
import json
import pathlib
import sys

value = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
try:
    for component in sys.argv[2].split("."):
        value = value[component]
except (KeyError, TypeError):
    raise SystemExit(1)
if value is None:
    raise SystemExit(1)
print(value)
PY
}

get_task_state() {
    local task_id="$1"
    local output_file="$2"
    "$client_binary" get \
        --controller_address="$controller_address" \
        --task_id="$task_id" >"$output_file"
    json_value "$output_file" state
}

wait_for_allocation() {
    local task_id="$1"
    local output_file="$2"
    local timeout_steps=$((wait_timeout_ms / poll_interval_ms + 1))
    local node_id=""
    local state=""
    local step
    for ((step = 0; step < timeout_steps; step++)); do
        "$client_binary" get \
            --controller_address="$controller_address" \
            --task_id="$task_id" >"$output_file"
        if node_id="$(json_optional_value "$output_file" allocation.node_id)"; then
            printf '%s\n' "$node_id"
            return 0
        fi
        state="$(json_value "$output_file" state)"
        if [[ "$state" == "TASK_STATE_SUCCEEDED" ||
            "$state" == "TASK_STATE_FAILED" ||
            "$state" == "TASK_STATE_CANCELED" ||
            "$state" == "TASK_STATE_EXPIRED" ]]; then
            echo "ERROR: task $task_id reached $state before allocation" >&2
            return 1
        fi
        sleep "$poll_interval_seconds"
    done
    echo "ERROR: task $task_id remained $state without an allocation" >&2
    return 1
}

wait_for_state() {
    local task_id="$1"
    local expected_state="$2"
    local timeout_steps=$((wait_timeout_ms / poll_interval_ms + 1))
    local output_file="${run_directory}/get-${task_id}.json"
    local state=""
    local step
    for ((step = 0; step < timeout_steps; step++)); do
        state="$(get_task_state "$task_id" "$output_file")"
        if [[ "$state" == "$expected_state" ]]; then
            return 0
        fi
        if [[ "$state" == "TASK_STATE_SUCCEEDED" ||
            "$state" == "TASK_STATE_FAILED" ||
            "$state" == "TASK_STATE_CANCELED" ||
            "$state" == "TASK_STATE_EXPIRED" ]]; then
            echo "ERROR: task $task_id reached $state while waiting for $expected_state" >&2
            return 1
        fi
        sleep "$poll_interval_seconds"
    done
    echo "ERROR: task $task_id remained $state while waiting for $expected_state" >&2
    return 1
}

run_id="$(date +%s)-$$"
for ((index = 1; index <= max_tasks; index++)); do
    task_id="multi-node-${run_id}-${index}"
    submitted_tasks+=("$task_id")
    output_file="${run_directory}/submit-${index}.json"
    if ! "$client_binary" submit \
        --controller_address="$controller_address" \
        --task_id="$task_id" \
        --working_directory="$working_directory" \
        --cpu_core_count="$cpu_core_count" \
        --memory_bytes="$memory_bytes" \
        --lease_duration_ms="$lease_duration_ms" \
        -- "$executable" "$hold_seconds" >"$output_file"; then
        echo "ERROR: submission failed before two nodes accepted work" >&2
        echo "Increase per-task resources to fill one node or inspect Agent policy paths." >&2
        exit 1
    fi
    if ! node_id="$(json_optional_value "$output_file" allocation.node_id)"; then
        node_id="$(wait_for_allocation "$task_id" "$output_file")"
    fi
    allocated_tasks+=("$task_id")
    node_ids["$node_id"]=1
    printf 'allocated %-36s -> %s\n' "$task_id" "$node_id"
    if ((${#node_ids[@]} >= 2)); then
        break
    fi
done

if ((${#node_ids[@]} < 2)); then
    echo "ERROR: Controller did not place work on two nodes after $max_tasks tasks" >&2
    echo "Use a larger --cpu-core-count or confirm that two Agents accept tasks." >&2
    exit 1
fi

for task_id in "${allocated_tasks[@]}"; do
    wait_for_state "$task_id" "TASK_STATE_RUNNING"
done

for task_id in "${allocated_tasks[@]}"; do
    "$client_binary" cancel \
        --controller_address="$controller_address" \
        --task_id="$task_id" >"${run_directory}/cancel-${task_id}.json"
done
for task_id in "${allocated_tasks[@]}"; do
    wait_for_state "$task_id" "TASK_STATE_CANCELED"
done

printf 'PASS: %d task(s) ran across %d CPU nodes and were canceled cleanly\n' \
    "${#allocated_tasks[@]}" "${#node_ids[@]}"
