# Client CLI

Controller RPCs use TCP by default. An RDMA-capable installation may pass
`--rpc_transport=rdma`; this requests bRPC negotiation and can fall back to TCP.
It does not alter saved Controller addresses or protobuf JSON. The transport
option is per invocation and is not inferred from an inventory channel label.
See [RDMA transport](rdma.md) for build requirements and actual-path evidence.

CPU submissions can set `--cpu_util=25` together with a positive
`--cpu_core_count` and `--memory_bytes`. The value is a CPU-time ceiling as a
percentage of the allocated cores, enforced by cgroup v2 `cpu.max`. For one
allocated core, 25 means approximately 0.25 core of CPU time; for two cores it
means a 0.5-core aggregate budget across the task's processes. Zero, the
default, preserves full-core behavior. CPU cores remain exclusively reserved.
Table output shows the explicit limit as `CPU=25%`; JSON includes
`cpu_utilization_percent` in requirements, allocation, and retained placement.
This is a launch-time CPU limit; `drex share` remains the accelerator-weight API.
The Client uses `SubmitTaskWithCpuUtilization` for explicit CPU utilization and
does not fall back to an uncapped request against an older Controller.

## Role

`drex` is the user-facing bRPC client for the global Controller.
`drex-client` remains a compatible entrypoint for existing scripts. A
Client can run on a different host from every device Agent. It never chooses or
contacts a device node directly: the Controller selects a healthy Agent, and
that Agent pulls launch, runtime-share, and cancellation commands.

All commands accept `--controller_address`. Task management commands also accept `--rpc_timeout_ms`,
`--rpc_max_retry`, and `--output`. The default Controller address is
`127.0.0.1:8070`. DReX currently has no transport authentication, so these
endpoints must remain on a trusted network.

## Everyday commands

Configure the Controller once, then use short commands:

```bash
drex config set controller 10.0.0.10:8070
drex status
drex nodes
drex tasks
drex get job-42
drex cancel job-42
drex wait job-42
drex share gpu-job-42 --compute_share=25
```

Both executables are installed into the configured `bin` directory. Without
installing, use `./build/standard/client/drex`; building the existing
`drex_client` target produces both entrypoints. Add the installed bin directory
to `PATH` to use the short name from any directory.

Controller resolution uses the first non-empty source in this order:

1. `--controller_address`;
2. `DREX_CONTROLLER_ADDRESS`;
3. the saved user configuration;
4. `127.0.0.1:8070`.

`drex config set controller HOST:PORT` saves a single address atomically in
`$XDG_CONFIG_HOME/drex/controller`, or `$HOME/.config/drex/controller` when
`XDG_CONFIG_HOME` is unset, empty, or relative. Saving requires an absolute
configuration directory or home directory. The file contains only the address
and a trailing newline, has owner-only permissions, and is not a repository
file. `drex config get controller` shows the effective address, including
flag/environment overrides. A successful `set` reports the saved address;
an environment or flag override can still take precedence on subsequent calls.
Config commands validate `HOST:PORT` or `[IPv6]:PORT` syntax but do not resolve
the host, contact the Controller, or test connectivity. A malformed config
produces an error instead of silently connecting elsewhere; a higher-priority
address bypasses it. Config JSON is an object with `controller_address`.

`get`, `cancel`, `wait`, and `share` accept a positional task ID.
The legacy `--task_id=ID` spelling remains supported. If both are supplied,
they must match. IDs beginning with a hyphen can use `--task_id`.
Submission retains its existing flags and shell-free executable argument rules.

Run `drex demo` or `drex demo --cuda` for a self-contained
[multi-node sharing demo](sharing-demo.md). The live terminal dashboard
shows service shares, weights, throughput and the latest scheduling event.
Use `--plain` for one log summary per phase. Add `--uneven` to compare
measured service time against throughput with unequal GPU batch sizes.
It uses a private pool regardless of `DREX_CONTROLLER_ADDRESS` and exits after
returning all five allocations.

