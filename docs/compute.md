# Remote compute prototype

The application stays local. It reserves a device, transfers float arrays and
submits built-in operations. The Agent holds the buffers between calls. DReX
does not inspect files, synchronize a directory, or run the application on
the Agent. Use `drex run` for existing remote executables instead.

## Try it locally

From the repository root after [building DReX](../README.md):

```bash
python3 scripts/compute_demo.py cpu
python3 scripts/compute_demo.py gpu
python3 scripts/compute_demo.py gpu --matmul 2 3 2 <<< '1 2 3 4 5 6 7 8 9 10 11 12'
```

The script starts a private Controller and compute Agent on loopback, runs
the normal CLI in another process and stops both services. The default demo
calculates `(A x B) x A`, reuses the remote intermediate, verifies the six
returned values and checks that the Controller recorded success and released
the allocation. Reported bytes count FP32 input and output, excluding RPC
overhead and the second network hop at the Controller. The last command
instead reads matrices A and B and returns their product:

```text
58 64
139 154
```

By default the GPU Agent uses the first visible CUDA device. CMake detects the CUDA
runtime and cuBLAS when available. Configure with `-DDREX_COMPUTE_CUDA=OFF`
for a CPU-only Agent. A GPU request never falls back to CPU.

The native CPU backend uses one dispatch thread per Agent. On x86-64
GCC/Clang builds it selects an AVX2 kernel at runtime for suitable FP32
products. The vector kernel handles complete groups of four rows within
each scheduling slice in 2-, 4-, 8- or 16-column tiles. Short inner
dimensions, leftover rows, single vector scores and other architectures
use the portable loop. To compare both paths on the
same host, configure a second build with `-DDREX_COMPUTE_SIMD=OFF`.
Neither path changes the slice size or the host-clock accounting.

CUDA-enabled builds install `drex-compute-cuda.so` alongside
`drex-compute-agent` and `drex-demo-agent`. Only GPU execution loads this
module. The CPU and built-in reference paths do not need cuBLAS or the
CUDA runtime at deployment. Use the module from the **same build** as
the executables; it uses a private C++ interface, not the vendor ABI.
Keep the installation directory trusted. Missing modules, unavailable
CUDA libraries or an unsupported GPU fail before Agent registration.

## Exercise a private pool

```bash
drex pool --coverage --cuda --reference
```

