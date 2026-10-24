# Agent API

## Scope

Each device node runs one `drex-agent`. It connects outbound to the global
Controller for registration and heartbeats and serves the node-local
`drex.agent.v1.AgentService` through bRPC. The current v1 Agent service is an
operational status API; it does not accept tasks or allocation authority.

The listen address and advertised address are intentionally separate. For
example:

```sh
./build/standard/agent/drex-agent \
  --controller_address=10.0.0.10:8070 \
  --node_id=device-node-a \
  --listen_address=0.0.0.0:8063 \
  --advertise_address=10.0.0.11:8063
```

`listen_address` is the local bind address. `advertise_address` is stored in
Controller inventory and identifies the node-local status endpoint for
operators and monitoring systems. It is not a task-delivery path: Clients never
contact it, and launch, runtime-share, and cancellation commands remain on the
Agent's outbound Controller connection.

## Opt-in execution

Task execution remains disabled by default. CPU execution requires an empty,
exclusively delegated cgroup v2 subtree with `cpuset`, `memory`, and `pids`
controllers. Delegating `cpu` additionally enables CPU-time utilization caps.
GPU-only execution uses XSched independently and does not require a cgroup.
For example, enable the CPU path with:

```sh
DREX_NODE_ROOT="$(pwd -P)/deploy/device-node-a"

./build/standard/agent/drex-agent \
  --controller_address=10.0.0.10:8070 \
  --node_id=device-node-a \
  --listen_address=0.0.0.0:8063 \
  --advertise_address=10.0.0.11:8063 \
  --enable_task_execution \
  --workspace_root="$DREX_NODE_ROOT/workspaces" \
  --executable_root="$DREX_NODE_ROOT/bin" \
  --state_directory="$DREX_NODE_ROOT/state" \
  --cgroup_root="${DREX_CGROUP_ROOT:?Set an exclusively delegated cgroup root}" \
  --task_pids_limit=256
```

Run these examples on the device host. Prepare the workspace and executable
directories under a writable `DREX_NODE_ROOT`; choose a different root per
Agent. `DREX_CGROUP_ROOT` must name an already delegated subtree, not an
ordinary directory created under the checkout.

The workspace and executable roots must be existing absolute directories. The
state directory is absolute and contains the exclusively locked,
restart-recoverable `task-results` outbox. The Agent pulls launch,
runtime-share, and cancellation commands from the Controller, executes
shell-free processes, persists terminal results, reports them until
acknowledged, and releases Controller capacity.

The cgroup root must be an existing absolute directory on a cgroup v2
filesystem. It must be exclusively delegated to this Agent, contain no
unrelated child cgroups, and allow the Agent to enable controllers, create task
children, configure their control files, and attach processes. Startup creates
and removes a probe cgroup and fails closed if any operation is unavailable.
Stale `drex-task-*` groups from a previous Agent process are killed and removed
before the node registers. With a configured GPU backend, a failed CPU probe
disables CPU admission without disabling an otherwise usable GPU path.

Without an explicit scheduling backend the Agent advertises only the discovered
online CPU IDs that also belong to the delegated cpuset, plus node memory.
Every task must reserve at least one CPU and a positive number of memory bytes.
It rejects accelerator or network allocations defensively if one reaches the
executor.

### Opt-in XSched CUDA UP backend

A GPU node can independently enable the DReX-owned XSched CUDA UP adapter. XSched
remains an optional external runtime, built separately or through the optional
DReX bootstrap and foreground launcher; it is not linked into first-party code.
The backend name is deliberately policy-specific; the former ambiguous
`xsched-cuda` configuration is rejected instead of silently selecting a policy.

```sh
DREX_NODE_ROOT="$(pwd -P)/deploy/gpu-node-a"

./build/standard/agent/drex-agent \
  --controller_address=10.0.0.10:8070 \
  --node_id=gpu-node-a \
  --listen_address=0.0.0.0:8063 \
  --advertise_address=10.0.0.21:8063 \
  --enable_task_execution \
  --workspace_root="$DREX_NODE_ROOT/workspaces" \
  --executable_root="$DREX_NODE_ROOT/bin" \
  --state_directory="$DREX_NODE_ROOT/state" \
  --scheduling_backend=xsched-cuda-up \
  --xsched_library_directory="${DREX_XSCHED_LIBRARY_DIRECTORY:?Set the XSched library directory}" \
  --xsched_server_address=127.0.0.1:50000 \
  --xsched_up_timeslice_us=5000
```

