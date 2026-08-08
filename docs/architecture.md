# DReX Architecture

## Mission

DReX is an independently implemented heterogeneous resource management and
remote execution system. It owns resource discovery, admission, allocation,
execution, accounting, and task lifecycle. Device schedulers such as XSched are
optional backends rather than sources of DReX control-plane state.

bRPC is the sole RPC transport for DReX first-party services. Protocol
definitions continue to use protobuf messages and generic services, while
transport behavior, errors, clients, and servers remain bRPC-native.

## Runtime components

```text
drex-client
    |
    v
drex-controller  <---- heartbeats and task state ----  drex-agent
    |                                                  |
    +---- allocation and lease ----------------------->+---- process/cgroup
                                                       +---- device binding
                                                       +---- XSched adapter
```

### Controller

The controller owns cluster-wide state:

- node membership and health;
- compute-resource and network-channel inventory and allocatable capacity;
- task admission and placement;
- allocation leases and resource accounting;
- task state transitions and failure recovery.

The controller must not manipulate a worker's local cgroups or device runtime.
It records desired allocation and delegates enforcement to the agent.

### Agent

One agent will run on each worker node. The current implementation provides the
resource-provider and atomic-inventory foundation; the service process and
execution runtime are the next runtime slice. The agent owns node-local
behavior:

- compute-provider and network-channel discovery with periodic heartbeats;
- allocation-token validation;
- workspace upload and lifecycle;
- process creation, cancellation, and output streaming;
- CPU affinity, cgroup, memory, and device enforcement;
- allocated network-channel configuration and bandwidth enforcement;
- optional scheduling-backend integration.

### Client

Clients submit declarative task and resource requirements to the controller.
They do not choose a worker, mutate controller accounting directly, or rely on
machine-specific paths.

### Scheduling adapters

An adapter translates DReX allocation intent into a node-local scheduling
backend. The XSched adapter may configure task environment and send supported
hints, but DReX remains correct when the adapter is disabled.

## Core data model

The control plane uses DReX-owned, versioned types:

- `Node`: identity, endpoint, health, and heartbeat generation;
- `ComputeResource`: stable node-local identity, built-in or custom kind,
  model, profile, tier, capabilities, and capacity;
- `NetworkChannel`: stable node-local identity, transport kind, fabric,
  bandwidth, latency, and capabilities;
- `Task`: requested work and lifecycle state;
- `Allocation`: assigned node, compute resource IDs, CPU cores, memory,
  network channel, bandwidth, and utilization;
- `Lease`: allocation ownership, generation, and expiry.

An agent must receive the complete allocation, including assigned compute
resource and network-channel IDs. Selecting only a node is insufficient because
it cannot enforce the resource decision.

Built-in compute kinds are CPU, GPU, NPU, FPGA, DPU, and ASIC. A named custom
kind preserves extensibility without weakening validation for the built-in
set. Resource profiles are inventory data rather than hard-coded product
models, and every profile declares a low, medium, or high tier.

## Required invariants

1. A successful allocation is released exactly once or expires by lease.
2. Controller accounting changes and allocation generations are monotonic.
3. An agent starts work only for a valid allocation issued to that node.
4. Assigned compute, CPU, and network resources are applied before user code
   executes.
5. Task cancellation terminates the complete process group.
6. User-provided paths never escape the agent workspace.
7. External scheduler failures do not silently corrupt DReX accounting.

## Source layout

The production source tree contains only implemented components of the target
architecture. Hardware experiments remain isolated from runtime code:

```text
controller/   domain state, placement, leases, and the bRPC service
agent/        provider interfaces and atomic resource inventory
common/       small shared domain types and utilities
proto/        versioned DReX public RPC contracts
tests/        unit and integration tests
application/  standalone hardware experiment workloads
```

Client and adapter directories will be introduced with their first working
implementations. The removed direct client-to-worker RPC path is not a
compatibility surface and must not be restored alongside the target
architecture.

## Current implementation state

The first controller runtime is implemented in `controller/`. It combines an
in-memory, thread-safe domain core with a bRPC adapter for the public
`drex.control.v1.ControllerService` contract. The `drex-controller` process
serves node registration and heartbeats, task submission and lookup, lease
renewal, cancellation, and agent task-state reports. A maintenance loop marks
silent nodes stale and expires allocation leases.

The first agent inventory layer is implemented in `agent/`. A provider
interface and atomic collector merge node-local capacity without depending on
the controller implementation. Linux CPU and NVIDIA GPU providers populate the
shared resource model in `common/`; other accelerator providers remain future
hardware-specific work. See [Resource Providers](resource-providers.md) for
the discovery and validation boundaries.

The domain core remains independent of bRPC and wall-clock time. The service
layer validates protobuf enums, maps failures to stable DReX bRPC error codes,
and converts monotonic deadlines to Unix milliseconds only at the protocol
boundary. See [Controller API](controller-api.md) for the current semantics and
compatibility rules.