This one-shot check runs two weighted transforms per session, changes
the shares, checks multi-tile retrieval, and confirms release on each
target. Use `--sessions=1` for a single exclusive transform session with
no reweighting. The table separates native model counts and reference
tiers; the private pool uses the default medium tier for all targets.
Add `--output=json` for the individual [probe reports](compute-provider.md#review-candidate-coverage).
A successful check means every requested test passed, not that physical
coverage is complete.

```bash
drex pool --cuda --reference --elastic
```

This independent batch job reflects 6,144 distinct rows about their row
means and checks every value in order. The original CPU worker remains
allocated while [LinearPool](python-compute.md#automatic-burst-capacity)
admits supplemental workers for queued input. After block 24 it queues
a priority-8 cosine search on the first temporary target (GPU when
`--cuda` is enabled). Once the Controller observes that returning a
borrowed slot would admit the search, that worker finishes its assigned
block and [voluntarily yields](python-compute.md#voluntary-release).
The search must identify row 37 out of 128 before the map ends.
The table counts transform blocks and measured service per session,
excluding the separate search. The elapsed time includes expansion,
search, validation and draining, but excludes pool startup. This is a correctness
walkthrough, not a speed comparison. Keep either `--cuda` or `--reference`
to allow at least one additional worker.

```bash
drex pool --cuda --reference --demo
```

This short walkthrough starts and stops its own loopback services. Omit
`--cuda` to run on CPU and omit `--reference` to exclude simulated targets.
Two or more sessions per Agent are required. The scenario uses ordinary
`search`, `nodes`, `status`, `share` and `cancel` commands.

1. Ask every target the same question: find the closest of 32 basis
   vectors to a query with components 4 and 3 in positions 7 and 8.
   The answer must be row 7 with cosine 0.8.
2. On the GPU (or CPU without CUDA), A and B acquire weights 60 and 40.
   Apply weights 25 and 75, check both acknowledgements, and run new
   queries using the original task IDs and resident data.
3. Observe C pending at full capacity, cancel A and check C's answer.
   B completes another query using its original 4 KiB bank. Only 128
   bytes of FP32 data are sent per additional query.
4. Close B and C and verify every reservation is returned.

These are observed state transitions, not a ratio benchmark: clients wait
for inputs between queries. For two continuously backlogged queues use
[`drex demo --cuda`](sharing-demo.md).

## Start a local pool

```bash
drex pool --cuda --reference --check
drex pool --cuda --reference
```

The first command checks two streaming batches per device, including tail
rows, placement, timing and release. The second stays up until Ctrl+C.
Sending SIGTERM or SIGHUP to the launcher also stops and reaps its private
Agents and Controller. This does not cover an uncatchable SIGKILL.
Copy the printed `export DREX_CONTROLLER_ADDRESS=...` into a second terminal.
Use `drex nodes`, `drex compute gpu` or `drex compute sim-fpga`. Omit
`--cuda` on CPU-only hosts. Omit `--reference` to exclude software targets.
The local pool uses two sessions per Agent; pass `--sessions=1` for exclusive use.

`sim-fpga`, `sim-npu`, `sim-dpu` and `sim-asic` use CPU arithmetic and
host timing. They test the complete control and compute paths, not board
speed or vendor instruction sets. These Agents only run on loopback and
advertise a distinct `drex-matmul-f32-reference-v1` profile plus explicit
simulation labels. Native requests cannot select these slots. A request for
an absent native device fails at acquisition. Use
`drex::compute::Target::Parse("sim-npu")` to explicitly select a reference
target from C++.

Set `--tier=low|medium|high` on an Agent (default medium) to describe a
deployment-defined performance class. This is an operator declaration, not
a hardware benchmark. Use `drex compute gpu --min_tier=medium`, or pass
`--min_tier` to `matmul` or `apply`. The SDK equivalent is
`Target::Parse("gpu", Tier::kMedium)`. A lower tier cannot satisfy the request.
Among equally reserved devices, the smallest qualifying tier is preferred
when a minimum is supplied. The default without a minimum is stable node
order for equal reservations.

## Use a pool

Run the matching binaries from `build/standard` on each host. Use a trusted
private network only. The examples use documentation addresses, replace them
with the Controller's reachable private address.

On the Controller host:

```bash
controller/drex-controller --listen_address=192.0.2.10:8070
```

On a dedicated GPU host:

```bash
compute/drex-compute-agent --node_id=gpu-1 --device=gpu --controller_address=192.0.2.10:8070
```

On a multi-GPU host, run one Agent per card. Give each a unique node ID,
status address and zero-based CUDA `--ordinal` in the process's **visible**
device list. The default ordinal is 0. To refuse a card change after
reordering, set `--expect_uid` to its full CUDA UUID. For example, with
a second visible device and its verified UUID in `GPU_UUID`:

```bash
compute/drex-compute-agent --node_id=gpu-2 --device=gpu --ordinal=1 \
  --expect_uid="${GPU_UUID:?set the expected CUDA UUID}" \
  --listen_address=127.0.0.1:8065 --controller_address=192.0.2.10:8070
```

The Agent checks the selected card before registration. Allocation,
transfer, dispatch and cleanup bind the selected device on their own
threads. Clients request a compute kind and optional tier, not a local
ordinal. A CUDA index need not be the same as a system inventory index.

For CPU, use `--device=cpu` and a different node ID. Each compute Agent
advertises one exclusive slot by default. GPU registration uses the CUDA device UUID in
the same format as the NVML process Agent. A second healthy node advertising
that UUID is rejected. Reserve the device for this Agent. The Agent status
port defaults to loopback and can be changed with `--listen_address`. By
default the Agent pulls both tasks and data from the Controller, so clients
need no route to it. See [direct data](#send-data-directly-to-an-agent)
for the faster alternative.

At startup each compute Agent reads its Linux CPU affinity and advertises
one allowed host CPU ID per session slot, in ascending order. Set
`--max_sessions` to at most eight and no more than the number of CPUs
allowed to that process. An Agent started with `taskset -c 2,7` and
`--max_sessions=2` reports IDs 2 and 7, not 0 and 1. Inspect
`node.cpu_core_ids` and `allocation.cpu_core_ids` in the JSON views.
This is host accounting local to one Agent, not thread pinning, CPU quota
enforcement or cross-Agent exclusivity. Restart after changing the mask.
Use a Controller that honors explicit CPU IDs.

On the client with `drex` on PATH:

```bash
export DREX_CONTROLLER_ADDRESS=192.0.2.10:8070
drex nodes
drex sessions
drex compute gpu
drex matmul gpu 2 3 2 <<< '1 2 3 4 5 6 7 8 9 10 11 12'
drex status
```

`matmul DEVICE M K N` expects M by K then K by N finite numbers in
row-major order, separated by whitespace, followed by EOF. It emits M rows
of N floats. Task management and cancellation use the usual Controller CLI.

For programs, see the [Python API](python-compute.md) or pass `--f32` to
`matmul`, `apply` or `search`. Binary input uses little-endian IEEE 754
float32, without headers, separators or padding. The shapes and operand
order are identical to text mode. Each matrix result is exactly
`M * N * 4` bytes. Search always produces JSON lines. Binary stdin and
matrix stdout must be pipes or redirected files; diagnostics stay on
stderr. Partial frames, extra bytes for a one-shot product and non-finite
inputs are errors.

### Start with available native capacity

Use `drex compute auto`, `drex apply auto ...`, `drex matmul auto ...` or
`drex search auto ...` to let the client choose one **native** kind for
the entire session. This is opt-in. Named targets never change kind,
and automatic selection never considers CPU references. In C++ use
`Target::AnyNative()`, not an Agent target string. `Device::DeviceName()`
and `VectorIndex::DeviceName()` identify the selected target.

The client reads one capacity snapshot. It checks tier and free weight,
prefers more available weight, then fewer pending sessions, and otherwise
keeps snapshot order. The Controller still enforces all constraints.
Automatic selection is immediate and does not accept `--queue_seconds`.
Use `--idle_only` to skip shared devices. An accepted session can still
take time to start. This policy does not estimate execution speed.

Each eligible kind is attempted at most once. A pending attempt must be
canceled and confirmed unallocated before the client tries another kind.
These withdrawals appear in history without progress. No input is sent
until a session is acquired. The submission callback and `--print_task_id`
report only an assigned task. A transport or execution failure ends the
operation. Exit 6 means no compatible immediate placement was available.
Use a current CLI and Controller.

### Send data directly to an Agent

The Controller decides who may use a device and for how long. It does not
need to see the data. Start an Agent with the address where clients can
reach it, and they exchange data without the Controller in between:

```bash
compute/drex-compute-agent --node_id=gpu-1 --device=gpu \
  --listen_address=0.0.0.0:8064 --direct_address=192.0.2.21:8064 \
  --controller_address=192.0.2.10:8070
```

`--direct_address` is what clients connect to. It can differ from
`--listen_address`, for example behind a port mapping. It must name a
host, not a wildcard. Without it, the Agent makes outbound connections
only and every byte is relayed. `drex pool` uses direct data. Add
`--relay` to compare.

| | Direct | Relayed |
| --- | --- | --- |
| Admission, lease, renewal, cancellation | Controller | Controller |
| Input and output | client to Agent | through the Controller |
| Largest operator configuration, input or output | 8 MiB | 1 MiB |
| Needs a route from the client to the Agent | yes | no |

A client chooses once, after admission and before it sends any data. It
names its session to the advertised address and waits up to one second. If
no Agent there holds that session, it uses the relay. `--timings` prints
`data=direct` or `data=relay`. Use `--data_path=direct` to fail instead of
falling back, or `--data_path=relay` to skip the attempt. In C++ set
`Target::data_path` and read `Device::DataPathName()`. A session never
changes path, and an operation that fails is not repeated on the other
one, because the Agent may already have run it.

The Agent checks the same session capability as the relay. It reports each
completed operation to the Controller, so `drex sessions` and `drex
capacity` show the same counters for both paths. Direct data is neither
encrypted nor authenticated beyond that capability. Open the port only
inside a trusted network.

### Select one compute Agent

When comparing replicas of the same kind, use the exact ID from
`drex nodes`, for example:

```bash
drex compute gpu --node=gpu-2 --try_now --idle_only
drex apply cpu 1 2 1 --node=cpu-1 --timings <<< '2 3  4 5'
```

`--node=ID` is optional on `compute`, `matmul`, `apply` and `search`.
It adds a hard constraint, including with `auto`; mode, minimum tier,
admission and share requirements still apply. No other ID is eligible.
Use `target.node_id` in C++. This selects a logical node, not a physical
board identity. A replacement can reuse that node ID.

Current Agents advertise `drex.compute.node` equal to their node ID.
The client requires that label at placement and checks the allocated
ID before executing. A legacy Agent without this label can still serve
ordinary tasks but not a pinned request. Omit the flag to allow balancing.

### Stopping and replacing an Agent

For planned maintenance, pause placement first:

```bash
drex drain gpu-1 --follow --wait_timeout_ms=60000
drex nodes
# After the original sessions are idle, stop and replace the Agent.
# Verify the new node's model and health before allowing new work.
drex resume gpu-1
```

The pause affects new sessions only. Active ones can compute, change weight,
renew and release. Queued requests can still claim a different matching
device. A timeout **does not** remove the pause or prove that the device is
idle. Recheck it before stopping. The hold survives a compute Agent restart
under the same node ID, but not a Controller restart. See
[admission controls](client.md#compute-node-maintenance).

Send SIGINT or SIGTERM for an orderly stop. On the current Controller a
confirmed shutdown shows `offline` in `drex nodes`, releases reservations and
allows immediate restart with the same node ID. An open session will **not**
migrate: its task fails if it was still running and the next operation on the
old stream fails. Completed batches are retained in progress. Wait for open
sessions to finish before planned maintenance. On a crash, lost notification
or older Controller, allow for heartbeat and lease expiry before replacing
the Agent. See [orderly compute retirement](controller-api.md#orderly-compute-retirement).

## Reuse a resident matrix and share a device

For a fixed linear transform, send the K by N matrix **first**, then one or
more M by K input blocks. Each output block is flushed before the next read.
Close stdin to release the session. Example: score two input vectors with
the same weights (2, 3). Only the scores 14 and 12 go to stdout.

```bash
drex apply cpu 1 2 1 --timings <<< '2 3  1 4  3 2'
```

`calls_per_batch` counts data operations, excluding session setup, the
initial weights, optional lease refreshes and release. On Agents advertising
`drex.compute.apply=resident-f32-v1`, Compute v1 `Apply` (operation 19)
validates distinct buffers and shape, uploads only the variable left input,
queues a normal sliced product and returns the result and timing together.
The C++ `Device::Apply` uses the existing four operations on older Agents.
Both paths report one completed batch. Run
`python3 -B scripts/apply_benchmark.py --cuda` for verified loopback
request/reply percentiles including the local CLI pipes and text conversion.

Normally `apply` waits for the first input before reserving a device.
With `--prepare` it acquires the session as soon as the matrix arrives.
The client emits `ready=TASK_ID` on stderr after uploading the matrix,
even without `--timings`. EOF at that point releases a zero-batch session.
This allows a new [Python pool worker](python-compute.md#scale-without-restarting)
to verify readiness before accepting input.

With `drex apply --timings --yield_hints`, each batch can also carry
`yield_hint=drain` or `yield_hint=priority` on stderr. The CLI never
automatically abandons a task. A caller can stop feeding this worker
and close stdin normally. In C++ use `Target::yield_hints` and
`Device::LastYieldHint()`. The Python pool can
[automate this](python-compute.md#voluntary-release) for borrowed capacity.

Compute v1 request field 5 opts in on Apply, Iterate or Wait. The Controller
alone sets response field 7 on success. Admission holds take precedence.
With active waiters the Controller checks for higher priority at most once
per 20 ms per participating worker. A candidate must have a live claim,
be unable to fit now, and fit after one or more recent volunteers on the
same device leave. This uses the normal placement checks, including tier,
profile, capability and reserved share. Among up to eight volunteers, the
Controller minimizes the number of releases, then excess share, then the
sum of priorities. It advises the largest member of that set first, one
worker at a time. It rechecks remaining
demand and eligibility after each actual release. An outstanding suggestion
expires in 350 ms; a worker's willingness is refreshed by opted-in batches
and expires after the same interval. During a live handoff, lower-ranked
admissions may briefly wait for the remaining volunteers. A suggestion
never modifies a running allocation. Older Controllers ignore the request.

For iterative inference or a state transition, add `--steps=S` (1..128).
For S > 1, K must equal N. Each block returns the result of S consecutive
FP32 products by the same matrix. Example: state probabilities after
two transitions, approximately 0.835 and 0.165:

```bash
drex apply cpu 1 2 2 --steps=2 --timings <<< '0.9 0.1 0.25 0.75  1 0'
```

Only the initial rows and final result cross the RPC boundary. Compute v1
`Iterate` (operation 20) reuses the input and output buffers alternately,
so use the returned values, not a fixed output buffer. The C++ equivalents
are `target.require_iteration = true` and `device.Apply(plan, rows, steps)`.
The Controller requires `drex.compute.iterate=square-f32-v1` for this mode;
there is no single-step fallback. Shares are still applied at each slice.
Repeated steps count as one batch, but all slices contribute to timing.

On a multi-session Agent, single products run in slices of up to 32
rows. CPU and reference chains keep this granularity. A shared CUDA
chain can combine 32-row tiles to reduce event synchronizations while
retaining at least 16 dispatches if the original request had that many.
At 16 or more steps each full product is one slice. A CUDA session
holding the entire weight (100) can always run a full product because
it excludes other allocations. Control requests and weight changes
are reconsidered at every boundary. The slice counter records actual
dispatches; use MACs, not slice counts, to compare logical work.
When a fused request finishes while another queue is runnable, the
dispatcher allows up to 1 ms for the already-waiting Agent thread to
take the device lock and collect the result. This is not a latency
guarantee. It never waits for a future client-side `Wait` call.

All products must fit the usual per-operation deadline, so choose smaller
chains for slower providers or when many clients compete.

To share a device, start the compute Agent with `--max_sessions=2` (2..8,
bounded by host hardware concurrency). Run two clients with `--weight=60`
and `--weight=40`. `--timings` writes the task ID, selected node and per-batch
device time to stderr. Use `drex share TASK_ID 25 --follow` to reduce
the first reservation. Wait for success before raising the second to 75.
With no competing work a queue can use the whole
device. A weight is **not** a utilization cap or a throughput promise.
An idle stream holds its reservation until release, cancellation or lease
expiry. Incomplete input blocks fail
the command but do not retract results already written.

Once the Controller acknowledges submission, Ctrl+C or SIGTERM to the
compute CLI requests cancellation of that task, even while waiting for
a slot, waiting for stdin or writing a result. Exit status 130 or 143
indicates interruption, **not** confirmation of release. A downstream
pipe closing early also unwinds the stream. The interrupt path uses an
independent, bounded control call. If a signal arrives during acquisition,
the CLI allows up to 150 ms for the submission acknowledgement before
giving up. It never cancels a guessed ID. Use `drex status TASK_ID` or
`drex capacity` to verify release. A forced kill, an unacknowledged
submission, or an unreachable Controller can still require expiry.
The signal policy belongs to the CLI, not the C++ library. C++ callers
can supply a synchronous `Device::OnSubmitted` observer to the target-based
`Device` or `VectorIndex` constructor to copy the task ID while queued.

Run `drex capacity` to inspect available slots and pending demand. To
favor an interactive request over a background request when both are
waiting, give the interactive client `--priority=8` and leave the other
at 0. Priority 0..9 affects only admission, not running sessions or
execution speed. Among clients retrying regularly, equal priorities go
in arrival order. Infeasible requests do not block eligible clients, except
when protecting a voluntary handoff for a live higher-ranked claimant. The
[Controller rules](controller-api.md#runtime-behavior) describe the
retry window and acquisition deadline.
While waiting, `drex status TASK_ID` shows the closest match found during
the last placement scan: missing device or mode, tier, required sharing or
feature, capacity, or a compatible device currently unavailable. This
hint is cleared on placement and retained on acquisition timeout.
Add `--print_task_id` to print a single `submitted=TASK_ID` line on
stderr as soon as the Controller acknowledges a compute submission,
including while the client is queued. Use that ID directly rather than
searching a paginated task list. Submission is not confirmation of
placement or execution.
The default acquisition wait is five seconds. For a busy pool, set
`--queue_seconds=30` (1..300, zero selects the default). The client must
keep requesting the slot. The Controller drops a pending request after
five seconds of inactivity even with a longer wait. Once placed, the
running session's lease is independent of its time in the queue. For
example:

```bash
drex compute gpu --queue_seconds=30 --priority=2 --print_task_id
```

For opportunistic work, pass `--try_now` to `apply`, `compute`, `matmul`
or `search` (C++: `target.try_now = true`). If the normal placement
attempt returns pending, the client cancels it and exits with status 6
(`NoCapacity`), instead of retrying for five seconds. This includes missing
devices and unsupported features. Existing priority rules still apply.
An allocated task still waits for the Agent; this is not a bound on RPC
duration. Do not combine `--try_now` with a nonzero queue wait.
Older CLI versions do not support these flags.

For idle capacity only, add `--idle_only` to `--try_now` (C++:
`target.idle_only = true`). For example, `drex compute gpu --try_now
--idle_only --weight=50` starts only on a GPU with no DReX reservations,
then permits normal sharing of the rest. A normal pending request that
fits comes first. The check is atomic at placement, not a hardware
utilization probe. This requires an updated Controller and CLI.

Use `drex watch TASK_ID` to follow completed work or `drex status TASK_ID`
to inspect a snapshot, including after release. For example, the two
`apply` batches above report two completions and 24 bytes (one pair of
weights and two pairs of inputs). The timer measures only compute slices,
not uploads, queueing, ranking, or round trips. A legacy Agent without timing
metrics still contributes batch and input counts. See the
[counter definitions](controller-api.md#compute-progress).

To compare scheduling with interactive throughput, run:

```bash
drex pool --fairness --cuda
drex pool --fairness --cuda --uneven
drex pool --fairness --reference --seconds=2 --output=json
# Source-tree equivalent with optional --rows and line-delimited --json:
python3 -B scripts/compute_fairness.py --build build/compute-cuda --cuda
```

The command starts private loopback services and, on each requested
target in turn, two clients at 50:25 and then 75:25 without restarting.
Use `--cuda` to add a real GPU and `--reference` to include the four
`sim-*` CPU references. Each call rotates 512
rows of 512 floats by a resident permutation matrix. It verifies every
output and checks Controller totals. The default is 12 CPU or 128 CUDA
products per call. Use `--steps=1` to expose request/reply overhead.
`--uneven` halves B's steps (requires an even base). Each phase lasts at
least `--seconds` (default 3). Use `--output=json` for a JSON array of
per-phase reports with task IDs, counters, wall times and GMAC/s.

Read each ratio as A divided by B. The `both%` column
(`competing_fraction` in JSON) is the sum of both clients' contended
service times divided by their combined service time, not wall time.
`shared` is service time when both
queues had work at dispatch; `total` includes uncontested service.
`B/s` is batches per wall second including pipes, RPCs and validation.
`MAC/s` counts logical dense multiply-accumulates per wall second,
not hardware instruction counts. Its ratio equals the batch rate ratio
for equal work and twice that ratio with `--uneven`. Each worker
finishes its last batch before stopping. A
short run or insufficient competing work may not give meaningful ratios.
Only sustained competition should track the weights. See the
[continuous sharing demo](sharing-demo.md) for continuously ready queues.

### FPGA refill accounting

An interactive matrix client must collect each reply before the next
request. Meanwhile the other client can use the whole device. Starting
both at the same service frontier after every round trip would effectively
give away those slices, particularly to the client that finishes fewer
batches and thus makes fewer round trips.

For shared FPGA and `sim-fpga` Apply/Iterate calls, the Agent retains
bounded service lag between adjacent calls. The window is 16 times the
last slice duration, capped at 128 ms. Every nanosecond spent on other
work consumes a nanosecond of this budget; the remaining budget limits
how much extra service the returning client can receive. Wall-clock
expiry, changing weights or switching to search or asynchronous matmul
discards the allowance. A blocked client is never dispatched and the
device does not wait for the next request.

Compare `total` (all measured service) to the weight ratio and `B/s`
to it for equal work. During catch-up, `shared` can exceed the target:
it counts the catch-up turns but excludes the other client's earlier
uncontested turns. No counters are adjusted. A short run, a slow producer
or unequal work can still put batch rates far from the weights.

Reproduce the concurrent client check on loopback from the repository root:

```bash
python3 -B tests/compute_sharing_test.py build/standard cpu
python3 -B tests/compute_sharing_test.py build/standard gpu
```

## Long-running input streams

By default every compute session has a **fixed 60-second lease**. To keep
processing a stream longer, add a renewal window:

```bash
drex apply cpu 1 2 1 --renew_seconds=30 --timings <<< '2 3  1 4  3 2'
```

With a window of 3..60 seconds the SDK explicitly refreshes before its
first operation and on subsequent activity after a third of the window
has elapsed. In C++ set `target.renewal_window = std::chrono::seconds(30)`
before constructing a Device or VectorIndex. There is no heartbeat while
waiting for input. This is a lease window, **not** a guaranteed idle timeout:
allow margin for the gap between refreshes, queueing, long products and
RPCs. On expiry start a new session and resubmit the resident data.
Reading status, waiting for input and releasing a session never renew it.

Run `python3 -B scripts/compute_soak.py --cuda --reference --seconds=105`
for an extended check. It opens two independent search clients per Agent
with 30-second renewable leases, changes weights approximately every ten
seconds, verifies session identity and the expected byte count on repeated
queries, then releases every allocation. This is a correctness check, not
a throughput benchmark. Omit either hardware or reference flag as needed.

## Rank local queries against resident candidates

With a pool running, search three 2D vectors, asking for the two nearest
neighbors of each of two queries:

```bash
drex search cpu 3 2 2 --timings <<< '1 0  0 1  -1 0   1 0   0 1'
```

Input: ROWS candidate vectors of DIM floats, then one or more queries of
DIM floats each. All values must be finite. By default (`--metric=cosine`),
vectors must be nonzero. Output: one JSON
array per query, sorted by descending cosine score and then zero-based
candidate index. The first line above is
`[{"index":0,"score":1},{"index":1,"score":0}]`.
Close stdin before the lease ends. The local
[VectorIndex](../compute/vector_index.h) normalizes the bank once. FP32
rounding can affect very close scores. Each query uploads only its vector;
the Agent downloads partial products from the device to its own host memory
and returns only the top K. `--timings` separates device slice time from
end-to-end query time and reports FP32 input sizes, excluding RPC overhead.
After downloading and combining the partial scores, the Agent releases
the device lock. It selects the top K from a private host snapshot while
other sessions can continue dispatching slices. This selection is part of
end-to-end latency, not device time. The Controller still rejects replies
for canceled or expired allocations.

Use `--metric=dot` to keep the magnitudes of both inputs and rank raw
inner products. Zero vectors are valid and ties still use the original
row index. An overflowing FP32 score fails the request. In C++ use
`VectorIndex::Metric::kDot` as the fourth `VectorIndex::Layout` field.
Both modes use the same matrix and ranking operations on the Agent.
Only the client-side preprocessing changes; no wire fields are added.

Normally `search` waits for its first full query or query group before
requesting a device. To preload, use `--prepare`. After a successful
upload it prints `ready=TASK_ID` to stderr and reads queries. Closing
stdin immediately after the bank releases the session without computing
a batch. Preparation does not renew the session while waiting on stdin.

DIM can reach 4096; K is at most 64 and cannot exceed ROWS. The bank, one
query and per-tile output buffers must fit 4 MiB and 64 buffers combined.
The API uses additive Compute v1 operation 16 (`top_k`) and response field
5 (`matches`). Search requires `drex.compute.topk=partial-f32-v1`; earlier
Agents remain eligible for ordinary matrix work.
Agents advertising `drex.compute.search=resident-f32-v1` can combine query
upload, the validated product plan and top-K reduction into a single
Compute v1 Search request (field 17). The Agent validates every handle and
shape before the first upload, dispatches individual slices, then waits
locally for the event. Older top-K Agents use one call per transfer,
submission, wait and reduction instead.

For throughput, pass `--query_batch=Q` (1..32, default 1). When Q > 1,
submit complete groups of Q row vectors. Each JSON line contains Q arrays
of K matches, in input order. An incomplete group is an error. Timing and
byte totals are for the whole group, not one query. For example:

```bash
drex search cpu 3 2 2 --query_batch=2 <<< '1 0  0 1  -1 0   1 0   0 1'
```

This requires `drex.compute.query-batch=columns-f32-v1`. The optional
Search field `query_count` (5) defaults to one when absent. The client
normalizes each query independently, transposes the group into columns
and sends contiguous dimension tiles. The Agent ranks columns separately;
the wire response concatenates K matches per query. The default client
omits the field and retains its original single-query JSON format and
legacy path. With P = ceil(DIM / 512), the session must hold
`ROWS * DIM + Q * (DIM + ROWS * P)` floats plus the existing buffer-count
constraints. Increasing Q can reduce the number of candidates that fit.

If the candidate bank exceeds a single session, use the Python
[sharded index](python-compute.md#search-across-agents). Each partition
is a separate ordinary session with its own admission, timer and lease.

Run `python3 -B scripts/search_benchmark.py --cuda --queries=500` to compare
private loopback CPU and CUDA query latencies (omit `--cuda` for CPU).
The benchmark warms each session and reports percentiles with one active
client. Configuring two slots here tests scheduling overhead, not contention.
Use `--queries=1024 --warmup=32 --batch=16` to measure grouped requests.
The warm-up and query counts are individual queries and must be multiples
of the group size. `timed_queries_per_s` uses only the timed calls: no bank
setup, stdin parsing, batch filling or JSON printing.

To measure a single logical search spanning CPU and CUDA together:

```bash
python3 -B scripts/search_benchmark.py --build build/compute-cuda \
    --dim=768 --rows=1650 --queries=1984 --warmup=96 --batch=32 --split 1:1 1:3 3:1
```

Each split uses the same seeded queries and checks their original top hit.
The report includes actual rows after session limits, median CPU host and
GPU CUDA Event times, and end-to-end batch percentiles. These Python calls
include IPC, relay, transfers, JSON decoding and merging but exclude initial
preparation and result validation. Compare splits within this mode, not
directly against the CLI-only timings above.

## Call from a local C++ program

Link the in-tree CMake target `drex::compute`. The application needs neither
CUDA headers nor the Agent backend. See [device.h](../compute/device.h) and
[the CLI example](../client/compute_demo.cc).

```cpp
#include "compute/device.h"

std::vector<float> Multiply(const std::string &controller) {
    drex::compute::Device device(drex::compute::Kind::kGpu, controller);
    const auto a = device.Allocate(3);
    const auto b = device.Allocate(3);
    const auto c = device.Allocate(1);
    device.Upload(a, {1, 2, 3});
    device.Upload(b, {4, 5, 6});
    const auto done = device.Matmul(a, b, c, {1, 3, 1});
    device.Wait(done);
    auto result = device.Download(c);
    device.Release();
    return result;  // {32}
}
```

Allocation sizes count floats. One session supports one outstanding event.
Wait before reusing buffers or closing the session. Operations throw on
failure. An unreleased device attempts cancellation on destruction. While
waiting, the SDK retries an identical submission under the original
deadline (default five seconds, configurable via `Target::queue_seconds`).
A pending request cannot start on node registration alone. Once
allocated, the current lease bounds idle retention if the client
disappears. RPC timeouts can delay the local return.

## Protocol and compatibility

[Controller v1](../proto/drex/control/v1/controller.proto) retains all field
numbers. The new node flag (9) and process digest (4) default to false and
empty, preserving ordinary process behavior. Upgrade the Controller first,
then the compute Agent and SDK together. Older GPU compute Agents without
UUIDs cannot register. A client that only observes a pending session via
`GetTask` cannot claim a slot once one becomes available.
An old Controller cannot enforce the node flag. Old process Agents cannot
satisfy a compute request. A session uses an empty process specification
except for a 32-byte SHA-256 digest of a fresh random capability, one host
core, 16 MiB host accounting and one compute slot with one unit and
4 MiB buffer capacity. The native profile is `drex-matmul-f32-v1` for
CPU, CUDA GPU and trusted board providers. Reference targets require
`drex-matmul-f32-reference-v1` and `simulated=true` explicitly.
Fractional sessions require `drex.compute.sharing=weighted-v1`. The C++
constructor accepts the weight as its third argument (default 100). A
successful Wait can return optional `ComputeResponse.metrics` (field 4)
via `WaitWithMetrics`; a legacy Agent leaves the timer empty. Timings sum
the host steady-clock, CUDA event or provider device-event intervals for
completed slices only.
They exclude queue waits, transfers and RPCs, and can include runtime launch
overhead. The GPU Agent warms cuBLAS before registration.

Renewable clients require `drex.compute.lease=client-refresh-v1` at placement.
Compute v1 adds `ComputeRequest.refresh` (18), `Work.remaining_lease_ms` (3)
and `ComputeResponse.refreshed` (6). The regular capability check applies.
The Controller first reserves up to the original lease window from now;
the client supplies no duration on refresh. The Agent uses the remaining
duration measured from before its long poll, so transport delay cannot
add time to the grant. Both sides reject expired, canceled or stale owners.
A lost acknowledgement may retain capacity until expiry. Discard the
session on failure; a missing acknowledgement is not a successful refresh.
Earlier clients keep their fixed lease and do not need these fields.

[Compute v1](../proto/drex/compute/v1/compute.proto) is an additional
bRPC service at the Controller. Clients call Invoke with the capability,
task ID, allocation ID and lease generation. Agents Poll and Complete
operations.

An Agent that advertises `drex.compute.direct=HOST:PORT` serves `Attach`
and `Invoke` of the same service there. `Attach` carries no capability. It
confirms that this Agent holds the session and returns its payload limit,
so a wrong address never receives the secret or any data. The Agent
compares the capability with the digest from its launch command, refuses
`Refresh`, which only the Controller can grant, and allows one operation
per session at a time. It sends `ReportProgress` to the Controller after
the operation and does not wait for the reply unless the client asked for
a yield hint. Operations that finish during a report share the next one.
All of them are delivered before the session is released. Reports are sent
at most once: if the Controller is unreachable, counters stay low but work
continues until the lease expires. Upgrade the Controller before enabling
direct data. Older clients ignore the label and use the relay.

The relay strips the capability, limits requests to approximately
1 MiB, allows one pending call per allocation and 64 in total, and limits
handoff and ordinary operations to four seconds. This permits six
eight-session Agents to have a request in
flight per session, with room for delayed release acknowledgements. The
Controller rejects excess calls as busy. After handoff, `Iterate` with
multiple steps can use up to 15 seconds **total**, including handoff.
The Controller rechecks ownership during the wait; no call extends the
execution lease. The corresponding client RPC limit is 16 seconds.
Earlier Controllers or clients retain shorter limits. Reduce steps or
batch size on a slow or heavily shared device. There is no automatic replay.
After an ambiguous timeout,
discard the session. A delayed release completion remains tied to its
original allocation and cannot complete or block a new allocation on that
node. Session memory is not recovered across restarts.
The capability check does not authenticate Agents or encrypt traffic.

Current limits are 64 buffers per session, 262144 FP32 elements per buffer,
4 MiB total and matrix dimensions 1 through 512. The Agent serializes access
to the backend and switches queues at output-row boundaries, not during
a kernel. No hardware isolation or XSched is required or provided here. There is no
transparent CUDA interception. Only CPU and CUDA have built-in hardware backends.
Other device types require a [trusted native provider](compute-provider.md)
or the explicitly selected reference mode.
