# Local Process Executor

## Responsibility

`LocalProcessExecutor` is the node-local implementation boundary behind
`NodeCommandExecutor`. It accepts only Controller launch, runtime compute-share,
and cancellation commands that have already crossed the Agent command-pull
channel. It never builds or invokes a shell command.

Before launch it:

1. revalidates the allocation against the Agent's current node inventory and
   the Controller-provided remaining lease duration;
2. validates the process argument vector and environment independently of the
   Controller;
3. resolves the workspace, working directory, executable, and allowed
   executable roots through canonical filesystem paths;
4. rejects a working directory outside the configured workspace root or an
   executable outside every configured executable root;
5. asks the optional DReX scheduling backend for its launch environment and
   prepended library paths;
6. for CPU or explicitly combined allocations, asks the required task isolator
   to create CPU, memory, and process limits for the concrete allocation.

The child environment starts from the Agent environment. Task values override
inherited values, and scheduling-backend values override task values so a task
cannot silently replace allocation-derived scheduler settings.

After a scheduled child starts, the executor records its PID and assigned
compute resources with the backend. A runtime share command must match the
active task, allocation, lease generation, and assigned resource. Positive
revisions are monotonic; replaying an identical revision succeeds without a
second backend call, while stale or conflicting values fail closed. The
backend call occurs outside the executor state lock so a slow node scheduler
does not block process reaping. A command at or after the local lease deadline
is rejected before the backend call. If post-launch runtime tracking throws,
the child remains correctly recorded as running, the reaper retries tracking,
and share updates remain retryable until tracking recovers. Tracking removal is
attempted only after process and cgroup cleanup completes; backend exceptions
are contained and retried without terminating the reaper thread.

## Process lifecycle

The executor uses `fork` followed directly by `execve`; the child performs no
shell expansion. Each allocation starts in a separate process group. Launch is
idempotent by allocation ID, lease generation, task ID, and a canonical process
fingerprint. A duplicate delivery returns the original applied result and does
not fork another child, including after the original lease deadline.
The launch-time CPU-utilization setting is also part of duplicate detection.

The production CPU composition requires `CgroupV2TaskIsolator`. It creates one
encoded, non-traversable child name per allocation beneath an exclusively
delegated root. The group receives the allocation's concrete CPU IDs through
`cpuset.cpus`, the delegated NUMA memory set, `memory.max`, `memory.swap.max=0`,
`memory.oom.group=1`, and the Agent's `pids.max` policy. A CPU task without both
an assigned CPU and positive memory reservation is rejected.

When the delegated root additionally exposes the `cpu` controller, startup
enables and probes `cpu.max` and publishes the CPU-utilization capability.
Explicit percentages use `cpu.max = allocated_cpu_count * percent * 1000`
with a 100,000-microsecond period. The limit is written before `fork` and
applies to the task's aggregate CPU time. Zero preserves the previous uncapped
quota within the allocated CPU set. Roots without the `cpu` controller still
support legacy full-core tasks; fractional utilization fails closed. A failed
quota write rejects launch and cleans the incomplete cgroup.

The cgroup is completely configured before `fork`. The child writes itself to a
pre-opened `cgroup.procs` descriptor before changing directory or calling
`execve`, so user code cannot execute outside its resource limits. No
user-controlled allocation ID is used directly as a filesystem path.

Cancellation sends `SIGTERM` to the complete process group, waits for the
configured grace period, and escalates to `SIGKILL`. Repeated cancellation of a
stopped or absent allocation succeeds. A reaper thread collects every child and
emits one structured `ProcessExitEvent`. The relative duration is applied to a
local monotonic clock and may be extended only by an acknowledged Controller
renewal. At the exact local lease deadline the executor uses `SIGKILL`,
classifies the exit as lease expiry, and prevents work from continuing under an
expired allocation.

Process-group signals provide graceful cancellation. For CPU allocations, final
cleanup additionally uses `cgroup.kill`, covering descendants that changed process group or session.
The task terminal event is withheld while `cgroup.events` remains populated;
the task group must become empty and be removed first. Any cleanup failure
withholds the terminal event and blocks later CPU-path launches, so Controller
capacity is not released as though cleanup succeeded. Cleanup is retried until
it succeeds. Startup removes stale DReX task groups left by an earlier Agent
process.

GPU-only allocations reserve no host CPU or memory and do not require a task
isolator. They still use a distinct process group. The executor observes leader
exit with `waitid(..., WNOWAIT)`, kills remaining group members, and withholds
the terminal event until no live member remains. A member whose main thread
has exited stays live until its last thread exits, because those threads can
still hold device files. The executor reaps the leader only
after cleanup, preventing PID/process-group reuse. Cleanup failures drain the
accelerator path independently. This is not cgroup-equivalent containment:
trusted workloads must not escape their group with `setsid` or `setpgid`, and
incidental host CPU, memory, and process counts are not capped.

## Current boundary

The executor applies environment produced by any `SchedulingBackend`, including
the XSched CUDA UP adapter. Exit observers can reject an event handoff and
receive it again while the executor remains active. `DurableTaskResultOutbox`
uses that contract to accept events only after local persistence. The opt-in
`drex-agent` composition rejects compute allocations beyond CPU unless the
XSched CUDA UP backend is explicitly configured. Pure CPU allocations bypass
that backend. A permanent GPU launch validation error is acknowledged as
rejected, while temporary XSched unavailability leaves the launch command
unacknowledged for redelivery. Runtime share updates use the same retry behavior
when XSched is temporarily unavailable. Unenforced network allocations are
always rejected.

The cgroup v2 implementation is covered by an unprivileged filesystem-adapter
test; deployment startup performs the real kernel capability probe. Physical
GPU evidence must be collected through the documented acceptance procedure and
independent experiments on each deployment. XSched UP supplies work-conserving
command-queue weights, not GPU compute or memory isolation. Process credential
separation, filesystem namespaces, seccomp, device-node isolation, output
capture, workspace provisioning, and authentication are not implemented. A
workload maliciously exercising the Agent's own
privileges is therefore outside the threat model; this resource boundary must
not yet be presented as an untrusted multi-tenant sandbox.
