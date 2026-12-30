# Heterogeneous Resource Requirements

## CPU utilization control and physical evidence

CPU tasks may specify a launch-time utilization percentage for their exclusive
allocated CPU cores. The Controller preserves it in allocation and terminal
placement records, and schedules fractional requests only onto Agents with a
probed cgroup v2 CPU-bandwidth capability. The Agent applies `cpu.max` before
starting user code; unsupported or invalid quotas must not be ignored.
Zero preserves legacy full-core execution. Accelerator weights continue to use
their independent scheduling backend.

[Experiment 02](../experiments/02-cpu-utilization/README.md) now validates the
local cgroup v2 backend: two identical workloads share one logical CPU in
separate groups capped at 25% and 75%, with a throughput ratio within 5% of 3.
Evidence includes raw measurements, process CPU time, kernel quota and CPU-set
readback, workload identities, configuration, and successful process exits.
It does not exercise DReX submission or allocation and cannot establish
end-to-end CPU sharing support. DReX's exclusive-core allocation policy is
unchanged. Historical two-core DReX measurements remain separate evidence.
[Experiment 04](../experiments/04-cpu-end-to-end/README.md) adds repeatable public
Client/Controller/Agent acceptance for the current exclusive-core CPU policy.
It compares each task's measured CPU time with its requested 25% or 75% ceiling
within 5%, verifies kernel quota and allocation readback, then checks completion,
cancellation, process/cgroup cleanup and full-pool reuse. Cross-core throughput
ratios are retained as diagnostics rather than acceptance criteria.
Unit tests and an available experiment do not by themselves establish a
passing physical measurement. All numbered experiments separate control and
device roles, using isolated networks on one machine or opt-in SSH across two.
Device-side clocks define measurements; checksummed evidence is copied to
control for independent analysis. This topology does not promote the CPU
backend experiment to DReX end-to-end acceptance or replace physical two-host
validation.

## Target capability

DReX must abstract, pool, and schedule at least these six compute kinds:

1. CPU;
2. GPU;
3. NPU;
4. FPGA;
5. DPU;
6. ASIC.

The type system also accepts a stable, named custom kind so a new accelerator
does not require weakening validation or pretending that it is one of the six
built-in kinds.

At least three compute kinds must each expose three distinct resource profiles
covering low, medium, and high tiers. The control-plane test catalog currently
uses CPU, GPU, and NPU as the representative three kinds. This choice is test
data, not scheduler policy; DPU or another kind can use the same profile model
without changing the controller.

## Meaning of support

The project reports support at four separate levels:

| Level | Evidence | Meaning |
| --- | --- | --- |
| Control plane | Deterministic simulated inventory and unit tests | The type can be registered, matched, capacity-checked, allocated, leased, and released. |
| Provider discovery | Agent provider plus integration tests | DReX can discover the real device and publish stable inventory and capacity. |
| Execution integration | Agent backend and control tests | DReX can translate an allocation into provider-specific scheduling, binding, and cleanup actions and disclose its actual enforcement boundary. |
| Hardware validation | Tests on the named device and driver | Discovery, scheduling control, available isolation, execution, failure handling, and accounting are verified on physical hardware. |

Passing a simulated control-plane test is not hardware validation. Each
provider and profile records whether it is simulated or hardware-backed, and
user-facing status must preserve that distinction.

## Compute resource acceptance

Every compute resource has:

- a stable node-local resource ID;
- a built-in or named custom kind;
- vendor and model identity;
- a stable profile name and low/medium/high tier;
- extensible capability labels;
- memory, compute-unit, and logical scheduling-share capacities;
- current reservations for every capacity dimension.

A successful allocation returns the concrete resource IDs and requested
capacity. A request either reserves all CPU, node memory, compute, and network
resources or changes no accounting. Concurrent tasks must not exceed any
capacity dimension.

