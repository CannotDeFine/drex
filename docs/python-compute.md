# Local Python, remote compute

Use a Linux or WSL client with Python 3.9+ and the matching `drex` executable.
The [Python module](../python/drex/__init__.py) uses the standard library
and one persistent CLI process per open context. There is no interpreter,
Python dependency, workspace or user program to install on the compute
Agent. The CLI uses DReX's bRPC Controller API. Use a trusted network.

## Run a local example

From the repository root after a standard build:

```bash
build/standard/client/drex pool --cuda
```

Omit `--cuda` for CPU-only use. In a second shell, copy the printed
`export DREX_CONTROLLER_ADDRESS=...` line. Run the following from the repository
root, or set `PYTHONPATH` to the installed `<prefix>/share/drex/python`
and put `<prefix>/bin` on `PATH`.

```bash
export PYTHONPATH="$PWD/python"
export PATH="$PWD/build/standard/client:$PATH"
```

```python
from drex import Linear, VectorIndex

with Linear("cpu", [2, 3], inputs=2, outputs=1) as score:
    print(score([1, 4]).tolist())    # [14.0]
    print(score([3, 2]).tolist())    # [12.0]
    print(score.task_id, score.timer, score.compute_ns)

bank = [1, 0, 0, 1, -1, 0]
with VectorIndex("cpu", bank, dimensions=2, k=2) as index:
    print(index.search([1, 0]))  # row 0 then row 1
    print(index.search([0, 1]))  # row 1 then row 0
```

Replace `cpu` with `gpu` for a CUDA Agent. Native FPGA, DPU, NPU and ASIC
require matching operator-installed providers. The explicitly named
`sim-fpga`, `sim-dpu`, `sim-npu` and `sim-asic` targets run on CPU.

## Repeated transitions

For a square matrix, `steps=1..128` applies the same transform repeatedly
on the chosen device. The example starts in state 0 and returns the state
probabilities after two transitions:

```python
from drex import Linear

with Linear("cpu", [0.9, 0.1, 0.25, 0.75], inputs=2, outputs=2, steps=2) as advance:
    print(list(advance([1, 0])))  # approximately [0.835, 0.165]
```

The batch consists of the initial rows and the final result. Intermediate
states stay on the Agent. The operation deadline still applies; shorten
the chain for slower devices. This uses sequential FP32 multiplication,
not matrix exponentiation with reassociation.

## Change running weights

Start a shared Agent (for example `drex pool --sessions=2`). Application
code can adjust weights while matrices remain resident:

```python
from drex import Linear

with Linear("cpu", [2], inputs=1, outputs=1, weight=60) as a, \
     Linear("cpu", [3], inputs=1, outputs=1, weight=40) as b:
    print(a([4])[0], b([4])[0])  # 8.0 12.0
    revision = a.set_weight(25)
    b.set_weight(75)
    print(a.status()["compute_progress"])
    print(a([5])[0], b([5])[0])  # 10.0 15.0
```

After the first successful calculation, `Linear` and `VectorIndex` accept:

- `status()`: return the current Controller record, in the same format as
  `drex status ID --output=json`. Read-only; available after close until
  the Controller prunes the record.
