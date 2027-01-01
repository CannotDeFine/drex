# Native compute providers

DReX owns admission, event ordering, cooperative dispatch, cancellation and
all session accounting. An FPGA, NPU, DPU or ASIC adapter supplies only the
local primitives in [provider_v1.h](../compute/provider_v1.h). The header is
also installed as `drex/compute/provider_v1.h`. It is a Linux C ABI, not a
network protocol. No vendor SDK is required in the Controller or client.

A provider supplies matrix primitives. To add other computations, or a device
without matrix products, see [operators and new device types](operators.md).

For Alveo U55C see the [HLS kernel, offline simulation and XRT module](u55c.md).

## Agent setup

Build a trusted vendor adapter as a shared library exporting
`drex_compute_provider_v1`. Example deployment with a locally installed
adapter (the project does not supply this vendor library):

```bash
drex-compute-agent --node_id=npu-1 --device=npu --tier=medium \
  --provider=/opt/drex/lib/board-provider.so --ordinal=0 --max_sessions=2
```

The provider is executable code running with Agent privileges. The operator
must control its file, directory, dependencies and device permissions. Set
the absolute path only at Agent startup. Neither a task nor the Controller
can specify a library, function name or command. There is no sandbox for
malicious or hung drivers. Do not use untrusted binaries.

The driver opens a single board by kind and local ordinal. It must publish
a stable vendor, model, kind, and UID independent of the ordinal. DReX
rejects two active Agents claiming the same (kind, vendor, UID), including
a stale Agent with an outstanding lease. These identifiers are provider
declarations, not authenticated device attestation. NVIDIA GPU ownership
continues to use the CUDA/NVML UUID.
Use `--expect_uid=board-1` on the Agent to reject a changed device before
registration. For CUDA, pass a full `GPU-...` UUID. Use the exact value
returned by the provider; UIDs are compared case-sensitively.

## Execution contract

- The v1 table is immutable. Future compatible additions append fields; keep
  the v1 prefix and publish the actual table size. Changing any existing
  field requires a new ABI entry point.
- Keep the device context alive until all buffers are released. Buffers are
  opaque handles. Counts and offsets are in FP32 elements or rows, not bytes.
  Context operations are serialized but may originate on different threads.
  Bind vendor thread-local state inside the adapter as necessary.
- Multiply the specified contiguous range of output rows, starting at
  `first_row` in A and C, with all of B. Do not touch any other rows.
  Each call must finish before returning, even after a failure. The next
  cancellation or scheduling decision occurs between calls.
- Return zero for success. Nonzero status is reported as an operation error.
  Device-event timing is optional. Otherwise DReX measures synchronous host
  elapsed time. Do not report launch-only host time as device time.

The Agent requires 4 MiB usable buffer capacity per configured session and
a compatible execution mode. Before registration, it runs a two-slice probe
in reverse row order, checks its output and validates reported device times.
It never promotes a software provider to a native request.

## Check one adapter on its host

After the standard build, run the [provider check](../scripts/check_compute_provider.py)
from the source tree on the device host. Use only an operator-approved
library. The tool starts its own Controller and Agent on loopback and
does not submit to an existing pool.

```bash
python3 -B scripts/check_compute_provider.py cpu
python3 -B scripts/check_compute_provider.py gpu --ordinal=0 --sessions=1
python3 -B scripts/check_compute_provider.py sim-fpga --tier=medium
python3 -B scripts/check_compute_provider.py npu --tier=high \
  --provider=/opt/drex/lib/board-provider.so --ordinal=0 \
  --expect-model=Board-X --expect-uid=board-1
```

Replace the example library, model and stable board UID with the actual
ones. `--expect-model` checks the model before Agent registration and in
the resulting inventory. Linux CPU Agents reuse the process provider's
vendor, model and architecture when available, not its core count as
session capacity. For a software adapter use the explicit `sim-*` target.
Without a provider these targets run the built-in CPU reference. The default
two-session check requires two logical CPU cores and 8 MiB of declared
buffer capacity. It uses distinct 65x17 by 17x7 products, partial slices,
live reweighting from 60:40 to 25:75, and two queries against one resident
513-dimensional index. Single-session mode omits reweighting.

Exit 0 prints one JSON document with identity, timer source, task IDs,
completed calls, slices, inputs and release status. A current stack
also reports logical multiply-accumulate counts: 15,470 for each
transform session and 23,598 for the two searches together. Coverage
validates these counts when present and accepts older reports without
them. The selected tier is
operator-declared, not benchmark-derived. The report distinguishes a
built-in device, `reference`, and `provider-declared-hardware`. A
`device-event` timer is not proof of hardware. Treat reports as local
diagnostics; they contain machine identifiers.

