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

Task execution remains disabled by default. A trusted deployment enables the
complete outbound command loop only after its service manager delegates an
empty cgroup v2 subtree with `cpuset`, `memory`, and `pids` controllers:

```sh
./build/standard/agent/drex-agent \
  --controller_address=10.0.0.10:8070 \
  --node_id=device-node-a \
  --listen_address=0.0.0.0:8063 \
  --advertise_address=10.0.0.11:8063 \
  --enable_task_execution \
  --workspace_root=/srv/drex/workspaces \
  --executable_root=/srv/drex/bin \
  --state_directory=/var/lib/drex \
  --cgroup_root=/sys/fs/cgroup/drex-agent \
  --task_pids_limit=256
```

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
before the node registers.

Without an explicit scheduling backend the Agent advertises only the discovered
online CPU IDs that also belong to the delegated cpuset, plus node memory.
Every task must reserve at least one CPU and a positive number of memory bytes.
It rejects accelerator or network allocations defensively if one reaches the
executor.

### Opt-in XSched CUDA UP backend

A GPU node can additionally enable the DReX-owned XSched CUDA UP adapter. XSched
is installed and operated separately; it is not a DReX build dependency.
The backend name is deliberately policy-specific; the former ambiguous
`xsched-cuda` configuration is rejected instead of silently selecting a policy.

```sh
./build/standard/agent/drex-agent \
  --controller_address=10.0.0.10:8070 \
  --node_id=gpu-node-a \
  --listen_address=0.0.0.0:8063 \
  --advertise_address=10.0.0.21:8063 \
  --enable_task_execution \
  --workspace_root=/srv/drex/workspaces \
  --executable_root=/srv/drex/bin \
  --state_directory=/var/lib/drex \
  --cgroup_root=/sys/fs/cgroup/drex-agent \
  --scheduling_backend=xsched-cuda-up \
  --xsched_library_directory=/opt/xsched/lib \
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
configuration, missing libraries, no GPU, or more than one discovered GPU
prevents execution admission. An unavailable service, policy change, or invalid
runtime response registers or drains the node with
`accepts_tasks=false`; the background monitor restores admission after XSched
recovers.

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
fails, the next health update drains the node. Once that outage is published, a
launch or runtime-share command is left unacknowledged and retried after the
configured retry interval; it does not move the task to a terminal failed state
or block later independent commands, including task cancellation. Admission
recovers automatically after the policy and queue endpoints become healthy
again.

The task cgroup applies assigned CPUs through `cpuset.cpus`, copies the delegated
NUMA memory-node set, writes `memory.max`, disables task swap, enables group OOM
handling, and applies the configured `pids.max`. The direct child joins through
a pre-opened `cgroup.procs` file before `execve`, closing the launch-time race.
On normal exit, cancellation, lease expiry, or Agent shutdown, the Agent kills
remaining descendants and does not report a terminal result until the cgroup is
empty and removed.
If cgroup cleanup fails, the executor withholds its terminal report and blocks
new task admission. The aggregated health state is published in the next
heartbeat without changing inventory, so the Controller immediately drains the
node while existing allocations remain accounted. Cleanup is retried;
successful removal restores admission and publishes the original process
result.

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
leases, and pending and rejected task-result counts. Scheduling-backend outage,
outbox rejection, lease renewal failure, or unresolved isolation cleanup makes
`accepts_tasks=false` locally and publishes the same state to the Controller
heartbeat. Stable node and Agent-instance identifiers are limited to 255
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
protobuf defaults. Generated protobuf files remain build artifacts and are not
committed.

The current service has no authentication or authorization. `GetStatus` also
exposes operational error text, so the endpoint must remain on a trusted
resource-pool network. Task commands travel only through the outbound
Controller channel and are bound to the node, Agent instance, allocation, and
lease, but transport authentication is still required before untrusted use.
