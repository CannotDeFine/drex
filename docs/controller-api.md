# Controller API

## Scope

The first DReX controller runtime defines three layers:

- `drex.control.v1.ControllerService` is the versioned protobuf contract;
- `drex::controller::ResourceController` is the transport-independent,
  in-memory domain core;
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
no node currently satisfies a task, the task remains pending and the call
returns `ERROR_CODE_RESOURCE_EXHAUSTED`; an identical retry may allocate it
after capacity becomes available.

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
compute resource ID. Future pool-level placement policy may move behind its own
Controller interface before adding scoring or topology awareness. This is
separate from the Agent's node scheduling backend: XSched orders and preempts
device work only after the Controller has selected a node and issued an
allocation lease. Resource correctness remains in the Controller state layer
and does not depend on XSched.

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
a positive heartbeat generation. The instance ID identifies one Agent process
lifetime; the generation is monotonic within that lifetime. Registration from
the current instance is idempotent, so a lost registration response can be
retried safely. Its inventory may be reconciled while the node has no active
allocation. Heartbeats with another instance ID or an older generation are
rejected.

A timeout sweep marks silent nodes stale, and stale nodes receive no new
allocations. A different Agent instance may take over the same stable `node_id`
only after the old node is stale and all active allocation leases have been
released or expired. The takeover atomically replaces the inventory and fences
late heartbeats from the old process. This prevents two processes from
alternately claiming one physical device node or silently discarding active
resource accounting.

One Controller stores independent records for every device-node `node_id`.
Heartbeating one device node never refreshes another, and Agents do not
communicate with each other. A Controller restart currently loses its in-memory
records; a surviving Agent detects `ERROR_CODE_NOT_FOUND` on heartbeat and
registers its complete inventory again.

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
lease expiry. The bRPC service layer owns the conversion at the transport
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

The Agent runtime adds `agent_instance_id` as field 3 of `RegisterNodeRequest`
and `HeartbeatRequest`, and field 5 of `NodeRecord`. These are new field numbers
and therefore wire-compatible additions. They are required by the updated
server semantics: an older v1 Agent that omits them receives
`ERROR_CODE_INVALID_ARGUMENT` and must be upgraded. No existing field was
renumbered, removed, or reused.

Application failures use stable values from `drex.control.v1.ErrorCode` in
`brpc::Controller::ErrorCode()`. Clients must treat other values as bRPC or
operating-system transport failures and must not parse error text for control
flow.

## Current limitations

The controller process is not production-ready yet. State is lost on restart,
allocation IDs are local to one controller lifetime, and placement has no
topology-path or fairness policy. Registration reconciles node inventory, but
running-task reconciliation and durable recovery are not implemented. Network
reservations are controller accounting and are not yet enforced by traffic
control or a fabric API. Authentication, high availability, persistence,
and execution dispatch are later milestones. The XSched adapter boundary exists,
but no task executor invokes it yet.