A running accelerator allocation may change its backend-defined scheduling
share without changing device ownership or other resource dimensions. The
Controller must reserve increases before node application, release decreases
only after acknowledgement, preserve the previous allocation after rejection,
and supersede pending updates safely when the task terminates. Delivery and
execution are revisioned and idempotent. For XSched UP, all XQueues belonging
to the workload process group eventually receive the latest relative weight,
including queues created after the Client request.

For primitive compute sessions, an operator must be able to distinguish a
reservation from completed work. Status exposes completed batches, FP32
input bytes and available device timing without requiring raw input data.
Canceling, releasing or expiring a session freezes these counters.
Pool snapshots must keep hardware and reference capacity separate, and
show waiting demand alongside current reservations. When multiple clients
compete for a released slot, prefer higher-priority eligible requests, then
arrival order among active claimants. Do not interrupt running work or
allow an absent waiter to block the slot indefinitely.

For DReX-managed work, one native dispatcher per device must be able to
choose between ready queues using measured service cost and relative weights,
without XSched. Admission and runtime changes still go through the Controller.
The executor check uses CPU work and all six logical kinds. The three-node
loopback check must distinguish optional CUDA execution from software-only
roles, verify placement, progress, live GPU weight changes and release, and
keep the simulated DPU pair as an unchanged reference. Neither check
qualifies a vendor driver or establishes kernel preemption.

Native matrix sessions must retain default exclusivity and require an
explicitly advertised sharing mode for fractional allocations. Integration
tests must run separate clients with distinct resident inputs, reject excess
shares, change weights online, cancel one session without affecting another,
and immediately reuse released capacity. Check numerical output independently
of timing. Report measured slice durations separately from RPC latency.
Renewable sessions must reject late, stale or invalid grants, keep working
while actively refreshed, and return capacity when idle. A resident
transform must handle full-sized inputs, full-sized outputs and partial
final slices in both the fused and existing multi-operation path.

The compute Agent accepts an operator-declared tier; the SDK and CLI can
request a minimum. The loopback acceptance test uses four CPU-reference
device kinds, each with three declared tiers. It verifies selected identity
and result, and checks that a native request does not silently acquire the
reference slot. These twelve combinations are software paths, not twelve
devices or independent performance measurements.

For a practical data-only workload, a local client must be able to rank
resident FP32 vectors against successive queries. Upload candidates once,
split oversized dimensions into bounded matrix products, and return just
the requested top matches. Compare to a local cosine oracle including
ties, partial tiles, zero-norm rejection and malformed input. Selection is
an Agent-side CPU operation, separate from the measured device products.
For a bank too large for one session, verify row partitioning across
multiple Agents, global tie ordering, per-session byte counts, and safe
release when one shard is canceled. Never present partial hits as the
global top matches.

Raw inner-product queries must retain vector magnitude, accept zero
vectors and reject non-finite products. When ranking model outputs, apply
all bias terms before local top-K selection and combine shard hits in
global output order on ties. Only numeric coefficients and features go
to the Agents. Verify against an independent full-score calculation.

Batch queries must rank independently even across candidate and dimension
tiles. Preserve input order and return exactly K results per real query,
including a partial Python batch. Validate the full buffer plan before
upload, reject incompatible Agents, and count every transmitted FP32 value
(including padding) but only one completed batch per fused operation.

## Heterogeneous network acceptance

RPC transport is independently configurable as TCP (default) or optional bRPC
RDMA, without adding another RPC runtime or changing task allocation semantics.
RDMA requests require an explicitly enabled build and accessible active verbs
port. Negotiation may fall back to TCP; configuration intent is not measured
transport evidence. See [RDMA transport](rdma.md) for dependencies, configuration,
fallback, and physical-acceptance boundaries. Pooled network reservations and
task-data/GPUDirect RDMA transfer remain separate capabilities.

Network channels are first-class pooled resources rather than implicit RPC
configuration. The initial model recognizes Ethernet, InfiniBand, RoCE, PCIe,
CXL, and named custom channels. Each channel advertises:

- a stable node-local channel ID;
- channel and fabric identity;
- bandwidth and latency;
- extensible capabilities such as RDMA;
- currently reserved bandwidth.

