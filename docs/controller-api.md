# Controller API

## CPU utilization budgets

`ResourceRequirements.cpu_utilization_percent = 5`,
`Allocation.cpu_utilization_percent = 9`, and
`TaskPlacement.cpu_utilization_percent = 7` are additive v1 fields. Values
1..100 cap aggregate CPU time as a percentage of the allocated CPU IDs; zero
retains the previous full-core behavior. CPU cores and positive host memory
are required. Core reservation remains exclusive and is not reduced by this
percentage. For two allocated cores at 25%, the aggregate CPU-time budget is
0.5 core. The Agent uses a 100,000-microsecond `cpu.max` period.

Explicit CPU utilization submissions use the new bRPC method
`SubmitTaskWithCpuUtilization(SubmitTaskRequest) -> SubmitTaskResponse`, whose
lifecycle and idempotency are identical to `SubmitTask`. The production Client
never falls back to `SubmitTask` if the method is unavailable. This prevents
an old Controller from dropping an unknown field and launching uncapped work.
Existing Clients and full-core tasks continue to use the existing method.
Older Agents remain eligible for legacy full-core requests. Fractional CPU
requests are placed only when the CPU descriptor advertises
`drex.control.cpu-utilization=cpu.max`; updated Agents independently validate
that capability and reject unsupported quota allocations. No field numbers
were removed or reused. Terminal placement records retain the CPU percentage.

CPU utilization is a launch-time setting. `UpdateTaskComputeShare` continues
to update accelerator scheduling weights, not CPU quotas.

## Scope

The first DReX controller runtime defines four layers:

- `drex.control.v1.ControllerService` is the versioned protobuf contract;
- `drex::controller::ResourceController` is the transport-independent,
  in-memory domain core;
- `drex::controller::ControllerCoordinator` owns pending scheduling order and
  couples successful allocations to Agent launch commands;
- `drex::controller::ControllerServiceImpl` is the bRPC adapter used by the
  `drex-controller` process.

The domain core is usable in deterministic unit tests without a network,
accelerator, privileged cgroup operation, or wall clock. The bRPC layer injects
time, translates protobuf values, and reports public errors without mixing
transport behavior into the resource-accounting rules. Durable state remains a
later backend.

## Runtime behavior

Start the controller with:

```sh
./build/standard/controller/drex-controller \
  --listen_address=0.0.0.0:8070 \
  --heartbeat_timeout_ms=15000 \
  --maintenance_interval_ms=1000
```

The maintenance interval controls how often the process marks silent nodes
stale and expires leases. Correctness does not depend only on this interval:
lease renewals and agent state reports also reject an allocation at or after
its deadline.

`SubmitTask` uses `task_id` as its idempotency key. Retrying the same task
returns its existing allocation or terminal record. Reusing the ID with a
different resource specification fails with `ERROR_CODE_ALREADY_EXISTS`. When
no node currently satisfies a task, the call succeeds with a
`TASK_STATE_PENDING` record. Node registration, resource release, command
acknowledgement, and maintenance automatically reconcile pending process
tasks. A pending compute session can only acquire a slot on an identical
`SubmitTask` from the waiting client. The SDK retries the same request while
pending. Retries do not reset the absolute acquisition deadline. Reading
status never claims capacity. Both paths retain the lease duration from the
first accepted submission.

Dedicated compute Agents set `NodeDescriptor.compute_sessions_only`
(field 10) and keep `execution_model_version` 0: each owns one device, so
node-wide admission is already per-device. `NodeRecord` reports live
reservations, retirement and operator drain in fields 8 through 10.
Development builds made before these numbers were assigned used
conflicting fields. Upgrade the Controller, compute Agents and Clients
together when replacing such a build; mixed versions are not supported.

For primitive sessions, `TaskSpec.compute_priority` (field 4) is an
admission priority, 0 (default) to 9 (highest). Processes must use 0.
The field participates in idempotency: changing it under an existing ID
returns `ERROR_CODE_ALREADY_EXISTS`. Clients requesting nonzero priority
require the response to echo it; an older Controller may ignore the field.
No Agent changes are needed for priority alone.

`TaskSpec.compute_queue_seconds` (field 5) changes only the maximum wait
for a primitive session. Zero uses the existing five-second limit; nonzero
values must be in 1..300, are part of the idempotency check and must be
echoed by the Controller. An older Controller cannot honor the extension;
the updated client cancels the submission if its request is not acknowledged.
No Agent changes are needed. The total deadline starts at submission;
after five seconds without a valid allocation attempt the Controller
expires the waiter even if its requested window was longer. The admission
limit does not decrease or extend the granted execution lease.

`TaskSpec.compute_idle_only` (field 6, default false) is for opportunistic
primitive sessions without an extended queue wait. It is part of the task
identity. Clients combine it with immediate admission and check the echo
before using the session. A compatible slot must have no DReX reservations
at selection and at commit. Regular feasible claims take precedence over
these requests regardless of priority; they never cause a voluntary handoff.
The check does not bar later sharing or measure unrelated host activity.

