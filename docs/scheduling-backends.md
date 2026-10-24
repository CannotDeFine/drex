# Node Scheduling Backends

## Responsibility boundary

DReX and XSched own different layers of scheduling:

| Component | Responsibility |
| --- | --- |
| DReX Controller | Node inventory, health, placement, allocation leases, resource accounting, and task lifecycle. |
| DReX Agent | Validate that work belongs to this node and an active allocation, launch and stop the process, and report task state. |
| XSched | Schedule and preempt XPU command queues created by processes on one device node. |

The Controller never calls XSched, creates an XQueue, or manipulates a device
runtime. It remains correct even when a node does not enable an XSched backend.
The Agent is the only DReX component allowed to translate a valid allocation
into node-local scheduling configuration.

## DReX backend interface

`agent/scheduling/scheduling_backend.h` defines the DReX-owned
`SchedulingBackend` interface. `NodeAllocationValidator` is bound to the
Agent's local inventory and is the only component that can construct its
preparation request. It checks the complete Controller allocation for the local
node ID, required task/allocation/lease identities, a positive lease generation,
a positive Controller-provided remaining lease duration, valid CPU cores and
host memory when explicitly requested, compute-resource identity/specification/capacity, and
network-channel identity and capacity. For compatibility with an older
Controller that omits the relative duration, it falls back to the Unix deadline.
The production executor applies the relative duration to its local monotonic
clock, so normal validation does not compare Controller and Agent wall clocks.
This keeps an expired, cross-node, unknown-resource, or structurally incomplete
request from reaching a node scheduler.

This is structural validation, not source authentication: any in-process
caller can construct a protobuf `Allocation` and ask the validator to inspect
it. Production commands already arrive through the Agent's outbound
Controller command-pull channel, and `LocalProcessExecutor` validates them again
immediately before launch. That channel does not yet authenticate the
Controller, so neither Controller nor Agent should be exposed to an untrusted
network.

The result is a structured process-launch configuration:

- environment variable assignments;
- library directories that `LocalProcessExecutor` prepends safely.

It is not a shell command and does not mutate the Agent process environment.
`LocalProcessExecutor` merges the configuration into a child environment
immediately before starting the workload. Backend values override task-provided
values, and prepended library paths are applied without changing the Agent
process environment.

After launch, the executor also binds the allocation to its workload process
group. Runtime scheduling changes remain structured backend calls; they do not
mutate a shell command or the Agent environment. Cancellation remains an Agent
process-lifecycle operation. Terminating the complete workload process group
also removes its XSched queues; the Controller then records the terminal task
state and releases the allocation exactly once and the executor forgets the
backend binding.

## XSched CUDA UP adapter

`XschedCudaUpBackend` implements the first backend using XSched's transparent
CUDA integration and utilization partition (`UP`) policy. It prepares:

- `XSCHED_SCHEDULER=GLB` for the node-local `xserver`;
- automatic XQueue creation;
- preemption level, launch threshold, and command batch size;
- a node-wide UP timeslice and an allocation-derived queue weight;
- `CUDA_VISIBLE_DEVICES` derived from the validated `gpu:<UUID>` allocation;
- the configured XSched library directory for CUDA interception.

XSched calls its node-server mode `GLB` because that server coordinates queues
from multiple processes. In DReX terminology it is still node-local: every
device node runs its own XSched service, while the DReX Controller owns the
resource pool across nodes.

DReX does not call `XQueueSubmit` directly. Hardware queue and XQueue handles
are created inside the workload process; the transparent shim lets XSched
observe the real CUDA queues there. For runtime weight changes, the Agent asks
the node-local xserver for its XQueue inventory, selects queues whose owner PID
is the workload root or belongs to its process group, and posts XSched's
utilization hint for those handles. XQueue identities never enter the public
DReX protocol or Controller state. DReX also overrides task-provided CUDA
visibility with the UUID in the Controller allocation.

The v1 protocol field named `utilization_percent` is a logical scheduling
share when this backend is active. Each transparent XQueue receives that value
as its UP weight. It is not a hard utilization ceiling: UP is work-conserving,
so a workload with weight 30 may use the whole GPU while no competing queue is
runnable; two runnable queues weighted 30 and 70 receive relative service in
approximately that ratio. A workload that creates several CUDA queues gives
each queue the same configured weight, because XSched UP operates at XQueue
granularity rather than process granularity.

`UpdateTaskComputeShare` changes this weight while a task is running. The
Controller sends a revisioned command to the owning Agent. The backend stores
the latest desired weight per allocation and applies it to every currently
observed XQueue. The health monitor repeats reconciliation, so CUDA queues
created after the command inherit the latest weight without another Client
request. Repeated revisions do not resend hints to queues that already
converged. A temporary inventory or hint failure leaves the Agent command
unacknowledged for retry and also participates in backend health and node
admission.

