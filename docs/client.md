# Client CLI

## Role

`drex-client` is the user-facing bRPC client for the global Controller. A
Client can run on a different host from every device Agent. It never chooses or
contacts a device node directly: the Controller selects a healthy Agent, and
that Agent pulls launch, runtime-share, and cancellation commands.

All commands accept `--controller_address`, `--rpc_timeout_ms`,
`--rpc_max_retry`, and `--output`. The default Controller address is
`127.0.0.1:8070`. DReX currently has no transport authentication, so these
endpoints must remain on a trusted network.

## Submit

Submit a CPU task with a stable task ID, resource request, lease, and shell-free
process description:

```bash
drex-client submit \
  --controller_address=10.0.0.10:8070 \
  --task_id=job-42 \
  --working_directory=/srv/drex/workspaces/job-42 \
  --cpu_core_count=2 \
  --memory_bytes=1073741824 \
  --lease_duration_ms=120000 \
  --environment=MODE=batch,SHARD=3 \
  -- /srv/drex/bin/worker --input=/data/input.bin
```

Everything after the command's flag terminator (`--`) is copied to
`ProcessSpec.argv`; no shell parses or expands it. The executable and working
directory must be absolute and must fall under the policy roots configured on
the selected Agent. They name paths on the Agent, not paths on the Client host.
Environment entries use a comma-separated `KEY=VALUE` list. Values containing a
comma are not representable by this initial CLI; callers that need them can use
the public protobuf API directly.

CPU cores and node memory remain mandatory for every executable task so the
Agent can enforce them with cpuset and `memory.max`. A GPU task adds one
accelerator requirement:

```bash
drex-client submit \
  --controller_address=10.0.0.10:8070 \
  --task_id=gpu-job-42 \
  --working_directory=/srv/drex/workspaces/gpu-job-42 \
  --cpu_core_count=2 \
  --memory_bytes=1073741824 \
  --gpu_count=1 \
  --gpu_profile=nvidia-gpu \
  --gpu_minimum_tier=medium \
  --gpu_share=50 \
  --lease_duration_ms=120000 \
  -- /srv/drex/bin/gpu-worker
```

The current XSched CUDA UP execution backend supports exactly one GPU per task,
so `--gpu_count` accepts zero or one. A GPU request requires `--gpu_share` from
1 through 100. The share is Controller-accounted capacity and an XSched UP
relative queue weight, not an absolute utilization limit. `--gpu_profile` and
`--gpu_minimum_tier` constrain resource identity and tier;
`--gpu_memory_bytes` and `--gpu_compute_units` request optional device capacity
that the Controller reserves and accounts. XSched UP does not enforce either
dimension in hardware. Omitting those four constraints allows any executable
GPU on the pool. Other accelerator kinds and network requirements remain
available in the public protobuf API but are not yet exposed as first-party CLI
flags.

Task IDs contain at most 255 encoded bytes and make submission retries
idempotent. The CLI rejects an oversized ID and an oversized process
description before opening an RPC. Reusing an ID with an identical
specification returns the existing task; changing the specification returns
`ERROR_CODE_ALREADY_EXISTS`.
When capacity is temporarily unavailable, `submit` succeeds with
`TASK_STATE_PENDING`; the Controller schedules it automatically after a node or
capacity becomes available.

## Pool status

Inspect a bounded page of nodes or retained tasks known to the Controller:

```bash
drex-client nodes --controller_address=10.0.0.10:8070 \
  --page_size=32 --output=table
drex-client tasks --controller_address=10.0.0.10:8070 \
  --page_size=32 --output=json
```

`nodes` returns a `ListNodesResponse`. Each record includes the stable node ID,
advertised endpoint, inventory, heartbeat health, admission state, owning Agent
instance, and any workload health error reported by the Agent. A healthy node
with `accepts_tasks=false` is visible but excluded from new placement; inspect
`workload_health_error` for the drain reason.

`tasks` returns a `ListTasksResponse` containing active tasks and the bounded
terminal-task history retained by the in-memory Controller. Records are ordered
by stable ID. Both list commands accept `--page_size` from 1 through 64; the
default is 32. When JSON contains a non-empty `next_page_token`, pass it back to
the same command with `--page_token` to fetch the next page:

```bash
drex-client tasks --controller_address=10.0.0.10:8070 \
  --page_size=32 --page_token='<token>' --output=json
```

Treat the token as opaque. A table response reports when another page exists,
but JSON is the machine-readable source for the exact token. Multiple pages do
not form a transactional snapshot when pool membership changes concurrently.
The Controller can return fewer records than requested to keep a serialized
response within 8 MiB, so clients must follow the token rather than infer the
last page from its record count.

## Runtime compute share

Change the logical scheduling share of a running accelerator allocation:

```bash
drex-client share \
  --controller_address=10.0.0.10:8070 \
  --task_id=gpu-job-42 \
  --compute_share=70 \
  --resource_id=gpu:GPU-uuid \
  --expected_revision=3
```

`--compute_share` is required and accepts 1 through 100. `--resource_id` may be
omitted when the task owns exactly one non-CPU resource; it is required to
disambiguate several accelerator allocations. `--expected_revision` is an
optional optimistic-concurrency guard. Use the latest
`compute_share_update.revision` returned by `get`, `tasks`, or the preceding
`share` call; zero disables the guard.

The response normally reports a pending revision because the Controller must
deliver the change to the owning Agent. Later `get` or `tasks` calls expose
`PENDING`, `APPLIED`, `REJECTED`, or `SUPERSEDED`, together with the previous
and target values and a diagnostic. An applied update changes the active
allocation shown in the task table. A rejected update leaves the task running
with its previous share. The meaning is backend-defined: XSched UP treats it as
a work-conserving relative XQueue weight, not an absolute GPU utilization cap.
JSON is the authoritative machine-readable update state.

## Query, cancel, and wait

```bash
drex-client get --controller_address=10.0.0.10:8070 --task_id=job-42
drex-client cancel --controller_address=10.0.0.10:8070 --task_id=job-42
drex-client wait \
  --controller_address=10.0.0.10:8070 \
  --task_id=job-42 \
  --poll_interval_ms=500 \
  --wait_timeout_ms=120000
```

`cancel` returns the Controller's current state. An active task normally enters
`TASK_STATE_CANCELING` until its Agent acknowledges the cancellation; it is not
complete merely because the request returned successfully.

`wait` repeatedly calls `GetTask` and stops at succeeded, failed, canceled, or
expired. A zero `--wait_timeout_ms` waits indefinitely. Waiting does not renew
the allocation lease. After launch, the selected Agent renews the lease before
its deadline; the initial submission duration must still cover admission,
command delivery, and the fail-closed renewal window.

## Output and exit status

`--output=auto` is the default. On a terminal it writes a compact DReX operator
panel with a resource-pool summary, borderless aligned columns, and semantic
colors for health, admission, and task state. Secondary heartbeat, diagnostic,
and status information is indented below its node or task instead of widening
the main table. It writes the complete protobuf JSON response when output is
redirected or captured by a script. Operators can force `--output=table`;
automation should force `--output=json` so its contract does not depend on the
terminal. Set `NO_COLOR` or use a non-interactive terminal to disable ANSI
colors; the table layout remains readable.

JSON uses protobuf `snake_case` field names such as `allocation.node_id`,
`placement.node_id`, and `workload_health_error`. Active tasks expose their
lease-bearing `allocation`; placed tasks also expose a lease-free `placement`
that remains after completion with the assigned node and concrete resources.
Task operations write a `TaskRecord`; `nodes` and `tasks` write their complete
list response objects. The table view summarizes node health, admission,
capacity, heartbeat and diagnostics, or task state, placement, assigned
resources, active lease and status. Long primary cells are bounded and detail
messages wrap within the table. Each detail is limited to three printable lines
and ASCII or Unicode control characters are escaped so remote diagnostics
cannot alter the terminal. Column padding and truncation account for wide and
combining Unicode characters using pinned Unicode 14.0 properties. Common
emoji modifier, regional-indicator flag, and keycap clusters are kept intact;
the truncation marker directs operators to JSON whenever the complete value is
required.
In the node panel, `CAPACITY` is the Agent's host CPU-core and memory capacity;
`DEVICES` counts its published heterogeneous compute-resource descriptors, such
as `CPU x1, GPU x1`. When executable accelerator inventory carries DReX control
labels, a secondary `accelerator` line summarizes the backend, policy, share
type, granularity, and absence of hardware isolation. Task details similarly
show each accelerator's allocated logical compute share, such as `GPU=40/100`.
Device models, profiles, tiers, capacities, resource IDs, and the exact
capability-label map remain available in JSON rather than being compressed into
the table. Automation must use those labels instead of parsing the presentation
text.

Diagnostics go to standard error. The command exit statuses are stable for
scripting:

| Status | Meaning |
| --- | --- |
| 0 | RPC succeeded, or `wait` observed `TASK_STATE_SUCCEEDED`. |
| 1 | Command-line usage or validation error. |
| 2 | Controller application error or bRPC transport failure. |
| 3 | `wait` observed failed, canceled, or expired. |
| 4 | `wait` reached its overall timeout. |
| 5 | The Controller response could not be serialized or written. |

Controller application errors include their stable numeric
`drex.control.v1.ErrorCode`. Transport errors use bRPC or operating-system error
codes and must not be interpreted as DReX application errors.