An explicit admission attempt holds a 350 ms claim, bounded by the current
queue deadline. Retrying within that window refreshes the claim and
preserves its order. On each candidate node, the Controller defers to an
earlier equal-priority or higher-priority live claim if it fits on that
node now. The exception is a [voluntary handoff](compute.md#reuse-a-resident-matrix-and-share-a-device):
after the Controller verifies that recent volunteers could make room,
it can protect the partially released capacity from lower-ranked requests
for the same kind and profile on that node. Protection ends when the claim
lapses, the waiter leaves or 350 ms pass without another handoff step.
The Controller checks again before committing placement.
An abandoned request can delay a compatible admission for at most the
remaining claim window. After a lapse a retry takes a new place in line.
This policy does not preempt active sessions, alter weights, or guarantee
admission in the face of continuing higher-priority demand.

## Pool observation

`ListNodes` and `ListTasks` provide read-only, paged views for operators and the
first-party Client. Node records include static inventory together with current
heartbeat health, `accepts_tasks`, the owning Agent instance, and
`workload_health_error`. Task records expose the current lifecycle state,
active allocation, retained placement, latest compute-share update, and status
message. `allocation` exists only while capacity and a lease are active.
`placement` records the most recent assigned node and concrete CPU, memory,
compute, and network resources without granting lease or execution authority.
Both responses are ordered by stable ID so pagination and automation receive
deterministic output.

`TaskRecord.placement` is field 5 in the versioned `drex.control.v1` package.
It is an additive wire-compatible change: older clients ignore it, and updated
clients fall back to an active `allocation` when connected to an older
Controller. Existing field numbers and active-allocation semantics are
unchanged.

Each list request accepts `page_size` and the opaque `page_token` returned by
the preceding response from the same RPC. A zero page size selects 32 records;
the maximum is 64. An empty `next_page_token` marks the last page. Tokens are
limited to 255 bytes and callers must not construct or interpret them. The
Controller also caps a serialized list response at 8 MiB, so a page can contain
fewer records than `page_size`; a non-empty continuation token remains the only
signal that more records are available. Each candidate page is copied under one
Controller state lock, so an individual response is consistent. A sequence of
pages is not a transaction: concurrent additions or removals may appear
according to their stable-ID ordering. `ListTasks` includes active tasks plus
the bounded terminal history; it is not a durable audit log.

`ListTasksRequest.active_compute_only` (field 3, default false) restricts
the list to nonterminal compute sessions. The filter runs before selecting
the page and before determining whether another matching record exists.
Use the same filter when continuing. `ListTasksResponse.active_compute_only`
(field 3) echoes the selection even for an empty page. Filtered clients
must check this flag before showing results from older Controllers.
Reading a page does not extend a compute acquisition claim or lease.

For the active compute view only, response fields 4 and 5 are optional
`controller_started_unix_ms` and `sample_elapsed_ms`. They use the
`GetComputePool` clock. Compare only increasing elapsed times with the
same start stamp, task, allocation and lease generation. Controllers
predating these fields still support the original rate-free display if
they echo the filter. The unfiltered task history does not emit them.

The Controller logs node registration, admission-health changes, task
submission and state changes, command acknowledgements, stale-node detection,
lease expiry, startup, and graceful shutdown. Periodic successful heartbeats
are deliberately not logged, keeping state-change diagnostics visible. Runtime
task-state events include the node, allocation ID, assigned CPU-core count,
memory bytes, compute-resource count, and status message. Runtime
processes use one DReX presentation with compact local time, a bracketed
severity, component, stable event name, and searchable key/value fields. A `›`
separates the component from the event and a `·` separates the event from its
fields. Each section uses one space rather than fixed-width padding. The console
intentionally omits the date, timezone, and source file so the operational
event remains prominent:

Remote control bytes and invalid UTF-8 are escaped before presentation. Each
rendered message is capped at 2 KiB and carries an explicit marker when
truncated.

```text
20:06:31.491 [INFO] controller › task.submitted · task=job-42 state=allocated placement=cpu-node-a
20:06:31.612 [WARN] controller › node.workload_unhealthy · node=cpu-node-b error=task isolation cleanup is blocked
```

Interactive terminals render INFO events in cyan, warnings in yellow, and
errors or fatal events in red. The bracketed severity uses the corresponding
priority color while the component and separators remain visually subdued.
Redirected logs contain no ANSI sequences, and `NO_COLOR` disables coloring
explicitly.

Routine informational output from bRPC is hidden so it does not interleave with
DReX events. Use `--verbose_brpc_logs` when diagnosing the transport itself;
bRPC warnings and errors remain visible by default.

## Process specification

Every submitted task includes a `ProcessSpec`. Explicit CPU requests use positive host CPU and memory
requirements. `argv` is passed as an argument
vector and is never parsed by a shell; its first element must be an absolute
executable path. `working_directory` must also be absolute. `environment` is an
explicit key/value overlay, and keys must be non-empty and contain neither `=`
nor NUL. Arguments, paths, keys, values, entry counts, and the combined process
description are bounded before a task enters Controller state. Stable task,
node, Agent-instance, compute-resource, profile, fabric, and network-channel
identifiers are limited to 255 encoded bytes. Advertised node endpoints are
limited to 1024 bytes. A node may publish at most 65,536 CPU cores and explicit
CPU IDs,
4,096 compute resources, and 4,096 network channels. A task may contain at most
64 compute requirements. Each resource or requirement may carry at most 64
labels; label keys are limited to 255 bytes and values to 1,024 bytes. Vendor
and model strings are limited to 255 and 1,024 bytes respectively. In addition
to these field and count limits, node inventory metadata has a 1-MiB cumulative
budget and task resource metadata has a 256-KiB cumulative budget.
At the RPC boundary, the Controller checks protobuf element counts and rejects
a node envelope above 4 MiB, a process envelope above 96 KiB, or a task-resource
envelope above 512 KiB before converting repeated fields and strings into domain
objects. The stricter domain budgets still apply after conversion.

The exact process description is part of task idempotency. Reusing a `task_id`
with different arguments, environment, working directory, or resource
requirements returns `ERROR_CODE_ALREADY_EXISTS`. A launch command carries a
snapshot of both the allocation and process description; lease renewal can
update the delivered deadline but cannot change the program.

These checks establish structure, not authorization or filesystem confinement.
The production executor must additionally restrict working directories and
executable paths to Agent policy.

## Node command pull

Device Agents obtain execution intent through `PollNodeCommands`; Clients do
not connect directly to device nodes. The RPC is a bounded unary long poll. A
request supplies the registered `node_id`, current `agent_instance_id`, a batch
limit from 1 through 16, and a wait of at most 30 seconds. Heartbeats remain a
separate RPC so a waiting command request cannot delay node health updates.

Each command has a stable `command_id` and a sequence that increases within one
node. Launch commands carry the complete allocation. If its lease is renewed
while queued, delivery uses the latest deadline. A launch at or after its exact
lease deadline is discarded and the task expires. Runtime compute-share and
cancellation commands use the same queue and wake a waiting poll. A share
command is delivered only while its allocation and update revision are still
current.

Delivery is at least once. Until `AckNodeCommand` succeeds, repeated polls
return the same command ID and sequence. An identical acknowledgement is
idempotent. Applying a launch moves the task to running; rejecting it fails the
task and releases its allocation. Canceling an allocated or running task first
moves it to `TASK_STATE_CANCELING` and retains the allocation. While cancellation
is pending, `RenewLease` returns `ERROR_CODE_FAILED_PRECONDITION` and leaves the
deadline unchanged. An applied Agent acknowledgement moves the task to
`TASK_STATE_CANCELED` and releases resources. A rejected cancellation remains
queued for retry. If the lease expires first, the task moves to
`TASK_STATE_EXPIRED` and releases resources.

Polls and acknowledgements from an Agent instance other than the current
node owner are fenced. Node takeover is rejected while the previous instance
still owns active allocations, so unacknowledged commands cannot be silently
transferred across Agent lifetimes.

The queue currently lives in Controller memory. The Agent command runtime can
poll and acknowledge it through a replaceable executor boundary; an Ack retry
reuses the cached execution result rather than launching twice. The production
`drex-agent` process enables command handling only after its process executor,
durable result outbox, and requested device backends have initialized. Cgroup
v2 delegation is required only for the CPU execution path.
Authentication must be added before exposure to an untrusted network; node and
instance IDs provide fencing, not identity proof.

## Compute resource semantics

A task requests CPU cores with host memory, non-CPU compute resource groups, or
both explicitly. Devices share a node for deployment but are requested,
accounted, and admitted independently. Built-in kinds are CPU, GPU, NPU, FPGA, DPU, and ASIC; a named
custom kind is available for future accelerators. Every group contains a kind,
a count of distinct physical resources, optional profile and minimum-tier
selectors, required capability labels, and per-resource memory, compute-unit,
and logical scheduling-share requirements. The v1 field retains the name
`utilization_percent` and accepts an integer from 1 through 100, but its
enforcement is backend-defined. Executable device inventory publishes the
active scheduling policy, granularity, sharing behavior, and isolation claims
as capability labels. XSched UP, for example, treats the value as a
work-conserving relative XQueue weight rather than an absolute utilization cap.

Every registered compute resource declares its vendor, model, stable profile
name, low/medium/high tier, capability labels, and capacity. Profiles describe
inventory and are not hard-coded product names in the scheduler.

An updated node may also advertise explicit `cpu_core_ids`. Their count must
match `cpu_core_count` and IDs must be unique. The Controller allocates directly
from that set, preserving non-contiguous Linux CPU numbering and delegated
cpusets. An older node that omits the additive field retains the legacy
contiguous `0..cpu_core_count-1` interpretation.

An allocation has these guarantees:

1. All resources belong to one healthy node.
2. CPU allocations contain concrete node-local core IDs.
3. Compute allocations contain concrete node-local resource IDs.
4. Node memory and every compute capacity dimension are checked before any
   accounting is changed.
5. Either the complete request is reserved or no resource is changed.

For processes the default placement policy is deterministic first-fit by
node ID and then compute resource ID. For primitive sessions the Controller
chooses a feasible node with the lowest fraction of reserved device weight,
breaking ties by occupied slot fraction, then the lowest qualifying tier
if a minimum was requested, then node ID. These are reservation
snapshots, not sampled device utilization. An idle device at the requested
tier wins immediately.
Pool-level selection is behind the DReX-owned
`PlacementPolicy` interface, so topology-aware and network-aware
policies can replace it without changing resource accounting. Feasible nodes
are offered sequentially as complete node and proposed-allocation snapshots;
the policy retains at most one selection and may stop the scan early. This is
separate from the Agent's node scheduling backend: XSched orders and preempts
device work only after the Controller has selected a node and issued an
allocation lease. Resource correctness remains in the Controller state layer
and does not depend on XSched.

## Compute pool snapshot

`GetComputePool` is an additive read-only v1 RPC. It returns one
Controller snapshot, grouped by built-in kind and reference flag. It
includes dedicated session devices with known primitive profiles and
pending demand for those profiles, not process inventory or custom kinds.
Native and CPU-reference devices cannot satisfy one another's requests.
For known session profiles, registration rejects contradictory
`simulated` and `hardware_backed` labels. A reference must be identified
as simulated and target FPGA, NPU, DPU or ASIC. Older native CPU and GPU
descriptors without these two labels remain valid.
Deploy the new Controller before using `drex capacity`; older Controllers
do not implement the RPC.

Each group counts registered devices and slots, healthy accepting devices
by tier, reserved slots and weight, and the greatest available weight on
a single suitable device. Availability accounts for host resources,
remaining slots, buffer capacity and support for sharing. These figures
are reservations, not hardware utilization or a promise of admission.
Pending counts, summed weight, highest minimum tier and highest priority
include requests still within their acquisition deadline even if the
shorter ordering claim has lapsed. Reading the snapshot refreshes neither.

Newer Controllers also set `ComputePoolGroup.completed_batches_total`
(15), `GetComputePoolResponse.controller_started_unix_ms` (2) and
`sample_elapsed_ms` (3). These optional fields allow an activity display
using just this RPC. Match by kind **and** reference flag. Subtract batch
counts and divide by the difference in monotonic elapsed milliseconds
converted to seconds. Do not display a rate after Controller restart,
missing fields, non-increasing timestamps, or decreasing totals. The
wall-clock start value is an epoch marker, not the interval clock.
Successful compute receipts count once, including completed short jobs.
The bounded per-kind counters survive release and terminal history pruning
but reset with the Controller. This measures completed batches, not
utilization, and is not comparable across arbitrary workloads.

`ComputePoolGroup.service` (field 16) adds four cumulative counters for
the same group and Controller lifetime. `timed_batches` counts completed
batches with a known timer; `compute_ns` sums their reported service.
`contention_samples` counts batches that reported contention explicitly,
including measured zeros, and `contended_ns` sums those durations.
Individual counters omitted from a present JSON service object are zero.
An absent service object is unknown.

For an interval of `dt_ms`, show `Δcompute_ns / (1000 * dt_ms)` ms/s
only if `Δtimed_batches == Δcompleted_batches_total`. Additionally
require `Δcontention_samples == Δcompleted_batches_total` and positive
service to compute `100 * Δcontended_ns / Δcompute_ns` percent. Reject
counter regressions. Old Agents lacking measurements affect the intervals
they contributed to, not future fully measured intervals. Contention time
is a subset of service, not wait time or overlap between hardware kernels.

## Compute progress

`TaskRecord.compute_progress` (field 7) is an additive v1 message present
only for compute sessions on updated Controllers. It is informational, not
billing or a lease extension. A successful Upload contributes its FP32
payload to `input_bytes`. Each successful Wait contributes one completed
batch; fused Search contributes one batch and its FP32 query bytes.
This counts one request even with multiple query columns. A padded
query in the last group contributes the same bytes as an ordinary one.
Fused Apply or Iterate contributes one batch and the variable input's FP32
bytes. Iteration includes all product slices but no intermediate input
charges.
A search using the legacy top-K path counts each tile Wait separately.
Failed operations are not counted; earlier successful uploads still count.
`compute_ns` and `slices` sum the Agent's execution metrics; an absent
`timer` means no timing available. A host clock, CUDA events and provider
device events are distinct timing sources. The Controller validates the
active allocation and generation again at accounting time. Totals remain
in the terminal task record for its normal in-memory retention period.
Older readers ignore this field and older Controllers omit it.

Optional `ComputeProgress.contended_ns` (6), from
`ExecutionMetrics.contended_ns` (4), is a subset of `compute_ns`: the sum
of slices selected when at least one other session was runnable on the
same dispatcher. This counts service time, not time blocked or simultaneous
kernel execution. Zero means no such competition; if any completed batch
lacks this information the total is absent, not estimated. To compare
two weights, subtract snapshots at both ends of each interval and account
for work still in flight: only completed batches have contributed.

Optional `ComputeProgress.macs` (7), from `ExecutionMetrics.macs` (5),
counts logical dense FP32 multiply-accumulates (MACs). For each completed
matrix product the Agent adds `rows * inner * columns` once, regardless of
dispatch granularity. Iteration includes every step. Search includes every
candidate/feature tile and every transmitted query, even padding. This
does not count sorting, normalization, uploads or the client's reduction.
It is neither a hardware instruction count nor a scheduling charge.
The Controller omits the total before the first receipt, on incomplete
coverage, or on cumulative uint64 overflow. These additive optional fields
require no negotiation: older components ignore or omit them. A new CLI
does not report missing counters as measured zeros.

## Runtime compute-share updates

`UpdateTaskComputeShare` changes one compute allocation's logical scheduling
share while its task is `TASK_STATE_RUNNING`. The requested value is an integer
from 1 through 100 and retains the backend-defined semantics advertised by the
node. A primitive session may target its single slot, including CPU,
if the Agent supports weighted sharing. For a process, an empty
`resource_id` selects its only non-CPU allocation; tasks with several
accelerator allocations must identify one explicitly. The RPC
does not modify CPU cores, memory, compute units, device ownership, or network
bandwidth.

The operation is asynchronous. A non-no-op request creates a monotonically
increasing update revision, returns `TASK_COMPUTE_SHARE_UPDATE_STATE_PENDING`,
and enqueues an allocation-fenced Agent command. The latest transition remains
visible in `TaskRecord.compute_share_update` with its previous and target
values, resource ID, state, and diagnostic. A request may include
`expected_revision` for optimistic concurrency; zero disables that check.
Only one revision may be pending per task. Repeating the same target while it
is pending is idempotent, while a conflicting request fails until the current
revision resolves. Requesting the already-applied value completes immediately
without an Agent command. If a competing revision replaces this one before
the reply snapshot, the RPC fails with `ERROR_CODE_FAILED_PRECONDITION`.
Inspect the latest task state; the original write may have been applied.
`drex share ID N --follow` checks the revision, running allocation and
actual weight via read-only polls without resending the write.

Controller accounting is conservative across the asynchronous boundary:

- an increase reserves its positive delta before the command can be delivered;
- an Agent rejection rolls that reservation back and preserves the allocation's
  previous value;
- a decrease keeps the previous reservation until an applied acknowledgement,
  then releases the delta;
- task completion, cancellation, or lease expiry supersedes a pending update
  and releases the allocation, including any pre-reserved increase, exactly
  once.

A request or Agent acknowledgement observed at or after the exact allocation
deadline expires the task in the same Controller critical section. The result
cannot commit a scheduling share after lease authority has ended merely because
the periodic expiry sweep has not run yet.

An applied acknowledgement commits the new value to the active allocation. A
rejected acknowledgement records `REJECTED` but does not fail or terminate the
running task. A late acknowledgement for a superseded allocation is
idempotently reconciled. These rules prevent two tasks from observing the same
logical capacity while the node-local runtime is converging.

## Network channel semantics

A node may advertise Ethernet, InfiniBand, RoCE, PCIe, CXL, or a named custom
channel. Every channel includes a stable ID, fabric ID, bandwidth capacity,
latency, and capability labels. A task may select a channel kind and fabric,
require labels such as RDMA support, reserve bandwidth, and set a maximum
latency.

Compute, node memory, CPU cores, and network bandwidth are checked and reserved
as one transaction. A terminal task or expired lease releases them together.
This first slice reserves a node-local channel; topology paths and multi-node
gang allocation are later layers rather than implied by the current model.

## Node health

Registration establishes a node inventory, a non-empty `agent_instance_id`, and
a positive heartbeat generation. `NodeRuntimeStatus` carries the dynamic
`accepts_tasks` capability and its health reason separately from inventory. An
Agent can therefore drain new placement through an ordinary heartbeat while
existing allocations remain accounted. The instance ID identifies one Agent
process lifetime; the generation is monotonic within that lifetime.
Registration from the current instance is idempotent, so a lost registration
response can be retried safely. Heartbeats with another instance ID or an older
generation are rejected. Registration and heartbeat workload diagnostics are
limited to 16 KiB before they enter Controller state. First-party Agents bound
locally produced health diagnostics before registration or heartbeat so an
internal error cannot make an otherwise valid status update fail validation.

A timeout sweep marks silent nodes stale, and stale nodes receive no new
allocations. A different Agent instance may take over the same stable `node_id`
only after the old node is stale and all active allocation leases have been
released or expired. The takeover atomically replaces the inventory and fences
late heartbeats from the old process. This prevents two processes from
alternately claiming one physical device node or silently discarding active
resource accounting.

### Compute admission control

`ComputeAdmission` applies only to a registered compute-only node. Set
`ComputeAdmissionRequest.node_id` to the stable node ID. Omit the optional
`drain` to observe, send true to hold new reservations or false to remove
the hold. The response captures the node and `idle` together under the
allocation lock. Idle means no outstanding reservations, not measured
device inactivity. It is possible for a held node to be both busy and
healthy. The hold does not change an existing lease.

`NodeRecord.compute_drain_requested` (field 10) is independent of the
Agent's own heartbeat admission. The effective `node.accepts_tasks` requires
the Agent to accept work **and** no operator hold. Placement also requires
healthy status. A hold persists across heartbeats and replacement of a
compute Agent with the same node ID. It is in-memory Controller state,
lost on Controller restart or reassignment to an ordinary process Agent.
Older Controllers do not support this RPC. There is no administrator
authentication: keep this control plane private to trusted operators.

### Orderly compute retirement

Only a dedicated compute Agent may send `HeartbeatRequest.retire_compute`
(field 5). The owning instance must first stop polling, stop accepting
commands, finish any executing slice and discard its sessions. It supplies
a newer heartbeat generation and `runtime_status.accepts_tasks=false`.
This is a final notification, **not** a request to drain a live Agent.
As with ordinary heartbeats, use only trusted Agents and clients.

The Controller atomically disables placement, fences the instance, and
returns all reservations on the node. Interrupted sessions fail, previously
accepted cancellations become canceled, and already-expired leases become
expired. Other nodes and pending requests are unaffected. A duplicate final
heartbeat of the same generation is idempotent until takeover. Earlier or
later ordinary heartbeats cannot reactivate a retired instance. A fresh
instance may immediately reclaim the node. `NodeRecord.compute_retired`
(field 9) distinguishes explicit shutdown from heartbeat loss. Both report
stale health for compatibility.

If the final heartbeat is lost, normal heartbeat and lease timeouts apply.
Older Controllers ignore the new field but process the admission change;
takeover still requires timeout and release or expiry. No such early release
is allowed for arbitrary processes or from silence alone.

### Physical device ownership

GPU UUIDs have one owner across all node IDs. The Controller checks `uuid`
labels and NVIDIA `gpu:GPU-...` resource IDs when registering a node and
when a stale node attempts to return. A stale owner retains its claim until
its active allocations end. A GPU compute Agent must provide an identity.
Legacy process-only inventories without UUIDs cannot be deduplicated by
local ordinal and must not share devices with another Agent.

One Controller stores independent records for every device-node `node_id`.
Heartbeating one device node never refreshes another, and Agents do not
communicate with each other. A Controller restart currently loses its in-memory
records; a surviving Agent detects `ERROR_CODE_NOT_FOUND` on heartbeat and
registers its complete inventory again. A compute Agent drops orphaned
buffers before re-registering on this explicit error, not on transient
connection failures. Allocation generations and compute operation IDs use
independent randomized starting points on each Controller start. They are
opaque, nonzero tokens, not durable counters. Old sessions cannot be resumed.

## Tasks and leases

The task lifecycle is:

```text
pending -> allocated -> running -> succeeded
    |          |          |-----> failed
    |          |          +-----> canceled
    |          |-----> succeeded / failed / canceled
    +-----> canceled

allocated / running ---- cancel request ----> canceling ---- Agent confirmation ----> canceled
allocated / running / canceling ---- lease timeout ----> expired
```

Every allocation carries a monotonically increasing generation. Agent state
reports and lease renewals must include that generation, preventing a delayed
message from an older allocation from mutating current state. Renewals only
extend an existing deadline; they never shorten it. The Agent lease runtime
renews running tasks before their deadline and applies the returned remaining
duration to its local monotonic clock.

Agent state reports also check the lease deadline while holding the controller
state lock. A report at or after the deadline expires the task even when the
periodic expiry sweep has not run yet, so correctness does not depend on sweep
frequency. Task-state and cancellation diagnostics are limited to 16 KiB, and
an oversized report is rejected before it can mutate task state.

An Agent may explicitly report `TASK_STATE_EXPIRED`. Before the Controller's
monotonic deadline it returns `ERROR_CODE_RETRY_LATER`, so the durable outbox
retains and retries the report. At or after the exact deadline it acknowledges
the result. A terminal result that loses a race with another authoritative
terminal state is returned successfully with disposition `SUPERSEDED` instead
of poisoning Agent health.

Succeeded, failed, canceled, and expired states release the allocation in the
same controller critical section as the state transition. The released
allocation is retained as the read-only task placement so later queries still
expose the execution node and assigned resources. Repeating the same terminal
report is idempotent and does not release capacity twice. A task in a terminal
state cannot move to a different state.

In-memory terminal task and completed command tombstones are bounded. A pending
node command protects its corresponding terminal task tombstone until the
command is acknowledged or discarded. Active allocations, pending tasks,
unacknowledged commands, and cancellation work are never evicted by these
history limits. Persistence remains a separate backend.

Compute session commands are useful only for their exact allocation.
Reconciliation discards pending launches, cancellations and share updates
when that allocation has ended, even if the Agent never polls again.
An acknowledgement already being processed remains protected. A missed
heartbeat alone does not end an allocation. Ordinary process commands
keep their existing retry and retention behavior.

The Agent-side `BrpcControllerClient` exposes `ReportTaskState` through a
strongly typed `TaskStateReport` and propagates the Controller's stable error
codes. `DurableTaskResultOutbox` places terminal results on local storage before
calling it, retries failures, and removes each result only after
acknowledgement.

The protobuf API retains its Unix-millisecond deadline for observation and adds
`Lease.remaining_duration_ms` for enforcement. The Controller and Agent each
apply that duration to their own monotonic clock, so host clock skew cannot
prematurely expire work.

## Protocol compatibility

`NodeRecord.compute_reservations` (field 8) is additive. Each entry is keyed
by the node-local resource ID and reports Controller-reserved memory, units
and share, including pending increases. Previously deployed Controllers omit
this field, which means unknown reservation state, not an idle device. The
read-only records are not part of the immutable node descriptor.

The [compute prototype](compute.md#protocol-and-compatibility) adds
`NodeDescriptor.compute_sessions_only` (10) and
`ProcessSpec.compute_session_digest` (4). The latter selects a non-process
task with empty argv, environment and working directory. The default is a
fixed lease and exclusive slot. Shared or client-refreshed sessions require
matching capabilities. Ordinary Agent `RenewLease` never extends a compute
session. Upgrade the Controller before enabling these tasks.

The package name `drex.control.v1` is part of the public compatibility surface.
Within v1:

- existing field numbers are never reused;
- compatible fields and RPCs may be added;
- removed fields are reserved by both number and name;
- a semantic or wire-incompatible redesign uses a new versioned package;
- request validation failures use stable DReX error codes at the bRPC boundary.

Generated protobuf sources remain in the build directory and are not committed.

The identifier, diagnostic, resource-count, label, and cumulative metadata
limits tighten previously unspecified validation without changing protobuf
wire encoding or field numbers. Existing normal-sized v1 messages remain
compatible; a peer that exceeded these limits must be updated because the
Controller now returns `ERROR_CODE_INVALID_ARGUMENT` before storing or acting
on the message. Serialized envelope checks are applied before protobuf data is
copied into Controller domain state.

The Agent runtime adds `agent_instance_id` as field 3 of `RegisterNodeRequest`
and `HeartbeatRequest`, and field 5 of `NodeRecord`. These are new field numbers
and therefore wire-compatible additions. They are required by the updated
server semantics: an older v1 Agent that omits them receives
`ERROR_CODE_INVALID_ARGUMENT` and must be upgraded. No existing field was
renumbered, removed, or reused.

`PollNodeCommands`, `AckNodeCommand`, their request/response messages, and
`NodeCommandResult` are additions to v1. They reuse no field number and are
wire-compatible with existing clients; older Agents simply do not call the new
RPCs.

`ProcessSpec`, `TaskSpec.process`, and `LaunchTaskCommand.process` are additive
wire fields. A process is mandatory for new submissions, so an older v1 Client
that omits `TaskSpec.process` receives `ERROR_CODE_INVALID_ARGUMENT` and must be
upgraded. Existing field numbers were not changed or reused.

`TASK_STATE_CANCELING` is appended as enum value 8. Existing values retain
their numbers. Clients must treat it as an active, non-terminal state and must
not assume a cancellation request releases resources immediately.

`NodeDescriptor.accepts_tasks` is added as field 7. Its protobuf default is
false, so an older Agent remains visible after registration but cannot receive
an allocation it will never pull. Updated Agents set it only after their task
execution runtime and local policy are configured. No existing field is
renumbered or reused.

`NodeDescriptor.cpu_core_ids` is added as field 8. Updated Agents populate it
with real online CPU IDs, restricted to the delegated execution cpuset. An
older Agent omits the field and keeps the contiguous-ID behavior, so the
addition is wire-compatible in that direction. Upgrade the Controller before
deploying updated Agents with non-contiguous CPU sets; an older Controller
ignores field 8 and cannot allocate those IDs correctly. No existing field is
renumbered or reused.

`NodeRuntimeStatus`, `Lease.remaining_duration_ms`,
`TaskStateReportDisposition`, and `ERROR_CODE_RETRY_LATER` are additive v1
changes. Older peers ignore the new message fields. Updated Agents use the
relative duration and dynamic heartbeat status; updated result producers treat
`RETRY_LATER` as retryable and successful `SUPERSEDED` reports as reconciled.

Device-independent execution adds `NodeDescriptor.execution_model_version = 9`,
`ComputeResourceStatus`, `NodeRuntimeStatus.compute_resources = 3`,
`NodeRecord.compute_resources = 7`, and Agent `GetStatusResponse.compute_resources = 12`.
Version 0 retains legacy node-wide admission and requires host CPU/memory for
placement. Version 1 requires a complete, unique status entry for every compute
resource on registration and every heartbeat. Unknown versions, missing entries,
and duplicate or unknown resource IDs are rejected without updating admission.
Runtime device status never changes inventory or existing allocation accounting.
Version 1 represents host CPU capacity with one aggregate CPU resource; nonzero
host CPU and memory capacity must be paired with that resource's status.
Node `accepts_tasks` remains a shared admission gate; placement additionally
requires each requested device to accept work.

**Upgrade the Controller first.** New Agents register drained, verify that the
Controller echoes version 1, and only then advertise admission on a heartbeat.
An old Controller discarding the field cannot activate the new Agent. New
Controllers continue accepting version 0 Agents but never place device-only
requests on them. All additions use new field numbers; no field is reused.

Host CPU cores and memory are now either both positive (CPU or explicitly
combined requests) or both zero with at least one non-CPU compute requirement.
Zero-host requests cannot include a CPU compute requirement. Empty and partial
host requests remain invalid. Existing explicit CPU-plus-GPU requests retain
their semantics. Old Clients can query new tasks but should not interpret zero
host limits as zero incidental host resource use. The new CLI defaults GPU
submissions to zero host reservations; explicitly set both host fields for a
combined task.

`UpdateTaskComputeShare`, `TaskComputeShareUpdate`, its state enum, the update
request/response and Agent command messages, `TaskRecord.compute_share_update =
6`, and `NodeCommand.update_compute_share = 12` are additive v1 changes. No
field number is reused. Controllers and Agents must be upgraded together before
the RPC is enabled: an older Agent does not understand the new command payload,
while older Clients simply do not call the new RPC and ignore the added task
field.

`ListNodes`, `ListTasks`, and their request and repeated-record response
messages are additive v1 RPCs. Pagination adds request fields `page_size = 1`
and `page_token = 2`, plus response field `next_page_token = 2`; no existing
field is renumbered or reused. The fields are wire-compatible. A client built
against the earlier empty request sends a zero page size and therefore receives
the first 32 records, but it ignores the continuation token. Such a client must
be upgraded to enumerate pools larger than one default page. Clients must also
feature-detect or upgrade before calling these methods on a Controller that
predates the list RPCs.
The 8-MiB serialized response budget can shorten a page independently of its
record-count limit. This does not change the wire schema; clients that already
follow `next_page_token` continue correctly.

Application failures use stable values from `drex.control.v1.ErrorCode` in
`brpc::Controller::ErrorCode()`. Clients must treat other values as bRPC or
operating-system transport failures and must not parse error text for control
flow.

## User Client behavior

`drex-client` is the first-party user entry point for this API. It connects only
to the Controller and implements `submit`, `nodes`, `get`, `tasks`, `share`,
`cancel`, and `wait`. Its automatic presentation uses an operator table on a
terminal and the complete protobuf JSON response when redirected.
`--output=table` and `--output=json` select either contract explicitly.
Application errors retain their numeric `drex.control.v1.ErrorCode` value on
standard error.

The `wait` command polls `GetTask` until the task succeeds, fails, is canceled,
or expires. Waiting is observational: it neither renews the allocation lease nor
connects to the selected Agent. The selected Agent owns renewal after launch.

## Current limitations

The controller process is not production-ready yet. State is lost on restart,
allocation IDs are local to one controller lifetime, and the default placement
policy has no topology-path or fairness scoring. Placement policies receive one
complete feasible node and proposed-allocation snapshot at a time. Registration
reconciles node inventory, but
running-task reconciliation and durable recovery are not implemented. Network
reservations are controller accounting and are not yet enforced by traffic
control or a fabric API. Authentication, high availability, persistence,
and production-grade Agent isolation remain later milestones. Node commands
and their acknowledgement history are lost on Controller restart. The opt-in
XSched CUDA UP adapter provides weighted command-queue scheduling but not GPU
compute, memory, or device-node isolation.