- `set_weight(n, expected_revision=None)`: wait for this allocation's
  [confirmed weight](client.md#runtime-compute-share) and return its
  positive revision. Supply the last revision of **that task** to avoid
  overwriting a concurrent change.

Each control call runs a short-lived CLI process against the original
Controller. It does not refresh the lease or replay work. A rejected
weight change raises `ComputeError` without closing the data stream.
After a `TimeoutError`, check `status()`: a change may have been applied.
Changing two sessions takes two independent calls, not an atomic transfer.

## Distribute independent batches

Use `LinearPool` for many independent inputs to the **same** transform.
For example, given two registered Agents, send each block to an idle
session without changing the order of the returned results:

```python
from drex import LinearPool

blocks = ([i, 1] for i in range(80))
with LinearPool(["cpu", "gpu"], [2, 3], inputs=2, outputs=1, renew_seconds=30) as pool:
    for i, output in enumerate(pool.map(blocks)):
        assert output[0] == 2 * i + 3
    for worker in pool.sessions:
        if worker.task_id:
            print(worker.task_id, worker.status()["compute_progress"]["completed_batches"])
```

Supply 1..6 explicit targets. All accept the same `Linear` options, shapes
and optional `steps`. The matrix is sent once per used session; each input
block goes to exactly one worker. Each worker has at most one outstanding
call. A slow first worker does not prevent others from taking more work,
up to a bound of twice the number of workers on submitted but not yet
yielded blocks by default. This includes results waiting to be emitted in
order. For skewed workloads, try `LinearPool(..., prefetch=6)` to let
faster workers keep processing while a slow block holds up delivery.
The window is `prefetch` (2..8) times the current number of workers;
for example, 6 with two workers allows 12 blocks, still only **one**
call per worker at a time. A larger window can retain more outputs (up
to 1 MiB each) and consume more source rows before an early exit.
The producer runs locally and may reuse one mutable input array. Use a
source that can provide multiple blocks without waiting for earlier
outputs. For interactive request/reply, use `Linear` instead.

Inside either iteration use `pool.last_batch` to associate a result with
its execution. The immutable `BatchInfo` snapshot contains the zero-based
input block `index`, `task_id`, `device` (including any `sim-` prefix),
`timer`, `compute_ns` or `None` if unavailable, and optional `yield_hint`.
All rows in one block share a snapshot. Count time once **per block**, not
once per row. The metadata stays correct when another worker finishes
first or a borrowed worker leaves. No status RPC is needed. The pool
exposes only the latest yielded block, initially `None`, and resets it
on the first advancement of the next map, including an empty one.

Finish one iterator before starting another. Exit the context on an early
break; explicitly closing a partially consumed iterator also closes the
pool. A failed batch closes the whole group. Earlier outputs remain valid;
there are no retries or implicit fallback. Distinct workers may differ
slightly in FP32 rounding. This schedules by availability, not a guaranteed
speedup or a fixed fraction of work per device.

For row-oriented input, set `rows` to the batch size and use `map_rows`.
It packs each sequence of input floats into a block and yields one output
row at a time. The last block is padded with zeros; the padding counts
toward input bytes and device work but is never yielded.

```python
from drex import LinearPool

with LinearPool(["cpu"], [2, 3], inputs=2, outputs=1, rows=128) as pool:
    predictions = pool.map_rows(([i, 1] for i in range(2049)))
    assert [row[0] for row in predictions] == [2 * i + 3 for i in range(2049)]
```

### Apply a local model to a table

With `drex` on PATH and a registered CPU Agent, run from the project
root (or use your own model path). The table commands locate their own
Python SDK; neither requires `PYTHONPATH` or a separate installation.

```bash
drex predict examples/rotate_points.json --id point <<'CSV'
point,north,east
P1,2,1
P2,5,3
CSV
```

The [example coefficients](../examples/rotate_points.json) rotate and
translate two coordinates. The output is CSV with the original IDs and
columns `x,y`: `P1,12.0,19.0` and `P2,15.0,17.0`. For a longer stream,
use one `--device` per worker, for example `--device cpu --device gpu`,
and choose `--batch 128` (1..512). Standard error lists the task IDs of
used workers on success. Only use devices available in the current pool.

Use `--device auto` to [start on a free native target](compute.md#start-with-available-native-capacity).
This can start on GPU even when CPU is occupied. This choice is immediate
and applies only at admission. In Python, `Linear("auto", ...)` and
`VectorIndex("auto", ...)` use the same policy: `.device` changes from
`"auto"` to the assigned kind when the first call or preparation succeeds.
It raises `NoCapacity` if no placement works. Do not set a queue wait.

To keep a CPU worker and borrow GPU capacity when available:

```bash
drex predict examples/rotate_points.json --id point \
  --burst gpu --scale-after 0 --priority 2 < points.csv
```

Unlike a required `--device gpu`, a busy or absent `--burst gpu` does not
block the CPU stream. Temporary workers can [yield](#voluntary-release)
to higher-priority work or maintenance. `--scale-after` defaults to 0.5
seconds of accumulated waiting; zero is eager when another block is
available. A runtime failure after assignment still aborts the job.
Each successful worker's task ID appears once, even for retired workers.

To use idle native devices without specifying which kinds are online,
replace `--burst gpu` with `--burst auto`. Do not combine this with a
named burst list. This opts into sending the numeric model and feature
batches to compatible native Agents on this Controller. If a job should
only run on certain kinds, use explicit names.

Both `drex predict` and `drex nearest` use `DREX_CONTROLLER_ADDRESS` or an explicit
`--controller_address host:port`. Specify `--min_tier` or `--priority` to
constrain placement. `--try_now` returns exit code 6 if a **required**
worker cannot be admitted immediately. Alternatively, `--queue_seconds N`
changes the acquisition limit. When using `--try_now` or `--device auto`,
add `--idle_only` to start only on devices without DReX reservations.
For example, `--device auto --idle_only --weight 50` borrows half of
an idle native device and leaves room for another user. This is an
admission check, not a guarantee of isolation or low hardware utilization.
A failed command can have emitted partial
CSV output. Check its exit code before using the results. The original
scripts (`python3 examples/batch_predict.py`, `python3 examples/nearest_rows.py`)
use the same options in the [example environment](#run-a-local-example).

Use `--progress` for a watch command as soon as the Controller confirms
submission, even if the worker is still queued. Immediate attempts report
only successful workers. Stderr also shows occasional input counts, a
final row count and batches and service time per device kind and timer.
Each shard processes the same query block, so do not add shard counts
to estimate rows. Time includes padded work, not the queue or round trip.
Row counts do not include padding or count each nearest neighbor as
a separate input. When stopping a packaged `drex predict` or
`drex nearest` command, use Ctrl+C, SIGTERM or SIGHUP. The launcher
unwinds its worker contexts even if a supervisor signals only that
launcher. Exit 130 indicates interruption, not a complete CSV. Check
`drex sessions` after a hard kill or a loss of Controller connectivity.

Full blocks flush to stdout. If an upstream producer
needs one response before sending the next row, select `--batch=1` and
one fixed worker without burst. Parallel dispatch reads ahead. A partial
block needs EOF. The 30-second lease refreshes on work, not on idle input;
do not hold a live session across long pauses.

Replace the JSON with your own linear model. Give it unique `features`
and `outputs` names, a `weights` matrix (one row per feature, one column
per output), and optionally one `bias` per output. Input feature names
must match the CSV header but need not be in the same order. The program
keeps the ID, other columns and names local. In full-output mode it sends the weights
once per used worker and numeric features in FP32 blocks. It adds the
bias locally after receiving the product. No model training, probabilistic
interpretation or automatic feature preprocessing is implied.

Use this for batch input, not an interactive line protocol. It may read
ahead. A malformed row or worker failure exits nonzero; disregard partial
output if the whole table is required. Small models often run faster
directly on the host because RPC latency outweighs the compute cost.

### Return just the highest scores

If only the winning labels matter, add `--top K`:

```bash
drex predict examples/rotate_points.json --id point --top 1 <<'CSV'
point,north,east
P1,2,1
P2,15,3
CSV
```

The result columns are `point,rank,output,score`: P1 ranks y first
with score 19; P2 ranks x first with 25. Without `--id`, the first
column is `row`, the 1-based input record number. Ties follow model order.
Scores are raw FP32 values, not probabilities.

- Each output column becomes a resident dot-product candidate. **Nonzero
  biases go to the Agents** as an extra FP32 coefficient with input 1.
  This includes bias before ranking. FP32 rounding can differ from adding
  bias to a full result locally. Do not use this mode for private biases.
- Set K to 1..64 and at most the output count. `--batch` defaults to 32
  in this mode and accepts 1..32. The usual [search limits](#search-across-agents)
  apply, including at most 4096 features counting the extra coordinate.
- With multiple devices the output labels are automatically partitioned.
  Specify `--split 1:3` to weight a two-device split. Each shard gets
  every input and returns at most K score/index pairs per row. The client
  merges them and supplies names locally. Use fixed workers, not `--burst`.

### Fit a classifier from your own rows

The [centroid example](../examples/centroid_model.py) uses only Python's
standard library. Run it locally from the source tree. It reads labeled
CSV examples, keeps a feature sum per class and writes a reusable model:

```bash
python3 -B examples/centroid_model.py --label zone --features east north > zones.json <<'CSV'
zone,north,east
East,-1,2
North,4,0
Center,0,0
East,1,4
North,2,0
CSV

drex predict zones.json --device auto --idle_only --id point --top 1 --progress <<'CSV'
point,east,north
p1,0,1
p2,3,0
CSV
```

With an idle native Agent, expect Center for p1 and East for p2.
For a larger label set, try `--device cpu --device gpu --top 3` on
an authorized pool with both kinds free. Only the **prediction** uses
remote compute. The training rows and label strings stay local. The
numeric centers are recoverable from the weights; a singleton class
can disclose its training example. Use only approved data and Agents.

Use 1..512 features and 2..512 distinct labels. Use comparable feature
scales and apply the same preprocessing to both tables. The classifier
ranks class means by squared Euclidean distance. For center c and query
x, its score is 2(x·c) − (c·c); the omitted x·x term is common to every
class. Higher scores win, with exact ties resolved in first-seen label
order. FP32 rounding can affect near ties. These are not probabilities.

### Split one model over several devices

Use `--shard` when the model itself is too wide for a single session.
Ordinary `predict` replicates all weights and divides the rows; sharded
prediction divides the **weights** and requires every worker for each
input. For example, try the same small model with a CPU and GPU:

```bash
drex predict examples/rotate_points.json --id point --device cpu --device gpu --shard --progress <<'CSV'
point,north,east
P1,2,1
P2,5,3
CSV
```

The same command accepts a 768-feature, 7-output matrix, with two 384×7
weight tiles. The bias is applied once after combining the scores. The
corresponding array interface needs no CSV or model file:

```python
from array import array
from drex import ShardedLinear

weights = array("f", [1, -1]) * 768
with ShardedLinear(["cpu", "gpu"], weights, inputs=768, outputs=2, rows=4) as layer:
    assert layer.grid == (2, 1)
    assert layer.shard_shapes == ((384, 2), (384, 2))
    rows = ([i] * 768 for i in range(9))
    for i, scores in enumerate(layer.map_rows(rows)):
        assert list(scores) == [i * 768, -i * 768]
```

- Specify 2..6 required sessions. A rectangular P×Q grid partitions
  input features P ways and outputs Q ways. Each session holds a single
  nonempty tile up to 512×512. A 768×768 model fits four sessions (2×2)
  or six (2×3), but not five. Output tiles vary fastest in device order.
- Among possible grids the SDK minimizes FP32 traffic per input row
  (`Q * inputs + P * outputs`), then prefers fewer partial sums. This
  does not predict device speed. Each worker receives its weights once.
- To change the distribution of the **model**, set `shard_weights=[1, 3]`
  in Python or add `--split 1:3` to `predict --shard`. Supply one relative
  integer (1..10000) per device. This does not change the scheduling
  share `--weight`. The split stays fixed while the sessions are open.
  For a 768×2 model, a 1:3 split gives 256 and 512 features because of
  the tile limit. In a two-dimensional grid, each output stripe receives
  width in proportion to its workers' combined weights. Within that stripe
  those workers divide up the input features. Rounding and the 1..512
  bounds apply on both axes. Check `layer.shard_shapes` and compare full
  batch latency: the cost of sending and combining scores can dominate.
- `layer(block)` takes exactly `rows * inputs` floats. `map_rows` pads
  the final block and yields only real rows. The client combines FP32
  partial scores, rounds to FP32 and assembles output
  columns in order. Results can differ slightly from a single product.
- The first failure during a distributed product closes all shards.
  No incomplete result or replay is allowed. Inspect `layer.shards` for
  task IDs and counters. Admission is not atomic; choose `try_now=True`
  for immediate refusal. Burst workers and repeated steps do not apply.

With matching CPython development headers, CMake builds a small optional
module for checking scores and adding two FP32 tiles on the client.
The build-tree CLI uses it automatically, as does the installed SDK.
For the same behavior in a checkout, set `PYTHONPATH="$PWD/build/standard/python"`.
Without the module (including the source-only SDK in `python/`), or for
three or more partial scores per output, sums use Python's `math.fsum`.
Use `-DDREX_PYTHON_ACCELERATION=OFF` and a fresh install prefix to omit
the module. Local reduction time is **not** device service time.

### Automatic burst capacity

List the supplemental devices the job may use. Start with one permanent
CPU worker; when work backs up, try joining a GPU:

```python
from drex import LinearPool

with LinearPool(["cpu"], [2, 3], inputs=2, outputs=1, rows=128,
                renew_seconds=30) as pool:
    predictions = pool.map_rows(([i, 1] for i in range(100000)),
                                burst=["gpu"], scale_after=0.25)
    for i, row in enumerate(predictions):
        assert row[0] == 2 * i + 3
    assert [s.device for s in pool.sessions] == ["cpu"]
```

- `map` and `map_rows` take the same optional burst arguments. Both
  default to no supplemental devices. The total limit is six workers.
  Only name `sim-*` targets to explicitly permit CPU reference execution.
- The pool accumulates time waiting for replies with all workers assigned.
  Time reading input and consuming output is excluded. After `scale_after`
  seconds (default 0.5), it tries one new worker for a real, prefetched
  block. Zero requests eager growth once all base sessions have been
  acquired. Named volunteers and discovery both wait for this, so an
  optional worker cannot take the last slot from a required worker.
  Use `prepare=True` for acquisition before the first block.
  Successful admission resets the timer.
- Each join is synchronous, uses the original Controller and CLI, and
  uploads its own matrix. A refusal before placement keeps the block for
  normal dispatch, moves the candidate to the back and delays its retry
  by at least one second. Other failures end the map, without replay.
- Temporary workers drain on normal exhaustion. The base sessions remain
  usable. An interrupted iterator closes the pool. Do not call `add` or
  `remove` during automatic scaling. Scheduling is cooperative at batch
  boundaries, not a background autoscaler. For short jobs or slow admission,
  provisioning workers can cost more than the extra throughput saves.

#### Discover idle native workers

Use `burst="auto"` instead of a list. With spare input and sustained demand
the pool checks `drex capacity` at most once per second after its base
workers acquire sessions. It tries at most one addition per check, preferring
kinds with fewer local workers. Only CPU, GPU, FPGA, DPU, NPU and ASIC
native profiles qualify. The pool skips groups reporting pending sessions,
no suitable tier or less than a full share free on every device. It can
find another Agent of the same kind as well as one joining mid-job.

With a positive `scale_after`, automatic discovery tracks **net demand**.
The initial request opening a session does not count toward expansion.
While waiting for the producer or downstream consumer, the pool subtracts
only time when every outstanding call has finished. Credit is capped at
twice the threshold. If idle time exceeds the remaining credit by one
threshold, the last borrowed worker drains and can rejoin after cooldown.
The base workers stay open. The policy runs when the iterator advances;
it cannot release a session during a blocked read. Explicit burst lists
and eager discovery (`scale_after=0`) do not shrink on idle time.

The snapshot is advisory. A new worker still needs immediate idle-only
admission, including support for the requested weight, tier and features.
Refusal keeps the block for existing workers. Idle means no current DReX
reservations, not zero utilization. A status or transport error ends the
map. Use a current CLI and Controller. Discovery is disabled by default.

### Voluntary release

Use the optional `cooperative=True` on `map` or `map_rows` together with
`burst`. For example, let a long CPU batch job borrow GPU capacity without
holding it until the input ends:

```python
from drex import LinearPool

with LinearPool(["cpu"], [2, 3], inputs=2, outputs=1, rows=128,
                renew_seconds=30) as pool:
    for score in pool.map_rows(([i, 1] for i in range(100_000)),
                               burst=["gpu"], scale_after=0, cooperative=True):
        assert score[0] >= 3
```

Only a temporary worker can yield. When the Controller advises a release,
the pool saves its completed result in sequence, closes the session and
keeps the remaining workers running. No input is replayed. The same device
can be borrowed again after a cooldown of at least one second. A renewed
worker is a new session and uploads its own matrix. Fixed sessions, including
manual additions, are not automatically removed.

Advice is sent with a successful product; there is no background poll.
It can indicate an admission hold or a higher-priority claimant likely to
fit after one or more cooperating workers on the same device exit. For
example, two temporary workers with weight 50 can make room for a weight-100
session. A fixed session is not counted as a volunteer. An idle producer
or slow consumer can delay release. No deadline or preemption is guaranteed.
The default is off.
Use the current CLI and Controller; an older Controller gives no advice.
For a single `Linear`, pass `yield_hints=True` and inspect `yield_hint`
after a call (`None`, `"priority"`, `"drain"`). You decide when to close.

### Scale without restarting

Start on one CPU. At a result boundary, try admitting a GPU for the middle
of the job and then drain it, leaving the CPU task in place:

```python
from drex import LinearPool, NoCapacity

with LinearPool(["cpu"], [2, 3], inputs=2, outputs=1, renew_seconds=30) as pool:
    gpu = None
    for i, result in enumerate(pool.map(([i, 1] for i in range(200)))):
        if i == 20:
            try:
                gpu = pool.add("gpu")
            except NoCapacity:
                pass  # no assignment was made; keep using the original CPU
        if i == 150 and gpu is not None:
            pool.remove(gpu)
        assert result[0] == i * 2 + 3
```

- Call `add(device, weight=None, try_now=True)` from the consuming thread,
  between results or maps. The new session must confirm its matrix upload
  before joining. By default it tries once rather than waiting for capacity.
  Only newly dispatched blocks can go to this worker; prefetch may already
  have consumed the remaining input. A failed join does not replay work.
- `remove(session)` waits for any assigned block to complete, preserves
  its output position, then closes that session. It never discards the last
  worker. When shrinking, already submitted blocks may temporarily exceed
  the smaller lookahead limit; dispatch waits for the window to catch up.
- Joins and drains are synchronous. Account for RPC and input delays when
  choosing a lease. Idle sessions have no background renewal. Do not modify
  membership from producer callbacks or from other threads.

## Batch independent queries

When a backlog is already available, set `query_batch` (1..32, default
1) and call `search_many` on either index type. Each yielded value
is one complete list of K matches, in input order.

```python
from drex import VectorIndex, max_index_rows

bank = [1, 0, 0, 1, -1, 0]
with VectorIndex("cpu", bank, dimensions=2, k=1, query_batch=2) as index:
    groups = index.search_many(([1, 0], [0, 1], [-1, 0]))
    assert [hits[0]["index"] for hits in groups] == [0, 1, 2]

print(max_index_rows(768, query_batch=16))
```

The client reads at most one group ahead. An incomplete final group
repeats its last query on the wire, and discards only the extra answers.
Padding is counted as input and device work. Calling `search` on a
batched index also uses a full group, so keep the default for interactive
use. The last `compute_ns` measures the whole group. With multiple Agents,
each shard ranks the same group and results are merged per query only
once every shard has replied. A failed shard invalidates the entire
group. Larger groups require more scratch space, so check
`max_index_rows(dimensions, query_batch=...)` with the actual size.
Only Agents advertising [batch support](compute.md#rank-local-queries-against-resident-candidates)
can serve requests with `query_batch > 1`.

## Search across Agents

For example, with a CPU and a GPU Agent registered:

```python
from drex import ShardedVectorIndex, max_index_rows

print(max_index_rows(768))  # 1360 rows per session, including scratch space
bank = [1, 0,  0, 1,  -1, 0,  1, 0]
with ShardedVectorIndex(["cpu", "gpu"], bank, dimensions=2, k=2) as index:
    print(index.search([1, 0]))  # same score, original rows 0 then 3
    for shard in index.shards:
        print(shard.task_id, shard.timer, shard.compute_ns)
```

Supply 2..6 explicit target names and at least one candidate row per
target. Each query runs in parallel against contiguous partitions, nearly
equal by default. The first query uploads each partition to its own session
unless `prepare=True` already did so.
Subsequent calls send one query vector per session. Each Agent returns
at most K hits; the caller merges them by score and global row index.
Close the whole index with the context manager. Treat `shards` as
read-only metadata; do not issue calls on them during a search.

For different device speeds, pass `shard_weights=[1, 3]` to assign roughly
one quarter of the rows to the first target and three quarters to the
second. Use a list or tuple of integers in 1..10000, one per target.
Each shard gets at least one row, and rows beyond the session limit are
redistributed to the remaining targets. Inspect `index.shard_rows` for the
actual counts before opening the index. This split stays fixed for the
life of the index; it is independent of scheduling `weight`. Compare full
query latency with the same batch size on your own devices: compute
timers exclude data transfer, merging and contention waits.

Every session receives the same options and needs capacity independently;
there is no atomic group reservation, failover or automatic CPU fallback.
Repeated target names can place sessions on the same Agent if its sharing
policy and your weights permit it. A failed shard ends the whole index and
closes the other sessions. This increases usable index size, not necessarily
speed: time includes the slowest shard, transfers and the merge. FP32
rounding may affect nearly equal scores on different devices.

### Match rows from two local tables

With the [example environment](#run-a-local-example), compare two velocity
vectors to the eight compass directions in [headings.csv](../examples/headings.csv):

```bash
drex nearest examples/headings.csv --features east north -k 2 <<'CSV'
id,north,note,east
sample-1,3,local,1
sample-2,0,local,-2
CSV
```

The first matches are N and W respectively. Output columns are
`query_id,rank,candidate_id,cosine`; ranks start at 1. The input file and
stdin may order their columns differently. Both need an `id` column (or the
same custom `--id` name), and candidate IDs must be unique. IDs are kept
locally and must be nonempty and at most 1,024 characters. Only the named
numeric features are sent to the pool. Both tables need nonzero vectors
in a common coordinate system. Cosine compares directions, not magnitude.

For a raw inner product use `--metric dot`. The last CSV column then reads
`dot`. This mode keeps vector magnitudes, accepts zero vectors and ranks
larger scores first. Both `VectorIndex` and `ShardedVectorIndex` accept
`metric="dot"`. Their default remains `metric="cosine"`.

For larger inputs, add `--device cpu --device gpu --split 1:3 --batch 16`
to assign roughly one quarter of the candidate rows to CPU and the rest to
GPU. This uses the [same per-session limits](#search-across-agents). Each
candidate is sent once; each query goes to every shard. The final group
can be partial. The tool retains the candidate table's features and IDs and
reads queries one group at a time. Standard error lists the task IDs on
success. On failure, discard partial output.

## Inputs and lifecycle

For live task IDs in Python, supply a callable, e.g.
`Linear("cpu", [2], inputs=1, outputs=1, on_task=print)`. It receives
each worker's task ID once, including before a queue wait. Immediate
attempts (including automatic admission and temporary workers) notify
only on success. An ID is not proof of placement or success. With a
pool or sharded model the callable can run on concurrent worker threads.
Keep it fast and thread-safe; do not call back into a busy stream.
An exception interrupts the request and closes the stream.

For a complete example, run the [FAQ search](../examples/faq_search.py)
in the same environment:

```bash
python3 examples/faq_search.py --device cpu 'CUDA Event'
```

The example creates small TF-IDF vectors from local FAQ titles, then
uses one remote index for the questions. It is lexical matching, not
language-model inference. Only vectors are sent; vectors can still reveal
information about text. Answers stay local and are printed, never executed.

## API details

- Pass a flat sequence, `array('f')`, or C-contiguous little-endian float32
  buffer such as a NumPy array. Inputs are interpreted in row-major order.
  The resident data is copied locally at construction and sent once with
  the first request. Later calls reuse the same session and data.
- `Linear` takes `inputs × outputs` weights and an optional fixed `rows`
  batch size (default 1). Call with `rows × inputs` values; the returned
  flat `array('f')` contains `rows × outputs` values. All three dimensions
  are 1..512. There is no automatic bias or activation.
- `VectorIndex` infers the number of rows from the bank. Each call searches
  one vector, returning a list of zero-based indices and similarity
  scores. See [compute limits](compute.md#rank-local-queries-against-resident-candidates).
- Optional keywords: `executable` (default `drex`), `controller` (otherwise
  use the CLI environment), `weight` (1..100, default 100), `priority`
  (admission only, 0..9, default 0), `min_tier`,
  `renew_seconds` (0 for a fixed 60-second lease, or 3..60 for
  [on-demand refresh](compute.md#long-running-input-streams)), and `timeout`
  (per call, seconds, default 20). A single stream is not thread safe.
- Use `node="gpu-2"` on a `Linear` or `VectorIndex` for a
  [specific Agent](compute.md#select-one-compute-agent). It is a hard
  constraint, not a preference. Group options apply to **all** members;
  leave it out to distribute work across nodes.
- For individual workers, use `["cpu@west", "cpu@east"]` or
  `--device cpu@west --device cpu@east` in `predict` or `nearest`.
  The first `@` separates an explicit target kind from its exact node
  ID. Do not combine that syntax with `node=`. A named burst worker
  keeps the constraint on later admissions. `auto` remains unqualified.
- `queue_seconds` (0 for the five-second default or 1..300) sets the
  compute acquisition limit. A nonzero value adds that many seconds to
  the timeout of the first exchange only. Do not combine it with
  `try_now=True`. Immediate joins, including automatic burst attempts,
  omit the pool's wait override.
- After a successful call, use `task_id` with `drex status`, `drex share`
  or `drex cancel`. `timer` and `compute_ns` describe the latest batch,
  not total latency. Missing timings remain unknown.
- `prepare=True` on a linear transform or index acquires the session
  and sends the matrix or bank when entering the context. Groups
  prepare members in order; if one fails, earlier members close too.
  This is not an atomic reservation. Use a lease long enough for the
  other members to join. No artificial batch is run. Otherwise
  acquisition waits for the first input block. `try_now=True` on
  `Linear` or `VectorIndex` raises `NoCapacity` (a `ComputeError`)
  when the Controller could not immediately assign the requested slot.
  Add `idle_only=True` to require an unoccupied device at admission.
- Use a `with` block. Normal exit closes stdin and waits for release.
  A rejected remote request raises `ComputeError`; a local I/O deadline
  raises `TimeoutError`. Failed exchanges discard the stream without replay.
  When a group sees a failed call, it interrupts unfinished peer calls
  before joining them, including peers waiting for admission. A blocked
  producer or consumer can still delay observation of a parallel failure.
  On abort, Python sends SIGTERM and allows up to one extra second for
  CLI cleanup before forcing exit. The updated CLI tries to cancel its
  own acknowledged task. This is best effort, not confirmation of release:
  a forced local exit or an unreachable Controller can leave an allocation
  reserved until its lease expires. An abandoned pending request expires
  separately after at most five seconds of inactivity.