## Check a registered Agent

On an authorized test pool, use an ID from `drex nodes`:

```bash
drex probe gpu-2 --device=gpu
drex probe npu-1 --device=npu --expect-model=Board-X --expect-uid=board-1 --output=json
drex probe cpu-1 gpu-2 npu-1 --output=table
drex probe cpu-1 gpu-2 npu-1 --output=json --require-complete
```

This **submits work** to the current Controller (`DREX_CONTROLLER_ADDRESS` or
`--controller_address`). It never starts a server or loads a provider.
The optional target, model and UID filters check the initial inventory.
Use `--device=npu` for hardware, `--device=sim-npu` for a reference.
The probe requires a current Agent with the
[node label](compute.md#select-one-compute-agent), immediate admission
on an idle device, and the same Agent instance and descriptor at the end.
Use one test at a time per node. Another job can win admission during a
weight change or between stages, in which case the check can fail.

It runs the same verified products and search as the private probe.
Agents with multiple slots are checked with two sharing sessions.
Other replicas may be busy. The terminal summary shows the sum of
compute times, not end-to-end latency. Redirected output defaults to
one JSON report suitable for the coverage tool below. Reports include
machine identifiers. Inventory filters do not attest hardware identity.

For multiple Agents, explicitly name each authorized node once. The
command checks the entire selection for known inventory, filters and
reservations before submitting work. Filters apply to every selected
node. This is not a group reservation. Nodes are then checked sequentially
in command-line order, stopping at the first failure. Earlier tasks
can already have completed. A failed run emits no partial JSON.
Multiple-node output is a coverage table on a terminal or a JSON array
of individual reports when redirected. The single-node JSON object
remains unchanged. Add `--require-complete` to return 3 after printing
successful results if candidate coverage still falls short. Do not
mistake exit 0 without this flag for complete physical coverage.

### Check live sharing on selected Agents

```bash
drex probe gpu-2 --fairness --device=gpu --seconds=5
drex probe cpu-1 gpu-2 --fairness --uneven --output=json
```

This is a **load test**, only for named nodes on an authorized test pool.
It runs the [interactive comparison](compute.md#reuse-a-resident-matrix-and-share-a-device)
instead of the coverage workload. Each node must be idle, current, and
offer at least two sessions. The first session requires idle-only admission,
and both request immediate placement on that exact node. The test checks
the same live weights and node IDs before and after each phase. Other
clients can join between checks; use an otherwise quiet test node. Unrelated
nodes need not be idle. `--steps` changes the repeated products per batch;
start small on slower hardware. JSON is always an array with two entries
per node in the requested order. These are performance observations, not
coverage receipts; `--require-complete` is not available in this mode.
An interruption or a failed stream stops new calls on both sides.
An in-flight batch can still take time to finish. Interrupted runs
do not print partial JSON.

## Review candidate coverage

On each approved host keep the probe's JSON output with its test notes.
The [coverage tool](../scripts/compute_coverage.py) reads those reports
offline, one document or JSON array per file. It also accepts a single
document or array on stdin.

```bash
python3 -B scripts/compute_coverage.py reports/*.json
python3 -B scripts/compute_coverage.py --require-complete --json reports/*.json
```

Reports must match the v1 workload, include consistent timing sources,
distinct tasks within a probe and successful release. Reference results
are never counted as native. The summary checks all six kinds and looks
for three kinds with a known, distinct model for each tier. Unknown models
and models declared in multiple tiers do not count toward tier coverage.
Conflicting model or tier declarations for the same GPU UUID or the same
(kind, vendor, UID) board are errors. Repeated reports do not increase coverage.
`--require-complete` exits 3 for gaps, 1 for invalid input. The report
does not authenticate devices, verify model classes or replace an
independent test of actual hardware.

## Verification boundary

`ctest --preset standard -R compute_provider_test --output-on-failure`
loads [a CPU-only fixture](../tests/compute_provider_fixture.c) through the
same ABI. The test checks all four reference kinds, opaque handles, partial
last slices, and rejected startup modes. The fixture is not installed.
These tests do **not** establish compatibility with a vendor SDK, board
performance, physical isolation or supported hardware tiers. Qualify each
board separately using its own adapter, driver, firmware and task traces.
