#!/usr/bin/env bash
set -euo pipefail

DREX_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
readonly DREX_ROOT

controller_address=""
working_directory=""
executable=""
gpu_profile="nvidia-gpu"
cpu_core_count=0
memory_bytes=0
gpu_share=40
updated_gpu_share=70
hold_seconds=30
lease_duration_ms=120000
poll_interval_ms=200
wait_timeout_ms=30000
client_binary="${DREX_CLIENT_BINARY:-${DREX_ROOT}/build/standard/client/drex-client}"

usage() {
    cat <<'EOF'
Usage: accept_gpu.sh [options]

Required:
  --controller-address ADDRESS   Pool Controller address
  --working-directory PATH       Existing absolute path on the GPU Agent
  --executable PATH              Allowed GPU workload executable on the Agent

Optional:
  --gpu-profile PROFILE          Exact GPU profile (default: nvidia-gpu)
  --cpu-core-count COUNT         Optional CPU cores (default: 0, GPU-only)
  --memory-bytes BYTES           Optional host memory; pair with CPU cores (default: 0)
  --gpu-share PERCENT            Initial XSched UP share (default: 40)
  --updated-gpu-share PERCENT    Runtime XSched UP share (default: 70)
  --hold-seconds SECONDS         Duration passed as argv[1] to the workload (default: 30)
  --lease-duration-ms MS         Allocation lease duration (default: 120000)
  --poll-interval-ms MS          State poll interval (default: 200)
  --wait-timeout-ms MS           Running and share-update timeout (default: 30000)
  --client-binary PATH           Local drex-client executable
  -h, --help                     Show this help

The workload must issue CUDA work through the XSched CUDA shim and remain alive
long enough to receive the runtime share update. This script requires an
execution-enabled Agent with `xsched-cuda-up`. Run the labelled hardware suite
on each candidate GPU Agent separately; a skipped hardware prerequisite is an
acceptance failure.
EOF
}

require_positive_integer() {
    local name="$1"
    local value="$2"
    if [[ ! "$value" =~ ^[1-9][0-9]*$ ]]; then
        echo "ERROR: $name must be a positive integer" >&2
        exit 2
    fi
}

while (($# > 0)); do
    case "$1" in
    --controller-address | --working-directory | --executable | --gpu-profile | \
        --cpu-core-count | --memory-bytes | --gpu-share | --updated-gpu-share | \
        --hold-seconds | --lease-duration-ms | --poll-interval-ms | \
        --wait-timeout-ms | --client-binary)
        if (($# < 2)); then
            echo "ERROR: $1 requires a value" >&2
            exit 2
        fi
        ;;
    esac
    case "$1" in
    --controller-address=*) controller_address="${1#*=}"; shift ;;
    --controller-address) controller_address="$2"; shift 2 ;;
    --working-directory=*) working_directory="${1#*=}"; shift ;;
    --working-directory) working_directory="$2"; shift 2 ;;
    --executable=*) executable="${1#*=}"; shift ;;
    --executable) executable="$2"; shift 2 ;;
    --gpu-profile=*) gpu_profile="${1#*=}"; shift ;;
    --gpu-profile) gpu_profile="$2"; shift 2 ;;
    --cpu-core-count=*) cpu_core_count="${1#*=}"; shift ;;
    --cpu-core-count) cpu_core_count="$2"; shift 2 ;;
    --memory-bytes=*) memory_bytes="${1#*=}"; shift ;;
    --memory-bytes) memory_bytes="$2"; shift 2 ;;
    --gpu-share=*) gpu_share="${1#*=}"; shift ;;
    --gpu-share) gpu_share="$2"; shift 2 ;;
    --updated-gpu-share=*) updated_gpu_share="${1#*=}"; shift ;;
    --updated-gpu-share) updated_gpu_share="$2"; shift 2 ;;
    --hold-seconds=*) hold_seconds="${1#*=}"; shift ;;
    --hold-seconds) hold_seconds="$2"; shift 2 ;;
    --lease-duration-ms=*) lease_duration_ms="${1#*=}"; shift ;;
    --lease-duration-ms) lease_duration_ms="$2"; shift 2 ;;
    --poll-interval-ms=*) poll_interval_ms="${1#*=}"; shift ;;
    --poll-interval-ms) poll_interval_ms="$2"; shift 2 ;;
    --wait-timeout-ms=*) wait_timeout_ms="${1#*=}"; shift ;;
    --wait-timeout-ms) wait_timeout_ms="$2"; shift 2 ;;
    --client-binary=*) client_binary="${1#*=}"; shift ;;
    --client-binary) client_binary="$2"; shift 2 ;;
    -h | --help) usage; exit 0 ;;
    *)
        echo "ERROR: unknown option: $1" >&2
        usage >&2
        exit 2
        ;;
    esac