The scheduler must jointly satisfy compute and channel requirements and return
the selected channel in the allocation. Bandwidth cannot be overcommitted and
is released with the task lease.

Multi-node topology paths, switch capacity, and gang allocation are required
for remote multi-device jobs but are a later milestone. The node-local channel
reservation implemented first is the accounting foundation for that graph.

## Current hardware boundary

The present development machine has a usable GPU but does not provide all six
accelerator kinds or three physical models for three kinds. Therefore:

- six-kind scheduling and the nine representative tier profiles are validated
  with simulated inventory;
- Linux CPU provider discovery reads online CPUs, host identity, and
  node memory through normal Linux facilities;
- NVIDIA GPU provider discovery publishes stable GPU identity and capacity
  through optional NVML and CUDA Driver APIs;
- CPU allocations enforce host cores, memory, descendants, and PID limits
  through cgroup v2. Independently requested GPU allocations use the opt-in
  XSched CUDA UP backend without mandatory host limits or cgroup delegation; UP supplies
  launch-time and runtime work-conserving command-queue weights rather than GPU
  compute or memory isolation. Physical evidence is deployment-specific and
  must record the workload, configuration, and measured result;
- the NVIDIA discovery smoke test passes only when it can access a real driver
  and device; it is not full GPU execution hardware validation, and an explicit
  skip is not a validation claim;
- NPU, FPGA, DPU, and ASIC hardware-validation claims remain pending until
  suitable devices or remote test agents are available. The native provider
  v1 contract covers local device registration, opaque buffer ownership,
  sliced execution, startup checks and timing. A CPU-only fixture validates
  the adapter boundary, not those hardware backends;
- non-Ethernet channel enforcement remains pending until a corresponding
  fabric or a controlled emulator is available;
- cgroup v2 file operations and failure paths are validated with an
  unprivileged adapter test; each CPU-enabled deployment performs a real
  create/configure/attach/remove kernel probe at Agent startup.

This boundary is part of the acceptance report and must not be hidden by mock
results.

## Delivery milestones

Operator queries must support a saved Controller address, short task-ID
arguments, and a bounded node/task overview without modifying the RPC protocol.
Default human output uses a simple table with one row per record and visible
exception reasons; detailed allocation and diagnostic information is opt-in.
Existing commands, protobuf JSON fields, and task exit-status semantics remain
compatible. User configuration, Unicode alignment, pagination boundaries,
failure reporting, and legacy CLI spellings require deterministic tests.

1. Versioned compute/profile/network protocol and transactional controller
   accounting.
2. Simulated multi-node catalog and test harness covering six compute kinds,
   three tiers for at least three kinds, and multiple network channels.
3. Real local GPU and CPU providers with atomic inventory collection.
4. Controller bRPC registration, per-device Agent heartbeats, and safe inventory
   reconciliation for one Controller with multiple device nodes.
5. Per-node outbound command pulling with fenced, at-least-once launch and
   cancellation delivery.
6. Agent command pull runtime with idempotent dispatch and a replaceable
   executor boundary.
7. Shell-free workload specification, path-confined local process execution,
   process-group cancellation, local lease enforcement, and scheduling-backend
   application.
8. Restart-safe Agent exit-event outbox, reconciled terminal reporting,
   monotonic local lease enforcement, and automatic Agent renewal.
9. Explicit CPU execution composition and end-to-end task lifecycle closure.
10. User Client for remote submission, lookup, cancellation, and waiting.
11. cgroup v2 CPU, memory, descendant, and PID resource enforcement.
12. Repeatable two-Agent CPU execution, failure, and replacement acceptance.
13. Opt-in XSched CUDA UP Agent composition, capability disclosure, and
    node-server readiness, with pinned optional runtime packaging and a
    configuration-driven foreground launcher for managed or external xserver.
14. Revisioned runtime compute-share updates with conservative Controller
    accounting and XQueue reconciliation.
15. Authentication, workload credentials, and accelerator device isolation.
16. Network topology graph and multi-node scheduling.
17. Additional real providers and hardware-specific enforcement as devices
    become available.