For remote math on local inputs, see [compute sessions](compute.md). With a
compute Agent registered, `drex compute gpu` checks a two-step example.
Start a private local pool with `drex pool --cuda --reference` or use
`drex pool --cuda --reference --check` to run the six-target check and exit.
Omit `--cuda` if no CUDA device is available. `sim-*` uses CPU arithmetic.
Use `drex apply` to reuse a remote matrix across many input blocks.
Use `drex search` for repeated cosine top-K queries, or `--metric=dot`
for raw inner products. For long input streams,
add `--renew_seconds=30` for [active lease refresh](compute.md#long-running-input-streams).
`drex status TASK_ID` and `drex watch TASK_ID` show completed batches,
FP32 bytes received and available device timing.

For CSV input, use `drex predict MODEL.json --id id --burst auto` or
`drex nearest BANK.csv --features east north -k 2`. Both read stdin and
write CSV to stdout. Add `--progress` to see a `drex watch` hint on stderr
as each worker returns its first result. For a request/response pipe use
a single fixed worker and `--batch=1` without burst. See the
[model format](python-compute.md#apply-a-local-model-to-a-table) and
[matching example](python-compute.md#match-rows-from-two-local-tables).

For dedicated compute Agents, `drex nodes --details` shows occupied / total session
slots, device model, declared tier, reserved weight and the weight available
to a new session. This last value is zero
when all slots are occupied, the node is draining or its heartbeat is stale,
even if the existing sessions reserve less than 100. It is not a utilization
percentage and actual capacity is rechecked at submission. A question mark
means the Controller did not report current reservations. `(sim)` is a CPU
reference, not a board. For example, `NPU (sim) / weight 40` in `drex tasks`
is a reference session; the weight is requested while pending, assigned while
running and last assigned after release.

Use `drex sessions` for a compact list of compute sessions without
completed tasks or ordinary process jobs. Add `--follow` for live updates.
Copy a task ID to `drex watch ID` for its input bytes, compute time and
status message. WT is the requested or reserved share, P is admission
priority, and BATCH counts completed batches (not rows). At 100,000 or
more, counts use decimal suffixes rounded down; JSON is exact. A `sim-*`
target is a CPU reference. Use `drex tasks` for retained history.

The active filter runs before pagination. `--page_size` (1..64, default 32)
and `--page_token` apply to the active view; following refreshes that
page, not the entire pool. For scripts, `drex sessions --follow --output=json`
prints one response per line. It samples every 500 ms by default (minimum
50 ms); use `--wait_timeout_ms` to bound the observation window. An older
Controller without the filter is an error, not an empty list.

In a following table, B/S counts completed batches per second. MAC/S
shows [logical multiply-accumulates](controller-api.md#compute-progress)
per wall second (decimal k, M, G, T). This includes repeated products
and padded rows. It does not measure device peak performance. MS/S
is their measured compute milliseconds per second, and C-MS/S is the
portion dispatched with at least one other session runnable on the
same device. These are rates of completed work, not utilization or
reserved weights. A dash means no comparable sample yet, missing timing
coverage or an older Controller. Rates use only two consecutive pages
containing the same running allocation. The first sample has no rate.
For a more stable view of long batches use `--poll_interval_ms=2000`.
Within one device, compare C-MS/S between constantly competing workers.
Compare B/S only for equal work. `drex status ID` includes the timer
and the total MAC count when available.

When a live sessions or capacity panel would wrap or scroll on a rich
terminal, it drops decoration, then secondary columns. If necessary it
shows only the first rows and a count of hidden records on that page.
Widen the window, omit `--follow` or use JSON for full records.

`drex capacity` summarizes primitive sessions across the pool. READY is
healthy and accepting devices / registered devices, L/M/H shows their
declared tiers, SLOTS is reserved / registered, and MAX FREE is the largest
weight available **on one device**, not a sum. WAITING counts pending
requests and expands with total requested weight, highest minimum tier
and highest admission priority.
Native and `sim-*` rows never share capacity. A target with pending demand
but no registered hardware appears with zero devices. Use
`drex capacity --output=json` for scripts.

Use `drex capacity --follow` to refresh in place on a rich terminal.
`BATCH/S` shows successful completions per second since the previous
Controller sample, including tasks that ended in between. `MS/S` sums
measured compute milliseconds per second of completed batches. `CONTEND`
is the fraction of that compute time dispatched with another session
runnable on the same device. It is undefined when there is no measured
service. A dash means unavailable, including on the first sample,
incomplete timing coverage or a Controller restart. A batch counts at
completion, not continuously as it runs. Multiple Agents or work spanning
sample boundaries can produce more than 1,000 ms/s. These are **not**
hardware utilization readings. Different batch shapes are not equal work.
The default refresh interval is 500 ms (minimum 50 ms); Ctrl+C stops it.
For a bounded line-delimited JSON series:

```bash
drex capacity --follow --poll_interval_ms=500 --wait_timeout_ms=5000 --output=json
```

Every line is a normal snapshot, not a computed rate. See the
[counter definitions](controller-api.md#compute-progress).

For `compute`, `apply` and `search`, use `--priority=8` to put an
interactive request ahead of lower-priority requests when a compatible
slot opens. Priorities range from 0 (default) to 9. This does not
interrupt active work. Use `--weight` to control the share after admission.

`drex matmul gpu 2 3 2` reads two matrices from standard input and writes the
product to standard output. Neither command needs a working directory.

Compute commands use the same Controller resolution as task commands. The
CLI passes a saved address to `predict`, `nearest` and `probe` through
`DREX_CONTROLLER_ADDRESS`. A Python program using the SDK directly reads that
variable or an explicit `controller` argument, not the saved configuration.

Set `DREX_WORKDIR` to the **Agent's** existing working directory to reuse it
across `run` commands. Only `run` uses `DREX_WORKDIR`, and an explicit `--dir` or `--working_directory` takes priority.
The selected Agent must allow the working directory and executable. The
client does not upload files or run a local shell on the Agent.

```sh
drex run --follow -- /usr/bin/sleep 5
drex run --task_id=fg --gpu=40 --mem=2G -- /srv/drex/bin/gpu-worker
drex status
drex status fg
drex watch fg
```

`run` submits once and returns immediately unless you add `--follow`. It
generates a new ID for each invocation. Supply a stable `--task_id` for
retries or to give the task a memorable name. The defaults are one CPU core,
512 MiB of host memory and no GPU. With `--gpu` or `--dpu` alone, `run`
reserves no host CPU or memory, like `submit`; add `--mem` for one core and
that much host memory. Agents without per-device admission, including the
sharing demo, require a host reservation. Override the defaults with `--cpu_core_count`,
`--mem` (positive whole numbers with M for MiB or G for GiB) and `--gpu`
(one GPU with a scheduling share of 1 through 100). Use `--gpu_profile` to
restrict placement. The existing explicit `submit` form remains available.

`status` shows the first page of nodes and tasks. `status ID` looks up one
task like `get ID`. Use `drex nodes` to inspect capacity and admission. While a GPU
task runs, `drex share fg 60` requests a new share. Use `drex cancel fg` to
request cancellation. The commands `get`, `share`, `wait`, `watch` and
`cancel` also accept `--task_id` in place of a positional ID.

`watch ID` and `run --follow` print a short line to standard error when the
observed state, placement or share update changes. They poll every 500 ms
by default and may miss brief transitions. Standard output contains only
the final task record in the selected format. Ctrl+C stops observation and
leaves the task running. Use `--poll_interval_ms` and `--wait_timeout_ms` to
adjust polling and the overall timeout. The default timeout is unlimited
for `watch`, `submit --follow` and `run --follow`, and 60 seconds for plain `wait`.

## Submit

Submit a CPU task with a stable task ID, resource request, lease, and shell-free
process description. Set `DREX_DEVICE_ROOT` to the absolute deployment root on
the selected Agent, containing its prepared `workspaces`, `bin`, and `data`
directories. This is a device-host path, not the Client's current directory:

```bash
drex-client submit \
  --controller_address=10.0.0.10:8070 \
  --task_id=job-42 \
  --working_directory="${DREX_DEVICE_ROOT:?Set the Agent-host deployment root}/workspaces/job-42" \
  --cpu_core_count=2 \
  --memory_bytes=1073741824 \
  --lease_duration_ms=120000 \
  --environment=MODE=batch,SHARD=3 \
  -- "$DREX_DEVICE_ROOT/bin/worker" --input="$DREX_DEVICE_ROOT/data/input.bin"
```

Everything after the command's flag terminator (`--`) is copied to
`ProcessSpec.argv`; no shell parses or expands it. The executable and working
directory must be absolute and must fall under the policy roots configured on
the selected Agent. They name paths on the Agent, not paths on the Client host.
Environment entries use a comma-separated `KEY=VALUE` list. Values containing a
comma are not representable by this initial CLI; callers that need them can use
the public protobuf API directly.

CPU and GPU are independently requested devices, even on the same node. CPU
tasks require cores and host memory together, enforced by cgroup v2. GPU-only
tasks request neither and need no cgroup delegation; their incidental host CPU
and RAM use is not reserved or limited by DReX. The default `--cpu_core_count=-1`
selects one core for CPU tasks and zero for GPU tasks. To request both paths,
explicitly supply positive `--cpu_core_count` and `--memory_bytes` with the GPU
request. A GPU-only example:

```bash
drex-client submit \
  --controller_address=10.0.0.10:8070 \
  --task_id=gpu-job-42 \
  --working_directory="${DREX_DEVICE_ROOT:?Set the Agent-host deployment root}/workspaces/gpu-job-42" \
  --gpu_count=1 \
  --gpu_profile=nvidia-gpu \
  --gpu_minimum_tier=medium \
  --gpu_share=50 \
  --lease_duration_ms=120000 \
  -- "$DREX_DEVICE_ROOT/bin/gpu-worker"
```

The current XSched CUDA UP execution backend supports exactly one GPU per task,
so `--gpu_count` accepts zero or one. A GPU request requires `--gpu_share` from
1 through 100. The share is Controller-accounted capacity and an XSched UP
relative queue weight, not an absolute utilization limit. `--gpu_profile` and
`--gpu_minimum_tier` constrain resource identity and tier;
`--gpu_memory_bytes` and `--gpu_compute_units` request optional device capacity
that the Controller reserves and accounts. XSched UP does not enforce either
dimension in hardware. Omitting those four constraints allows any executable
GPU on the pool. The `run` shorthand also accepts `--dpu=N` for one DPU with
weight 1 through 100. This submits a resource request, not a DPU driver. Only
the demo supplies a simulated DPU executor. GPU and DPU flags are mutually
exclusive. Other accelerator kinds and network requirements remain available
in the public protobuf API.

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
drex status
drex nodes --details
drex tasks --details
drex-client nodes --controller_address=10.0.0.10:8070 \
  --page_size=32 --output=table
drex-client tasks --controller_address=10.0.0.10:8070 \
  --page_size=32 --output=json
```

`status` fetches the first page of both inventories using two read-only RPCs.
It prints nothing to standard output if either RPC fails, and returns exit
status 2. The two inventories are not an atomic pool snapshot.
`--page_size` applies independently to both lists; `status` rejects
`--page_token` because node and task tokens are separate. Use `nodes` or
`tasks` to continue the corresponding inventory. All summaries count only the
records shown, and explicitly mark when more records are available.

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

## Compute node maintenance

```bash
drex drain gpu-1
drex drain gpu-1 --follow --wait_timeout_ms=60000
drex resume gpu-1
```

`drain NODE` pauses **new** sessions on one dedicated compute Agent. Existing
sessions keep working. `--follow` also waits for outstanding reservations
to reach zero. It applies the hold once and then only reads status (500 ms
interval, 50 ms minimum, no timeout by default). Another operator resuming
the node or an Agent replacement during the wait causes exit 3. A timeout
or Ctrl+C does not release the hold. `resume` only releases the operator
hold; it cannot override Agent health. `--output=json` returns a single
`ComputeAdmissionResponse` containing `node` and `idle` on success.

Use only in a trusted pool. Holds are in memory, survive compute Agent
restart with the same name, and disappear on Controller restart. See
[planned maintenance](compute.md#stopping-and-replacing-an-agent).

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
JSON is the authoritative machine-readable update state. Compact tables include
a short reason for pending, rejected, or superseded updates on active tasks.
Use `get` or `--details` for the full revision, resource ID, previous/target
shares, and diagnostic.

For a direct confirmation, use `drex share ID 25 --follow`. It submits
one update and polls the task every 50 ms for up to 10 seconds. Override
with `--poll_interval_ms` and `--wait_timeout_ms` (0 means no limit).
Only a matching applied revision on the same running allocation succeeds.
The command prints one final snapshot, not intermediate JSON. A rejected
or superseded update is unsuccessful. A timeout or RPC error does not
cancel the task or roll the request back: check `drex status ID` before
retrying. A poll already in progress may exceed the local timeout.

For two sessions sharing a single device, release weight first:

```bash
drex share "$TASK_A" 25 --follow && drex share "$TASK_B" 75 --follow
```

These are separate changes, not a transaction. Another session could
claim the released capacity between them. This also works for CPU
primitive sessions when the Agent explicitly supports sharing.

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

`--output=auto` is the default. On a terminal it writes simple ASCII-bordered
tables with one row per record and color only on status cells. It writes the
complete protobuf JSON response when output is
redirected or captured by a script. Operators can force `--output=table`;
automation should force `--output=json` so its contract does not depend on the
terminal. Set `NO_COLOR` or use a non-interactive terminal to disable ANSI
colors; the table layout remains readable.

JSON uses protobuf `snake_case` field names such as `allocation.node_id`,
`placement.node_id`, and `workload_health_error`. Active tasks expose their
lease-bearing `allocation`; placed tasks also expose a lease-free `placement`
that remains after completion with the assigned node and concrete resources.
Task operations write a `TaskRecord`; `nodes` and `tasks` write their complete
list response objects, unchanged by `--details`. The new `status` JSON object
contains `node_inventory` (`ListNodesResponse`) and `task_inventory`
(`ListTasksResponse`), retaining each list's pagination token.

The default node table shows `NODE`, `STATUS`, and `DEVICES`. Status is derived
in precedence order: `stale` for expired heartbeats, `unknown` for unspecified
health, `unhealthy` for a reported workload health error, `draining` for a
healthy node not accepting tasks, and `ready` otherwise. Only `ready` nodes
count toward the ready summary. This is a presentation of Controller state,
not a new liveness probe or a guarantee that a task fits available capacity.

The default task table shows `TASK`, `STATE`, `NODE`, and `SHARE`.
Share values such as `GPU=25/100` describe backend-defined scheduling shares,
not measured utilization. They come from an active allocation, retained
placement after release, or the request before placement. A `REASON` column
appears only when a record has an actionable diagnostic or an incomplete share
update. Successful completion messages and ordinary running status do not
expand the list.

`get TASK` always adds a field/value detail table in table mode.
`nodes --details` and `tasks --details` expand each record similarly.
Task details distinguish requested resources from the active allocation or
released placement, including CPU core IDs, resource IDs, allocated memory
and compute units, scheduling shares, remaining lease, and full status text
(including an exit code when reported in that text).
Columns grow to fit their longest displayed value, including long identifiers.
Borders, headers, and rows use the same display-column widths. When the table
would exceed the terminal width, columns share that width and cells wrap inside
the borders, rather than relying on terminal auto-wrapping. List cells allow
up to three continuation lines; a footer points to details or JSON when values
are truncated. Details wrap at up to 76 display columns, up to 1024 lines per field;
JSON remains the complete representation for exceptionally large values.
Table output uses the terminal width reported at command startup, or 100
columns when redirected. Terminals narrower than 40 columns get an explicit
error suggesting JSON instead of a malformed table. Literal pipes in cell
values are shown as `[pipe]` so they cannot masquerade as column separators;
JSON preserves the original characters.
ASCII and Unicode control characters are escaped so remote diagnostics cannot
alter the terminal. Column padding and truncation account for wide and
combining Unicode characters using pinned Unicode 14.0 properties. Common
emoji modifier, regional-indicator flag, and keycap clusters are kept intact;
the truncation marker directs operators to JSON whenever the complete value is
required.
In node details, `CPU allocatable` is the Agent's cgroup-backed CPU-core and host
memory capacity (zero on a GPU-only Agent), not the physical host's total;
`DEVICES` counts its published heterogeneous compute-resource descriptors, such
as `CPU x1, GPU x1`. For device-aware Agents, the compact table shows
ready/total counts such as `CPU 0/1 ready, GPU 1/1 ready`; `--details` includes
each device's ID, availability, and diagnostic. Node readiness alone means
some device can accept work, not that every device is available.
When executable accelerator inventory carries DReX control
labels, an `accelerator` field summarizes the backend, policy, share
type, granularity, and absence of hardware isolation. Task details similarly
show each accelerator's allocated logical compute share, such as `GPU=40/100`.
Dedicated compute Agents instead show slots and a scheduler line for shared
devices (including the service timer). Their internal host reservations in JSON
are accounting units, not physical cores or RAM. Full models, profiles, tiers,
capacities, resource IDs, and the exact capability-label map are available in
JSON. Automation must use those labels instead of parsing the presentation text.

Diagnostics go to standard error. The command exit statuses are stable for
scripting:

| Status | Meaning |
| --- | --- |
| 0 | RPC/local config operation succeeded, or `wait` observed `TASK_STATE_SUCCEEDED`. |
| 1 | Command-line usage, validation, or local configuration error. |
| 2 | Controller application error or bRPC transport failure. |
| 3 | Unsuccessful task, unconfirmed share revision, or superseded drain. |
| 4 | Task, share confirmation or drain wait reached its timeout. |
| 5 | The Controller response could not be serialized or written. |
| 6 | An immediate compute placement with `--try_now` returned pending. |

Controller application errors include their stable numeric
`drex.control.v1.ErrorCode`. Transport errors use bRPC or operating-system error
codes and must not be interpreted as DReX application errors.
