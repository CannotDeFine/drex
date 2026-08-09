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
node memory, compute-resource identity/specification/capacity, and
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

Cancellation remains an Agent process-lifecycle operation. Terminating the
complete workload process group also removes its XSched queues; the Controller
then records the terminal task state and releases the allocation exactly once.

## Transparent CUDA adapter

`XschedCudaBackend` implements the first backend using XSched's documented
transparent CUDA integration. It prepares:

- `XSCHED_SCHEDULER=GLB` for the node-local `xserver`;
- automatic XQueue creation;
- preemption level, launch threshold, and command batch size;
- priority and utilization hints;
- `CUDA_VISIBLE_DEVICES` derived from the validated `gpu:<UUID>` allocation;
- the configured XSched library directory for CUDA interception.

XSched calls its node-server mode `GLB` because that server coordinates queues
from multiple processes. In DReX terminology it is still node-local: every
device node runs its own XSched service, while the DReX Controller owns the
resource pool across nodes.

DReX does not call `XQueueSubmit` directly. Hardware queue and XQueue handles
are created inside the workload process, so direct calls from the Agent would
cross process ownership and bind DReX to platform-specific XSched internals.
The transparent shim lets XSched observe the real CUDA queues in their owning
process instead. DReX overrides task-provided CUDA visibility with the UUIDs in
the Controller allocation, preserving allocation identity on multi-GPU nodes.

## Dependency and deployment model

XSched remains an external runtime, not a DReX source or build dependency. The
adapter uses DReX types and the stable environment contract, so standard DReX
builds do not need XSched headers or libraries. A CUDA device node that enables
this backend must separately provide:

1. an installed `libshimcuda.so` with both `libcuda.so` and `libcuda.so.1`
   resolving to that shim;
2. an absolute library-directory setting in Agent configuration;
3. a running node-local `xserver` exposed through a loopback HTTP address.

The path is deployment configuration and is never hard-coded in DReX. The
adapter verifies the directory, shim and interception alias instead of trusting
an arbitrary absolute path. It also validates priorities, allocation-derived
utilization, preemption level, batching, and GPU resource type. The adapter uses
the DReX bRPC stack to query XSched's read-only `GET /policy` HTTP endpoint. It
requires the endpoint to use a loopback host because XSched's `GLB` scheduler
communicates with workloads through node-local IPC. The probe parses the JSON
response and requires a positive integral policy value. It fails closed at
Agent startup for invalid static configuration and accepts only the policy
values `1` through `11` exposed by the paired XSched interface. Runtime
unavailability instead starts or drains the Agent with `accepts_tasks=false`,
allowing the health monitor to restore admission without restarting the Agent.
Supporting a later XSched policy requires an explicit compatibility update in
DReX. DReX deliberately supports only node-server mode so separately launched
workloads share one scheduler.

## Current limit

The command channel carries a shell-free task specification, and the local
process executor applies validated scheduling preparation. The adapter,
validator, bRPC readiness probe, executor integration, and production Agent
composition are implemented and covered by CPU-side tests. The backend is
disabled by default. Enabling it makes NVIDIA discovery required and advertises
CPU and GPU inventory after static configuration checks pass. Runtime readiness
participates in Agent admission: an unavailable backend starts or drains the
node with `accepts_tasks=false`, and a launch racing with that transition
remains pending for retry instead of becoming a failed task. Health probes run
in a background monitor; heartbeat, status, and launch preparation consume one
cached readiness state and never wait for the XSched HTTP timeout. Once an
outage snapshot is published, a retryable launch does not prevent later
commands in the same delivery from being executed. Physical CUDA execution has
not yet been accepted on hardware.

XSched schedules GPU command queues but does not isolate Linux device nodes.
Device isolation and authentication remain outside the current trusted-
environment boundary. Additional XSched platform adapters should implement the
same DReX interface without changing the Controller.
