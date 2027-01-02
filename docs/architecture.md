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
                         resource-pool node
drex-client ----------> drex-controller
                              |  |  |
             registration, heartbeat, command pull, task state
                              |  |  |
                         +----+  |  +----+
                         v       v       v
                    device A device B device N
                    drex-agent  ...   drex-agent
                        |
                        +---- process/cgroup
                        +---- device binding
                        +---- XSched adapter
```

Compute sessions separate control from data. The Controller admits, renews,
cancels and accounts for every session. Inputs and results can go straight
from the client to the Agent that holds the session:

```text
client ---- admission, lease, cancel ----> Controller
   |                                           ^  |
   |                                  progress |  | launch, cancel
   |                                           |  v
   +------- inputs and results --------> compute Agent ---> device
```

This path is optional. An Agent offers it by advertising an address that
clients can reach. Otherwise the Controller relays the same operations, and
the Agent needs no inbound connection. See
[direct data](compute.md#send-data-directly-to-an-agent).

There is one logical global Controller for a resource pool and one Agent per
device node. A device node may advertise multiple local compute devices and
network channels. Agents do not form a peer-to-peer cluster and never make a
global placement decision; every Agent connects to the same Controller
address, while `node_id` separates their inventory and health state.

### Controller

The controller owns cluster-wide state:

- node membership and health;
- compute-resource and network-channel inventory and allocatable capacity;
- task admission and placement;
- allocation leases and resource accounting;
- task state transitions and failure recovery.

It does not need to carry the data of a compute session.

It also owns a per-node command queue. Agents pull launch and cancellation
intent over an outbound bRPC long poll, so task dispatch does not require the
Controller or Client to open an inbound connection to a device node.
`ControllerCoordinator` reconciles pending processes when nodes or capacity
become available. Live client retries drive primitive session admission.
The coordinator uses a bthread mutex because its critical sections call
the command queue, which can suspend a bthread. Blocking a worker thread
while another suspended owner needs it can stall concurrent submissions.
Resource accounting remains in
`ResourceController`, while a replaceable `PlacementPolicy` chooses among
already-feasible nodes. The Controller presents one complete node and proposed
allocation snapshot at a time, so a policy may stop early without materializing
the whole feasible pool. Policy code runs outside the state lock, at most one
selection is retained, and that candidate is revalidated before reservation.

The controller must not manipulate a worker's local cgroups or device runtime.
It records desired allocation and delegates enforcement to the agent.

### Agent

One agent runs on each device node. The current implementation provides the
resource-provider and atomic-inventory foundation, the `drex-agent`
registration and heartbeat process, a command-pull runtime, and a local process
executor. Its Controller client reports task states and renews active leases;
its durable outbox retains terminal results until those reports reconcile. Its
advertised bRPC endpoint exposes live runtime status. The executable composes
these components behind an explicit execution flag. CPU execution additionally
requires a successfully probed, delegated cgroup v2 subtree; GPU execution uses
the optional XSched adapter independently. Production authentication, workload
credentials, namespaces, and device enforcement remain later runtime slices.
Retryable Controller responses retain a pending result, a superseded terminal
race is acknowledged, and a stable rejection is quarantined durably. Lease
and outbox failures drain node admission through the next heartbeat; backend
or CPU isolation failures drain the affected device path
without mutating node inventory. Agent-produced health, command, and terminal
task diagnostics are bounded before they cross or enter a durable RPC boundary.
The Agent layer owns the following node-local responsibilities. The current
CPU composition implements process creation, cancellation, cgroup enforcement,
lease renewal, and terminal reporting; workspace transfer, output streaming,
accelerator enforcement, and network enforcement remain future slices:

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
an inbound connection to a worker. The production `drex-client` uses the same
versioned bRPC Controller API for submission, node and task inventory queries,
single-task lookup, runtime compute-share updates, cancellation, and task
waiting. The `drex` entrypoint shares the same implementation, adds local
Controller configuration, and composes a read-only pool overview from the
existing inventory RPCs. Submitted executable and working-directory paths are interpreted by
the selected Agent and must satisfy that Agent's configured policy roots.

### Extension boundary

The framework schedules compute sessions by what Agents advertise, not by a
list of known devices. An operator library adds named operations, and can add
a device type of its own. The Controller only compares labels and capacities:
it has no branch for any single operator. See
[operators and new device types](operators.md) for the model and its limits.

### Scheduling adapters

For work submitted directly to a device by DReX, the Agent can choose the
next queue before each batch. Its native dispatcher charges the completed
batch's service cost divided by the queue weight. Only ready queues compete.
New queues start at the current service frontier. Resumed queues normally
keep debt but not idle credit. A short, bounded exception for synchronous
FPGA matrix refills accounts for service received by a peer between
replies (see [FPGA sharing](compute.md#fpga-refill-accounting)). This is
cooperative scheduling, not interception of arbitrary processes. The private
sharing benchmark and compute Agent use the same dispatcher. Compute Agents
are exclusive by default. Among eligible nodes, primitive sessions prefer the
lowest reserved share, then the lowest slot occupancy. With an explicit
minimum tier, equivalent devices favor the closest adequate tier. Active
waiters for compatible capacity are ordered by admission priority and then
arrival. Claims lapse if the waiting client stops retrying; they do not
reserve capacity. Ordinary processes retain first-fit placement. With
explicit sharing enabled, each allocation has
its own buffers, pending event, expiry and revision. The device worker runs
up to 32 output rows per ordinary shared matrix turn. A fused search turn
uses one matrix-vector tile (at most 512 x 512 multiply-adds). Separate relay pollers
let another client submit while a Wait is in progress. Only the worker
advances pending events. Compute requests never silently fall back to CPU.
The SDK can combine input upload, execution and result retrieval into one
request for a resident linear transform. The Agent uses the same scheduler
and row boundaries as the individual matrix operations.
Native board adapters use a [local C ABI](compute-provider.md) loaded only
from operator configuration. No driver-specific pointer, ordinal or library
path crosses the bRPC boundary. Scheduling stays in the Agent.

For vector search the client normalizes data and decomposes the dot products
into the same bounded matrix operations. The compute Agent aggregates
partial scores and ranks candidates in host memory. Only result indices
and scores return to the client. This does not require a ranking operation
in a vendor driver. The relay counts successful operations and FP32 input
bytes and aggregates Agent-reported metrics without retaining the vectors.
One handoff wakes only a waiting poller for the assigned node and Agent
instance. Each completion wakes only its allocation's caller. Groups of
waiting pollers disappear on the last timeout or delivery.

An adapter translates DReX allocation intent into node-local scheduling
control. The first `XschedCudaUpBackend` prepares XSched's transparent CUDA UP
environment and library path from a validated allocation lease. The Agent
tracks the launched process identity and uses the node-local xserver HTTP
surface to discover that workload's XQueues and change their UP weights. The
Controller never owns XQueue handles or calls XSched. The adapter publishes its
policy, domain, granularity, sharing behavior, and isolation capabilities with
executable inventory. XSched UP currently provides work-conserving queue
weights, not GPU compute or memory isolation. DReX remains correct when the
adapter is disabled. See [Node Scheduling Backends](scheduling-backends.md) for
the exact boundary.

## Core data model

The control plane uses DReX-owned, versioned types:

- `Node`: identity, endpoint, owning Agent instance, health, and heartbeat
  generation;
- `ComputeResource`: stable node-local identity, built-in or custom kind,
  model, profile, tier, capabilities, and capacity;
- `NetworkChannel`: stable node-local identity, transport kind, fabric,
  bandwidth, latency, and capabilities;
- `Task`: shell-free process description, requested resources, and lifecycle
  state;
- `Allocation`: assigned node, compute resource IDs, CPU cores, memory,
  network channel, bandwidth, and backend-defined scheduling share;
- `TaskPlacement`: lease-free observation of the most recent allocation,
  retained after its resources are released;
- `Lease`: allocation ownership, generation, and expiry.

The process description contains an argument vector whose first element is an
absolute executable path, an environment overlay, and an absolute working
directory. It is copied into the node's launch command together with the
allocation. Neither the Controller nor Agent constructs a shell command.

An agent must receive the complete allocation, including assigned compute
resource and network-channel IDs. Selecting only a node is insufficient because
it cannot enforce the resource decision.

One v1 `Task` owns at most one active `Allocation`, and one allocation belongs
to one node. Its lease-free `TaskPlacement` remains queryable after completion
without retaining capacity or launch authority. The current multi-node pool
distributes independent tasks across Agents; it does not claim gang scheduling
for one distributed job. A future distributed job contract must use a new
placement-group/job model with multiple child allocations and end-to-end
network paths rather than overloading this field.

Built-in compute kinds are CPU, GPU, NPU, FPGA, DPU, and ASIC. A named custom
kind preserves extensibility without weakening validation for the built-in
set. Resource profiles are inventory data rather than hard-coded product
models, and every profile declares a low, medium, or high tier.

## Required invariants

1. A successful allocation is released exactly once after completion,
   cancellation acknowledgement, or lease expiry.
2. Controller accounting changes and allocation generations are monotonic.
3. An agent starts work only for a valid allocation issued to that node.
4. Assigned compute, CPU, and network resources are applied before user code
   executes.
5. Task cancellation terminates the complete process group.
6. User-provided paths never escape the agent workspace.
7. External scheduler failures do not silently corrupt DReX accounting.
8. Isolation cleanup and result reconciliation failures close admission before
   Controller capacity can be reused unsafely.
9. Runtime share increases are reserved before delivery, while decreases are
   released only after the Agent acknowledges application.

## Source layout

The production source tree contains only implemented components of the target
architecture. Hardware experiments remain isolated from runtime code:

```text
controller/   domain state, placement, leases, and the bRPC service
agent/        providers, registration runtime, and node scheduling adapters
client/       reusable Controller client and user-facing CLI
compute/      client device API, dedicated compute Agent and built-in kernels
common/       small shared domain types and utilities
proto/        versioned DReX public RPC contracts
tests/        unit and integration tests
experiments/  independent, reproducible hardware experiments
```

The removed direct client-to-worker RPC path is not a compatibility surface and
must not be restored alongside the target architecture.

## Current implementation state

The first controller runtime is implemented in `controller/`. It combines an
in-memory, thread-safe domain core with a bRPC adapter for the public
`drex.control.v1.ControllerService` contract. The `drex-controller` process
serves node registration and heartbeats, node and task inventory queries, task
submission and lookup, lease renewal, cancellation, agent task-state reports,
and per-node command polling.
Launch commands remain pending until acknowledged and are redelivered with a
stable ID and sequence. Cancellation wakes the target node's long poll. A
maintenance loop marks silent nodes stale and expires allocation leases.
Pending tasks are reconciled automatically after node registration, capacity
release, command acknowledgement, and maintenance sweeps.

The first user Client is implemented in `client/`. Its reusable bRPC adapter
preserves stable Controller error codes, while `drex-client` provides submit,
nodes, get, tasks, share, cancel, and wait commands. The CLI preserves process
arguments as an argv vector, selects a compact operator table on a terminal and
a complete protobuf JSON response when redirected. The operator view uses a
simple ASCII-bordered tables, with one row per record and status color only on
interactive terminals. Single-task lookup and opt-in list details show resource
and diagnostic fields separately. Existing protobuf JSON responses are unchanged.
The Client returns distinct exit codes for RPC failure, unsuccessful
task completion, and wait timeout. It does not contact Agents directly or renew
a task lease while waiting.

The Agent command runtime uses a separate thread from heartbeats to perform the
long poll, dispatch commands through a replaceable executor, and acknowledge
results. It caches an execution result while an acknowledgement is uncertain,
so a network retry does not launch the same allocation twice. Cancellation
rejections and retryable launch preparation failures are deliberately executed
again on redelivery without publishing a terminal task failure. A retryable
command is skipped for the current delivery so later independent commands,
especially cancellation, can still progress. `drex-agent` keeps this runtime
disabled by default and requires explicit workspace, executable,
state-directory, and delegated-cgroup policy before enabling the CPU execution
loop. Nodes with that loop disabled register `accepts_tasks=false` and are
excluded from placement. The default execution mode advertises only delegated
online CPU IDs and memory; enabling the XSched CUDA UP backend additionally
advertises one discovered NVIDIA GPU and its control capabilities.

The local process executor revalidates the allocation and deadline, confines
canonical executable and working-directory paths to Agent policy roots, merges
optional scheduling-backend launch configuration, and calls `execve` without a
shell. It owns one process group per allocation, escalates cancellation from
`SIGTERM` to `SIGKILL`, reaps children, and kills work at local lease expiry.
Controller-provided remaining durations are applied to the Agent's monotonic
clock and extended only after a renewal is acknowledged, avoiding dependence
on synchronized host wall clocks. A separate lease runtime renews active work
before that local deadline and drains admission while renewal is failing.
When CPU resources are explicitly requested, the child joins an allocation
cgroup before `execve`, enforcing cpuset, memory/swap policy, and PID limits.
Terminal reporting waits until the descendant cgroup is empty and removed.
GPU-only allocations omit host CPU and memory reservations and cgroups. Their
host overhead remains unrestricted. On leader exit, the executor kills remaining
process-group members and waits for them to stop before reporting completion.
The leader is retained as a waitable zombie until cleanup completes to prevent
PID/group reuse. Trusted workloads must not escape their group with `setsid` or
`setpgid`; GPU-only execution is not descendant or hardware isolation.
The bRPC Controller client can report those task states and preserves stable
Controller error codes. `DurableTaskResultOutbox` persists each terminal event
before returning to the executor, reloads pending records after restart, and
removes them only after a successful report, so a transient Controller failure
cannot drop a result. The opt-in Agent composition connects this outbox to
process exits before starting command polling.

The first Agent runtime is implemented in `agent/`. A provider interface and
atomic collector merge node-local capacity without depending on the Controller
implementation. Linux CPU and NVIDIA GPU providers populate the shared resource
model in `common/`. `drex-agent` registers that complete inventory through bRPC,
sends monotonic heartbeats, retries transport failures, and re-registers after
Controller state loss. A separate listen address hosts
`drex.agent.v1.AgentService`, while the advertised address identifies the
pool-reachable endpoint. Its status response reports starting, registered,
retrying, or stopped state without claiming a failed registration succeeded.
Other accelerator providers remain future hardware-specific work. See
[Agent API](agent-api.md) and [Resource Providers](resource-providers.md).

The first node-scheduling boundary is also implemented in `agent/`. A
DReX-owned validator binds Controller allocation data to the local node,
current inventory, an unexpired lease generation, and concrete CPU, compute,
memory, and network capacity before creating a scheduling request. This
structural validation does not authenticate who sent the allocation; the
future authenticated control channel must enforce Controller identity at its
transport boundary. The transparent CUDA UP adapter converts a validated
logical share into a structured, weighted XSched launch environment without
adding XSched to the first-party compile/link graph. An optional pinned
bootstrap and foreground node launcher package and supervise the external
runtime without changing this boundary; see [Node Deployment](node-deployment.md).
The local process executor
applies this configuration to child processes and fences runtime share changes
by task, allocation, lease generation, resource, and update revision. See
[Node Scheduling Backends](scheduling-backends.md).

The domain core remains independent of bRPC and wall-clock time. The service
layer validates protobuf enums, maps failures to stable DReX bRPC error codes,
and converts monotonic deadlines to Unix milliseconds only at the protocol
boundary. See [Controller API](controller-api.md) for the current semantics and
compatibility rules.
