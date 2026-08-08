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
`SchedulingBackend` interface. A preparation request is bound to a task ID,
allocation ID, positive lease generation, and concrete compute-resource IDs.
This keeps an unleased or incomplete request from reaching a node scheduler.

The result is a structured process-launch configuration:

- environment variable assignments;
- library directories that the future executor must prepend safely.

It is not a shell command and does not mutate the Agent process environment.
The execution layer will merge the configuration into a child environment
immediately before starting the workload.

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

1. an installed XSched CUDA shim and supporting libraries;
2. an absolute library-directory setting in Agent configuration;
3. a running node-local `xserver` when node-server mode is selected.

The path is deployment configuration and is never hard-coded in DReX. The
adapter validates priorities, utilization, preemption level, batching, lease
identity, and GPU resource type before producing a launch configuration.

## Current limit

This change establishes and tests the adapter boundary; the Agent does not yet
receive executable task specifications or launch workload processes. The next
runtime slice will apply this preparation through the Agent executor after
allocation and lease validation. Additional XSched platform adapters should
implement the same DReX interface without changing the Controller.