done

if [[ -z "$controller_address" || -z "$working_directory" || -z "$executable" ]]; then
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
    exit 1
fi

for option in --cpu-core-count --memory-bytes --hold-seconds --lease-duration-ms \
    --poll-interval-ms --wait-timeout-ms; do
    case "$option" in
    --cpu-core-count) [[ "$cpu_core_count" == 0 ]] || require_positive_integer "$option" "$cpu_core_count" ;;
    --memory-bytes) [[ "$memory_bytes" == 0 ]] || require_positive_integer "$option" "$memory_bytes" ;;
    --hold-seconds) require_positive_integer "$option" "$hold_seconds" ;;
    --lease-duration-ms) require_positive_integer "$option" "$lease_duration_ms" ;;
    --poll-interval-ms) require_positive_integer "$option" "$poll_interval_ms" ;;
    --wait-timeout-ms) require_positive_integer "$option" "$wait_timeout_ms" ;;
    esac
done
if { [[ "$cpu_core_count" == 0 ]] && [[ "$memory_bytes" != 0 ]]; } ||
    { [[ "$cpu_core_count" != 0 ]] && [[ "$memory_bytes" == 0 ]]; }; then
    echo "ERROR: CPU cores and host memory must be requested together" >&2
    exit 2
fi
for share in "$gpu_share" "$updated_gpu_share"; do
    if [[ ! "$share" =~ ^[1-9][0-9]*$ ]] || ((share > 100)); then
        echo "ERROR: GPU shares must be between 1 and 100" >&2
        exit 2
    fi
done
if ((lease_duration_ms <= hold_seconds * 1000)); then
    echo "ERROR: lease duration must exceed the workload duration" >&2
    exit 2
fi
if ((gpu_share == updated_gpu_share)); then
    echo "ERROR: initial and updated GPU shares must differ" >&2
    exit 2
fi

run_directory="$(mktemp -d /tmp/drex-gpu-acceptance.XXXXXX)"
readonly run_directory
task_id="gpu-accept-$(date +%s)-$$"
submitted=0
completed=0

