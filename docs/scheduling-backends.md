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

- `XSCHED_SCHEDULER=GLB` for the node-local `xserver`, or `LCL` for a scheduler
  private to the workload process;
- automatic XQueue creation;
- preemption level, launch threshold, and command batch size;
- priority and utilization hints;
- the configured XSched library directory for CUDA interception.

XSched calls its node-server mode `GLB` because that server coordinates queues
from multiple processes. In DReX terminology it is still node-local: every
device node runs its own XSched service, while the DReX Controller owns the
resource pool across nodes.

DReX does not call `XQueueSubmit` directly. Hardware queue and XQueue handles
are created inside the workload process, so direct calls from the Agent would
cross process ownership and bind DReX to platform-specific XSched internals.
The transparent shim lets XSched observe the real CUDA queues in their owning
process instead.

## Dependency and deployment model

XSched remains an external runtime, not a DReX source or build dependency. The
adapter uses DReX types and the stable environment contract, so standard DReX
builds do not need XSched headers or libraries. A CUDA device node that enables
this backend must separately provide:

1. an installed `libshimcuda.so` and a `libcuda.so` or `libcuda.so.1` alias
   that resolves to that shim;
2. an absolute library-directory setting in Agent configuration;
3. a running node-local `xserver` and a DReX readiness probe when node-server
   mode is selected.

The path is deployment configuration and is never hard-coded in DReX. The
adapter verifies the directory, shim and interception alias instead of trusting
an arbitrary absolute path. It also validates priorities, allocation-derived
utilization, preemption level, batching, and GPU resource type. Node-server mode
fails closed when no readiness probe exists or the probe reports an unavailable
`xserver`.

## Current limit

The command channel carries a shell-free task specification, and the local
process executor applies validated scheduling preparation. The adapter,
validator, readiness-probe interface, and executor integration are implemented
and tested, but the production `drex-agent` composition is currently CPU-only:
it does not construct an `XschedCudaBackend`, advertise GPU execution capacity,
or provide a concrete `xserver` probe. Terminal-state reporting is available;
remaining production wiring also requires GPU device isolation and Controller
authentication. Additional XSched platform adapters should implement the same
DReX interface without changing the Controller.
