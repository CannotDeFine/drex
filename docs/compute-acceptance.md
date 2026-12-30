# Compute acceptance

This checklist covers the six compute kinds only. It separates what can
be reproduced on one development host from what needs a device lab. The
[compute guide](compute.md) explains the API and the
[provider contract](compute-provider.md) explains hardware integration.

## Run

Run commands from the repository root with [dependencies](../README.md)
installed. Use a trusted test host. All integration services in this suite
bind private loopback addresses, not an existing pool. Tests start several
native processes. Do not run competing workloads on a test GPU.

For a CPU host, build the standard preset and select compute tests:

```bash
cmake --preset standard
cmake --build --preset standard -j3
ctest --preset standard -L '^compute$' --test-output-size-passed 8192 --output-junit "$PWD/build/standard/compute.xml"
```

For a host with NVIDIA CUDA and cuBLAS, use the separate preset:

```bash
cmake --preset compute-cuda
cmake --build --preset compute-cuda -j3
ctest --preset compute-cuda --output-junit "$PWD/build/compute-cuda/compute.xml"
```

This runs the CPU/reference set plus serial CUDA tests. Configuration
requires cuBLAS and the CUDA runtime. At runtime a missing or unusable
GPU fails the GPU checks. To rerun only those checks with stage details,
use `ctest --preset compute-cuda -R '_cuda_test$' -V`. Keep the CTest
report with the revision, build options, host/device model, driver and
SDK versions. It records checks, not a third-party qualification.

`compute_device_cuda_test` verifies CUDA device 0 with and without a
pinned UUID and requires invalid selections to fail. On a multi-card host,
test each additional visible index, for example
`python3 -B tests/compute_cuda_device_test.py build/compute-cuda --ordinal=1`.
Testing only 0 does not establish simultaneous multi-card operation.

## What to verify