This convergence is intentionally soft and eventually consistent. Process
group membership is the ownership boundary available from the current XSched
HTTP inventory; descendants that deliberately escape that group are outside
the current trusted-workload model. UP remains work-conserving and does not
provide a hard instantaneous utilization cap.

The capability labels published with executable GPU inventory make this
boundary machine-readable. They identify the backend, `up` policy, node
scheduling domain, command-queue granularity, weighted and work-conserving
behavior, and explicitly set compute, memory, and device isolation to `false`.

## Dependency and deployment model

XSched remains an external runtime, not a mandatory DReX compile/link dependency. The
adapter uses DReX types and the stable environment contract, so standard DReX
builds do not need XSched headers or libraries. The optional pinned bootstrap,
runtime packaging, and foreground launcher are described in
[Node Deployment](node-deployment.md). A CUDA device node that enables
this backend must provide, either through that workflow or an external install:

1. an installed `libshimcuda.so` with both `libcuda.so` and `libcuda.so.1`
   resolving to that shim;
2. an absolute library-directory setting in Agent configuration;
3. a running node-local `xserver` reachable through a loopback HTTP address.

The pinned upstream server binds to all IPv4 interfaces even when DReX connects
through loopback. Restrict its unauthenticated HTTP endpoints with deployment
network policy; a loopback client address does not constrain server exposure.

The path is deployment configuration and is never hard-coded in DReX. The
adapter verifies the directory, shim and interception alias instead of trusting
an arbitrary absolute path. It also validates the allocation-derived share, UP
timeslice, preemption level, batching, and GPU resource type. The adapter uses
the DReX bRPC stack to query XSched's `GET /policy` and `GET /xqueues` HTTP
endpoints and post runtime utilization changes to `POST /hint`. It
requires the endpoint to use a loopback host because XSched's `GLB` scheduler
communicates with workloads through node-local IPC. The probe parses the JSON
response and requires policy `4`, XSched UP. Another active policy is rejected
because the allocation share would have different or no scheduling semantics.
It fails closed at Agent startup for invalid static configuration. Runtime
unavailability or a policy change instead starts or drains the Agent with
`accepts_tasks=false`, allowing the health monitor to restore admission without
restarting the Agent. DReX deliberately supports only node-server mode so
separately launched workloads share one scheduler.

UP scheduling is node-global in the paired XSched service. The current adapter
therefore enables execution only when the Agent discovers exactly one GPU and
accepts exactly one GPU in an allocation. This fail-closed restriction prevents
DReX from claiming independent per-device scheduling domains that the backend
does not expose. Supporting multiple GPUs requires isolated scheduler domains
or a DReX adapter for a policy with suitable per-process or per-device control.

## Current limit

The command channel carries a shell-free task specification, and the local
process executor applies validated scheduling preparation. The adapter,
validator, bRPC readiness probe, executor integration, and production Agent
composition are implemented and covered by CPU-side tests. The backend is
disabled by default. GPU-only mode requires NVIDIA discovery but no CPU cgroup.
When CPU execution is also configured, a GPU discovery or backend failure does
not disable the CPU path. Runtime readiness participates in device admission:
an unavailable backend drains GPU resources, and a launch racing with that transition
remains pending for retry instead of becoming a failed task. Health probes run
in a background monitor; heartbeat, status, and launch preparation consume one
cached readiness state and never wait for the XSched HTTP timeout. Once an
outage snapshot is published, a retryable launch does not prevent later
commands in the same delivery from being executed. Physical CUDA execution is
not accepted for a deployment until its operator has run the labelled provider
hardware suite and the end-to-end procedure in [GPU Acceptance](gpu-acceptance.md).
Those results are deployment evidence, not a claim made merely by building this
repository.

XSched UP preempts and schedules GPU command queues, but it does not partition
GPU memory, enforce an absolute compute limit, or isolate Linux device nodes.
Explicit CPU, host memory, and process-count limits remain cgroup-enforced;
GPU-only tasks have no DReX host-resource limits and use a managed process group
for cancellation, lease expiry, and normal shutdown. Trusted workloads must not
escape this group with `setsid` or `setpgid`. This is lifecycle control, not a
security boundary. GPU capacity
is Controller admission accounting plus soft queue scheduling. Device isolation
and authentication remain outside the current trusted-environment boundary.
A future process-granularity policy such as PUP must use a separate DReX-owned
adapter and capability declaration rather than silently changing this
backend's contract.
