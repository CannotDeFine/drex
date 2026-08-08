# Controller API

## Scope

The first DReX controller slice defines two independent layers:

- `drex.control.v1.ControllerService` is the versioned protobuf contract;
- `drex::controller::ResourceController` is the transport-independent,
  in-memory domain core.

The domain core is usable in deterministic unit tests without a network,
accelerator, privileged cgroup operation, or wall clock. A bRPC service and
durable state backend will be added around it rather than mixed into its
resource-accounting rules.

## Compute resource semantics

A task requests node memory, a number of CPU cores, and zero or more compute
resource groups. Built-in kinds are CPU, GPU, NPU, FPGA, DPU, and ASIC; a named
custom kind is available for future accelerators. Every group contains a kind,
a count of distinct physical resources, optional profile and minimum-tier
selectors, required capability labels, and per-resource memory, compute-unit,
and utilization requirements. Utilization is an integer percentage from 1
through 100.

Every registered compute resource declares its vendor, model, stable profile
name, low/medium/high tier, capability labels, and capacity. Profiles describe
inventory and are not hard-coded product names in the scheduler.

An allocation has these guarantees:

1. All resources belong to one healthy node.
2. CPU allocations contain concrete node-local core IDs.
3. Compute allocations contain concrete node-local resource IDs.
4. Node memory and every compute capacity dimension are checked before any
   accounting is changed.
5. Either the complete request is reserved or no resource is changed.

The current placement policy is deterministic first-fit by node ID and then
compute resource ID. Policy will move behind a scheduler interface before
adding scoring, topology awareness, or pluggable scheduling. Resource
correctness remains in the controller state layer and does not depend on
XSched.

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

Registration establishes a node inventory and a positive heartbeat
generation. Heartbeats with an older generation are rejected. A timeout sweep
marks silent nodes stale, and stale nodes receive no new allocations. Existing
allocations remain accounted until their leases expire or their tasks reach a
terminal state.

Inventory replacement and node removal are deliberately deferred until the
controller can reconcile active allocations safely. Registering an existing
node ID currently returns an already-exists error.

## Tasks and leases

The task lifecycle is:

```text
pending -> allocated -> running -> succeeded
    |          |          |-----> failed
    |          |          +-----> canceled
    |          |-----> succeeded / failed / canceled
    +-----> canceled

allocated / running ---- lease timeout ----> expired
```

Every allocation carries a monotonically increasing generation. Agent state
reports and lease renewals must include that generation, preventing a delayed
message from an older allocation from mutating current state. A lease renewed
before its deadline receives a new deadline relative to the renewal time; a
lease is expired at its exact deadline.

Agent state reports also check the lease deadline while holding the controller
state lock. A report at or after the deadline expires the task even when the
periodic expiry sweep has not run yet, so correctness does not depend on sweep
frequency.

Succeeded, failed, canceled, and expired states release the allocation in the
same controller critical section as the state transition. Repeating the same
terminal report is idempotent and does not release capacity twice. A task in a
terminal state cannot move to a different state.

The protobuf API expresses external deadlines as Unix milliseconds. The domain
core uses a monotonic clock so host wall-clock adjustments cannot corrupt
lease expiry. The future bRPC layer owns the conversion at the transport
boundary.

## Protocol compatibility

The package name `drex.control.v1` is part of the public compatibility surface.
Within v1:

- existing field numbers are never reused;
- compatible fields and RPCs may be added;
- removed fields are reserved by both number and name;
- a semantic or wire-incompatible redesign uses a new versioned package;
- request validation failures use stable DReX error codes at the bRPC boundary.

Generated protobuf sources remain in the build directory and are not committed.

## Current limitations

This slice is intentionally not a production controller process yet. State is
lost on restart, node inventory cannot be changed in place, allocation IDs are
local to one controller lifetime, and placement has no topology-path or
fairness policy. Network reservations are controller accounting and are not
yet enforced by traffic control or a fabric API. Authentication, high
availability, persistence, agent reconciliation, hardware providers, and the
optional XSched adapter are later milestones.