| Objective | Evidence in this suite | Boundary |
| --- | --- | --- |
| Six compute kinds (indicator 1.2) | `compute_pool_cuda_test` runs two independently checked transforms per target. `sharded_index_cuda_test` combines six partitions and checks the global result against a local cosine calculation. | CPU and GPU execute natively. FPGA, NPU, DPU and ASIC use explicitly named CPU references. |
| Three specifications on at least three kinds (1.2) | `compute_tier_test` selects low, medium and high tiers on each of four reference kinds, checks actual placement and refuses a native request on a reference. | Declared tiers exercise selection logic. They do not establish distinct physical models or performance. |
| Primitive composition and balancing (1.3) | `compute_session_test` chains products without downloading the intermediate. `compute_sharing_test` distributes clients over two Agents, reweights and reuses capacity. | Processes are separate; loopback does not measure inter-host network performance. |
| Elastic execution (1.3) | `linear_pool_cuda_test` checks a blocked worker, bounded lookahead, hot join and drain, rejected growth and ordered outputs on six targets. | Each used session needs its own matrix. New assignments can move; in-flight products do not migrate. |
| Batch prediction | `batch_predict_cuda_test` checks all 1,061 ordered results, byte counts, all six workers, optional GPU busy/free cases, and cleanup after invalid input using the [CSV example](python-compute.md#apply-a-local-model-to-a-table). | Two native targets, four CPU references; synthetic coefficients, not a trained model. |
| Ranked prediction | The same test compares a [top-7 classifier](python-compute.md#return-just-the-highest-scores) with 1,025 labels across six targets against dense local scores. It checks bias, zero vectors, label order, weighted placement, input bytes and partial batches. | FP32 dot products; Agent-side host ranking. Raw scores are not probabilities. |
| Model partitioning (1.3) | `sharded_linear_cuda_test` checks all scores, per-tile traffic, failure and release for 769×17, 33×1021, 513×515 and 1025×901 models. `batch_predict_cuda_test` compares output CSVs with and without partitioning. | Largest grid uses all six targets, including four CPU references. Combining partial scores is local. |
| Table matching | `nearest_rows_cuda_test` checks a single CPU and six weighted shards, original IDs, tied ranks, incomplete batches, byte counts and bad-input cleanup. | Exact cosine on precomputed features; IDs and other local columns are not inputs. |
| Space and time sharing (1.3) | `compute_service_test` and `compute_sharing_cuda_test` exercise separate session buffers and cooperative dispatch. `pool_demo_cuda_test` and `pool_uneven_cuda_test` compare measured service at 2:1 and 3:1. | No hardware partitioning or kernel preemption. The benchmark's second GPU and DPU roles are software. |
| Demand, occupancy and priority (1.4) | `compute_priority_test`, `resource_controller_test` and `compute_scenario_test` check live priority, reservation limits, progress, cancellation and reuse. | Reservations are not sampled utilization. Admission priority does not change a running task's weight. |
| Automatic placement | `compute_auto_cuda_test` checks occupied and exclusive devices, withdrawal before trying a different kind and refusal with only reference targets free. | Snapshot hints, not a guarantee of availability or speed. |
| Operator view | `compute_sessions_test` checks live pagination, a pending request, a reweight and final history. `table_commands_test` checks two CSV exchanges before EOF. | One Controller page at a time. |
| CPU placement | `compute_affinity_test` starts an Agent in a restricted CPU set and checks admitted IDs and excess-slot rejection. | Host reservations, not per-thread pinning. |
| Voluntary release (1.3, 1.4) | `compute_yield_test` checks two 50% volunteers for an exclusive session, rejoining, and 127 ordered rows across 64 blocks. `resource_controller_test` checks best fit and abandoned claims. | Only opted-in workers yield between completed calls. No forced preemption or arbitrary task migration. |
| Planned maintenance (1.4) | `compute_drain_test` stops new sessions, keeps existing ones running and resumes. `compute_retirement_test` verifies clean shutdown, immediate restart and fencing of older sessions. | Loopback processes only. Abrupt loss still relies on lease expiry. |
| Recovery and practical use | `compute_recovery_test`, `compute_lease_test`, `python_compute_test` and `sharded_index_test` verify bounded lifetime, resident transforms and searches, and peer failure cleanup. | No transparent replay of abandoned or ambiguous work. |

## Live checks

For a compact local inventory with verified workloads and tier gaps:

```bash
drex pool --cuda --reference --coverage
drex pool --cuda --reference --coverage --output=json | python3 -B scripts/compute_coverage.py --require-complete
```

The second command passes the individual reports directly to the
[coverage checker](compute-provider.md#review-candidate-coverage).
Expect exit 3 on this local setup: CPU and CUDA cannot establish six
native kinds, and the four references do not count toward physical tiers.
Omit `--cuda` on CPU-only hosts.

On a trusted pool with operator approval, [probe selected Agents](compute-provider.md#check-a-registered-agent)
using `drex probe NODE1 NODE2 ... --output=table --require-complete`.
This submits verified jobs only to the named Agents. Exit 3 means the
jobs passed but the candidate coverage is incomplete.

Compare fixed and cooperative borrowing under the same paced input:

```bash
python3 -B tests/compute_yield_test.py build/compute-cuda gpu --compare 3
python3 -B tests/compute_yield_test.py build/standard cpu --compare 3
```

Each pair reverses the previous pair's order. A 640-block background job
borrows a second session. A priority-8 request then needs the borrowed
capacity. The benchmark measures time from starting that request through its
first verified answer, including CLI startup and queueing. It also prints
how many background results the local consumer has accepted. A 2 ms pause
after each subsequent block keeps the stream open. This is not device
throughput, pure scheduling latency or a latency guarantee.

Measure two active sessions sharing one Agent, each with weight 50:

```bash
python3 -B tests/compute_interference_test.py build/compute-cuda gpu --seconds=3
python3 -B tests/compute_interference_test.py build/compute-cuda gpu --steps=128 --seconds=3
python3 -B tests/compute_interference_test.py build/standard cpu --seconds=3
```

One process runs a scalar transform while a second does exact top-64
retrieval (15,872 candidates, 16 dimensions, 32 queries per batch) or,
with `--steps`, dense 512-by-512 rotations. Both check their replies
and the test checks capacity during and after the run. The reported
P50, P95 and P99 cover client calls including IPC, result decoding and
ranking, not just the device. The test excludes the first four search
batches or one dense batch. The dense test also checks total MACs and
reports the number of dispatches per batch.
Compare the same host under similar load; no absolute latency is required.

The `compute_relay_test` fixture holds 64 calls in flight and completes
them in reverse order. It requires correct reply routing and rejects both
a duplicate call on one allocation and a 65th pending call. It exercises
the Controller directly, not 64 physical clients or devices.

For an end-to-end concurrency regression, `compute_burst_test` runs two
CLI processes per Agent. On a host with at least eight logical CPUs and
sufficient RAM for 48 clients, run the larger synchronized burst:

```bash
python3 -B tests/compute_burst_test.py build/compute-cuda --cuda --reference --sessions=8 --rounds=50
```

This first fills all six Agents, each with eight distinct transforms.
Subsequent rounds verify the result of every transform and report the
time until the **last** response to each burst, not per-operation latency
or device execution time. The check verifies capacity again after release.

For long, compute-bound calls with eight clients on one CPU Agent, use:

```bash
python3 -B tests/compute_burst_test.py build/compute-cuda --sessions=8 --dense-steps=128 --rounds=1
```

This adds a full warm-up round before the timed round. Each session
applies a 512-by-512 rotation matrix 128 times per request. The check
verifies every value, one upload of the matrix, 2,048 dispatched slices
per request, progress and capacity. Add `--cuda` to include a second set
of eight clients on one GPU. Use a release build and reduce steps on
slower hardware. A delivered multi-step operation must still fit within
the 15-second relay window and the remaining execution lease.
`compute_relay_test` separately tests a delayed reply, cancellation, lease
expiry and the unchanged four-second limit for a missing Agent.

Use the binaries from the CUDA build:

```bash
build/compute-cuda/client/drex pool --cuda --reference --demo
build/compute-cuda/client/drex demo --cuda --seconds 3 --plain
build/compute-cuda/client/drex demo --cuda --uneven --seconds 3 --plain
python3 -B scripts/compute_soak.py --build build/compute-cuda --cuda --reference --seconds=600
```

The first command follows a resident query through placement, a live
weight change, a queued request and reuse. The next two compare service
time and throughput with continuous demand, first with equal work and
then with twice the work per foreground batch. Use CUDA Event time to
compare GPU service; batch counts alone are insufficient. The last check
keeps two streams per target active through repeated renewals and share
changes. It verifies task and allocation identity and release.
Append `--mixed` to the last command to run two different clients
concurrently on every target. One rotates 65 distinct FP32 rows
through 16 resident steps; the other searches 1,024 candidates with
eight queries per call and checks the top hit and tie-breaking. The
test compares cumulative work, input bytes and service time with the
Controller at each reweight and after release. It pauses between sets
of calls to exercise lease renewal, not maximum throughput.

For interactive clients, repeat with the same two equal 512-by-512
transforms per phase, first one product per RPC and then multiple products:

```bash
python3 -B scripts/compute_fairness.py --build build/compute-cuda --cuda --seconds=6 --steps=1
python3 -B scripts/compute_fairness.py --build build/compute-cuda --cuda --seconds=6 --json
drex pool --fairness --cuda --seconds=6
drex pool --fairness --cuda --seconds=6 --uneven --output=json
```

Compare the ratios of service time **during competition**, total service
time and completed batches per wall second. The last command doubles
the work per batch on A relative to B: the logical MAC/s ratio should
equal twice the batches/s ratio before rounding, even when one client
is waiting for a response and the other is not. See the
[counter definitions](controller-api.md#compute-progress). Avoid a fixed
throughput threshold for interactive trials. A negligible denominator or
very few completed batches cannot establish a scheduling ratio.

To measure the cost of expanding a single ordered job, vary the number
of resident products per input block:

```bash
python3 -B scripts/apply_benchmark.py --build build/compute-cuda --compare-pool 128 128 1 --batches 180 --scale-after 0.15
python3 -B scripts/apply_benchmark.py --build build/compute-cuda --compare-pool 128 128 32 --batches 180 --scale-after 0.15
```

`--compare-pool WIDTH ROWS STEPS` uses native CPU and CUDA Agents.
It rotates through CPU only, GPU only, both from the start (`pair`), and
CPU with automatic native borrowing (`grow`). By default it runs each
policy three times. The square matrix permutes columns; every output is
checked exactly. Each JSON line gives first-block latency, total elapsed
time through release, rows/s, batch counts and measured compute time per
kind. Elapsed time includes session startup, transfers, verification, and
any expansion, but not private service startup. Compare medians on the
same host. A small job may finish before adding a worker; a slow worker
can delay ordered delivery. No minimum speedup is assumed.
For mixed-speed devices, repeat the same command with `--prefetch 6`
to measure a wider ordered window (default 2 blocks per worker). This
does not change the number of sessions, products or inputs.

## What remains for hardware acceptance

Use actual hardware providers for the four remaining kinds. Run the
[per-board check](compute-provider.md#check-one-adapter-on-its-host)
on each device host with the expected model and stable UID. Verify model,
physical ID, declared tier and results on each device, including at least
three distinct specifications for each of at least three kinds. Repeat
on separate hosts, record the topology and quantify inter-host latency.
Use the approved testing plan and independent test report for formal
acceptance. Software fixtures, the example dashboards and local test
reports cannot substitute for those measurements.