cleanup() {
    if ((submitted && !completed)); then
        "$client_binary" cancel --controller_address="$controller_address" \
            --task_id="$task_id" --output=json >/dev/null 2>&1 || true
    fi
    if [[ "$run_directory" == /tmp/drex-gpu-acceptance.* && -d "$run_directory" ]]; then
        rm -rf -- "$run_directory"
    fi
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

json_value() {
    local input_file="$1"
    local expression="$2"
    python3 - "$input_file" "$expression" <<'PY'
import json
import pathlib
import sys

value = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
try:
    for key in sys.argv[2].split("."):
        value = value[key]
except (KeyError, TypeError):
    raise SystemExit(f"ERROR: task response does not contain {sys.argv[2]}")
print(value)
PY
}

sleep_interval() {
    python3 - "$poll_interval_ms" <<'PY'
import sys
import time

time.sleep(int(sys.argv[1]) / 1000)
PY
}

deadline_seconds=$(( $(date +%s) + (wait_timeout_ms + 999) / 1000 ))

"$client_binary" nodes --controller_address="$controller_address" --output=json \
    >"$run_directory/nodes.json"
python3 - "$run_directory/nodes.json" "$gpu_profile" "$cpu_core_count" <<'PY'
import json
import pathlib
import sys

document = json.loads(pathlib.Path(sys.argv[1]).read_text(encoding="utf-8"))
profile = sys.argv[2]
for record in document.get("nodes", []):
    node = record.get("node", {})
    if record.get("health") != "NODE_HEALTH_HEALTHY" or not node.get("accepts_tasks"):
        continue
    if sys.argv[3] == "0" and node.get("execution_model_version", 0) != 1:
        continue
    for resource in node.get("compute_resources", []):
        if node.get("execution_model_version", 0) == 1:
            ready = any(status.get("resource_id") == resource.get("resource_id") and
                        status.get("accepts_tasks") for status in record.get("compute_resources", []))
            if not ready:
                continue
        labels = resource.get("labels", {})
        if (resource.get("kind") == "COMPUTE_KIND_GPU" and
                resource.get("profile") == profile and
                labels.get("drex.control.backend") == "xsched-cuda-up" and
                labels.get("drex.control.share") == "weighted"):
            raise SystemExit(0)
raise SystemExit("ERROR: no healthy accepting XSched CUDA UP GPU matches the requested profile")
PY

"$client_binary" submit \
    --controller_address="$controller_address" \
    --task_id="$task_id" \
    --working_directory="$working_directory" \
    --cpu_core_count="$cpu_core_count" \
    --memory_bytes="$memory_bytes" \
    --gpu_count=1 \
    --gpu_profile="$gpu_profile" \
    --gpu_share="$gpu_share" \
    --lease_duration_ms="$lease_duration_ms" \
    --output=json \
    -- "$executable" "$hold_seconds" >"$run_directory/submit.json"
submitted=1

while :; do
    "$client_binary" get --controller_address="$controller_address" \
        --task_id="$task_id" --output=json >"$run_directory/task.json"
    state="$(json_value "$run_directory/task.json" state)"
    case "$state" in
    TASK_STATE_RUNNING)
        break
        ;;
    TASK_STATE_FAILED | TASK_STATE_CANCELED | TASK_STATE_EXPIRED | TASK_STATE_SUCCEEDED)
        echo "ERROR: GPU workload reached $state before runtime share acceptance" >&2
        exit 1
        ;;
    esac
    if (( $(date +%s) >= deadline_seconds )); then
        echo "ERROR: GPU workload did not reach RUNNING before the timeout" >&2
        exit 1
    fi
    sleep_interval
done

"$client_binary" share --controller_address="$controller_address" \
    --task_id="$task_id" --compute_share="$updated_gpu_share" --output=json \
    >"$run_directory/share.json"

while :; do
    "$client_binary" get --controller_address="$controller_address" \
        --task_id="$task_id" --output=json >"$run_directory/task.json"
    share_state="$(json_value "$run_directory/task.json" compute_share_update.state)"
    if [[ "$share_state" == "TASK_COMPUTE_SHARE_UPDATE_STATE_APPLIED" ]]; then
        break
    fi
    if [[ "$share_state" == "TASK_COMPUTE_SHARE_UPDATE_STATE_REJECTED" ||
        "$share_state" == "TASK_COMPUTE_SHARE_UPDATE_STATE_SUPERSEDED" ]]; then
        echo "ERROR: runtime GPU share update ended as $share_state" >&2
        exit 1
    fi
    if (( $(date +%s) >= deadline_seconds )); then
        echo "ERROR: runtime GPU share update was not applied before the timeout" >&2
        exit 1
    fi
    sleep_interval
done

"$client_binary" wait --controller_address="$controller_address" \
    --task_id="$task_id" --poll_interval_ms="$poll_interval_ms" \
    --wait_timeout_ms="$wait_timeout_ms" --output=json \
    >"$run_directory/wait.json"
completed=1

printf 'PASS: GPU task %s ran with XSched UP share %s -> %s\n' \
    "$task_id" "$gpu_share" "$updated_gpu_share"