The library directory must contain `libshimcuda.so`; both `libcuda.so` and
`libcuda.so.1` must resolve to that shim. The server address must use
`127.0.0.1`, `localhost`, or `[::1]`: XSched's HTTP endpoint is only a
management surface, while `GLB` workload scheduling uses node-local IPC. The
Agent uses bRPC HTTP to query the read-only `GET /policy` endpoint before it
registers and periodically in a background health monitor. GPU launch
preparation, status, and heartbeat paths read cached readiness and never wait
for the XSched HTTP timeout. DReX requires the endpoint to report policy `4`,
XSched UP. Another policy would give the Controller's scheduling-share field
different or no enforcement semantics and is rejected. Invalid static
configuration or missing libraries prevents startup. No discovered GPU or more
than one visible GPU prevents GPU admission, while independently configured CPU
execution can remain available. An unavailable service, policy change, or
invalid runtime response drains GPU admission; the background monitor restores
it after XSched recovers. Add `--cgroup_root` to the GPU example only when also
offering CPU or explicitly combined allocations.

DReX requires node-server mode because Controller scheduling-share accounting
may share one GPU between multiple workload processes. Process-local XSched
mode is not supported. The current UP adapter accepts exactly one discovered
GPU per Agent and one GPU per allocation because the paired service exposes a
node-global scheduling domain. Pure CPU allocations bypass the CUDA backend
even when it is enabled. GPU allocations receive the validated XSched
environment and interception library path without a shell or mutation of the
Agent process environment. The backend also overrides `CUDA_VISIBLE_DEVICES`
with the UUID from the validated Controller allocation so a normal CUDA
workload selects that device. This is launch configuration, not protection
against a malicious process that opens host device nodes directly.

For this backend, the protocol's `utilization_percent` value is a relative UP
queue weight from 1 through 100. It is work-conserving rather than a hard usage
cap: a sole runnable queue may use the whole device, while competing queues
receive service in proportion to their weights. Every CUDA queue created by a
workload receives the same weight, so a multi-stream process can own several
weighted XQueues. `--xsched_up_timeslice_us` configures the common node-wide UP
timeslice and must be between 100 and 100000 microseconds.

For a running allocation, the Controller may deliver a revisioned
`UpdateTaskComputeShareCommand`. The local executor validates the task,
allocation, lease generation, resource ID, revision, and requested share before
calling the backend. The XSched adapter queries `GET /xqueues`, applies
utilization hints through `POST /hint` to queues owned by the workload process
group, and remembers the desired share. Periodic health checks reconcile CUDA
queues created after the command. Identical revisions are idempotent; stale or
conflicting revisions are rejected. A post-launch backend tracking exception
does not misreport an already-running process as unstarted; tracking is retried
in the background and share commands remain retryable until it recovers.
Backend cleanup is likewise retried without terminating process reaping. A
temporary xserver error returns a retryable result, so the command is not
acknowledged as complete. A share command at or after the local lease deadline
is rejected without calling XSched.

If XSched becomes unavailable after registration, or queue reconciliation
fails, the next health update drains GPU admission. A GPU launch or
runtime-share command is left unacknowledged and retried after the
configured retry interval; it does not move the task to a terminal failed state
or block later independent commands, including task cancellation. Admission
recovers automatically after the policy and queue endpoints become healthy
again.

For CPU or explicitly combined allocations, the task cgroup applies assigned
CPUs through `cpuset.cpus`, copies the delegated
NUMA memory-node set, writes `memory.max`, disables task swap, enables group OOM
handling, and applies the configured `pids.max`. The direct child joins through
a pre-opened `cgroup.procs` file before `execve`, closing the launch-time race.
On normal exit, cancellation, lease expiry, or Agent shutdown, the Agent kills
remaining descendants and does not report a terminal result until the cgroup is
empty and removed.
If cgroup cleanup fails, the executor withholds its terminal report and blocks
new CPU-path admission. The device health state is published in the next
heartbeat without changing inventory; GPU-only admission remains independent
while existing allocations remain accounted. Cleanup is retried;
successful removal restores admission and publishes the original process
result.

GPU-only allocations reserve no host CPU or host memory and do not create a
task cgroup. The executor retains the exited leader as a waitable zombie,
terminates remaining members of its process group, and waits for them to stop
before releasing the allocation. This prevents process-group ID reuse during
cleanup, but trusted workloads must not escape the group with `setsid` or
`setpgid`. A failed process-group cleanup withholds terminal reporting and
drains GPU admission. GPU-only host overhead remains unrestricted.

The task lease runtime observes running allocations independently of command
polling. It renews leases before their deadline through the Controller client
and updates the executor with a relative duration applied to the Agent's local
monotonic clock. Failed renewals are retried without extending the local
deadline speculatively and temporarily drain new task admission.

The lease loop and command executor expose these operational timing flags:

| Flag | Default | Constraint |
| --- | ---: | --- |
| `--retry_interval_ms` | 1000 | Positive delay between failed Controller calls. |
| `--command_poll_timeout_ms` | 1000 | From 0 through 30000 milliseconds. |
| `--process_termination_grace_ms` | 1000 | Positive grace period before `SIGKILL`. |
| `--lease_check_interval_ms` | 1000 | Positive interval between local lease checks. |
| `--lease_renew_before_ms` | 10000 | Positive renewal threshold. |
| `--lease_renewal_duration_ms` | 30000 | Must be greater than `lease_renew_before_ms`. |
| `--xsched_probe_timeout_ms` | 1000 | From 1 through 30000 milliseconds. |
| `--xsched_health_check_interval_ms` | 1000 | From 1 through 30000 milliseconds. |
| `--xsched_up_timeslice_us` | 5000 | From 100 through 100000 microseconds. |

`--cpu_profile` and `--gpu_profile` label discovered inventory; they do not
infer performance tiers or enable an execution backend.

This is resource enforcement, not yet an untrusted multi-tenant sandbox. CPU
and memory limits are enforced by cgroup v2. XSched UP provides preemptive,
weighted command-queue scheduling, but no absolute GPU compute limit, GPU
memory partition, or Linux device-node isolation. Tasks
still share the Agent's operating-system credentials and host namespaces;
filesystem namespace confinement, credential separation, seccomp, output
capture, authentication, device-node isolation, and Controller persistence
remain absent.

When execution is disabled, the Agent may still report discovered accelerator
and network inventory for inspection, but registers `accepts_tasks=false`.
Controller placement skips that node, preventing a status-only Agent from
holding an allocation it will never pull. Its workload health reason explicitly
reports that task execution is disabled, so pool status does not show an
unexplained drained node.

Agent logs use the same compact time, severity, component, event name, and
key/value format as the Controller. Interactive terminals color semantic
fields; redirected output and `NO_COLOR` remain free of ANSI sequences. Routine
bRPC informational messages are hidden; `--verbose_brpc_logs` restores them for
transport debugging while bRPC warnings and errors remain visible by default.

## Status semantics

`GetStatus` returns the stable node ID, the current Agent process instance ID,
the last acknowledged heartbeat generation, and the current Controller
connection state:

- `STARTING`: the runtime has not completed its first Controller call;
- `REGISTERED`: the latest registration or heartbeat succeeded;
- `RETRYING`: the latest Controller call failed and will be retried;
- `STOPPED`: the runtime has stopped.

The response also reports `accepts_tasks`, `workload_health_error`, active task
leases, pending and rejected task-result counts, and per-device
`compute_resources` status entries (`resource_id`, `accepts_tasks`, and
`health_error`). Scheduling-backend outages and cleanup failures drain only
their device path. Outbox rejection and lease renewal failures drain the shared
node admission gate. If no device remains usable, node admission is also false.
The Agent publishes a complete device snapshot on every registration and
heartbeat using execution-model version 1. Stable node and Agent-instance identifiers are limited to 255
encoded bytes, and a published workload-health diagnostic is limited to 16 KiB
by both the Agent producer and Controller boundary. When several local health
sources are combined, the Agent truncates the final diagnostic with an explicit
marker before registration or heartbeat. The Agent rejects an invalid
configured node identifier, advertised endpoint, or device profile before
starting its registration loop. Published inventory is also subject to the
Controller's per-field, element-count, and 1-MiB cumulative metadata limits.

When state is `RETRYING`, `last_error_code` and `last_error` describe the latest
failure. A DReX Controller application error uses a stable
`drex.control.v1.ErrorCode`; other values may be bRPC or operating-system
transport errors. Callers must not parse error text for control flow.

## Protocol compatibility and security

`drex.agent.v1` is a versioned protobuf package. Within v1, field numbers and
enum values are never reused; an incompatible redesign requires a new package
version. `GetStatusResponse` fields 7 through 11 (`accepts_tasks`, workload
health, pending and rejected result counts, and active task leases) are
additive. Older readers ignore them, and older Agent responses leave their
protobuf defaults. Field 12 (`compute_resources`) is also additive and uses
`drex.control.v1.ComputeResourceStatus`. Upgrade the Controller first: a new
Agent registers drained and requires the Controller to acknowledge execution
model 1 before enabling admission. A version 0 Agent retains legacy node-wide
admission; the Controller does not place device-only tasks on it.
Generated protobuf files remain build artifacts and are not
committed.

The current service has no authentication or authorization. `GetStatus` also
exposes operational error text, so the endpoint must remain on a trusted
resource-pool network. Task commands travel only through the outbound
Controller channel and are bound to the node, Agent instance, allocation, and
lease, but transport authentication is still required before untrusted use.
