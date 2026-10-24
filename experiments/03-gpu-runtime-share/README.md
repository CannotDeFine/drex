# Experiment 03: Runtime GPU Share Switch

## Question and acceptance

Run two identical CUDA workloads continuously through a control-side DReX
Controller/Client and separate device-side Agent/XSched backend. Start task `low` at weight 25 and
task `high` at weight 75, then exchange their weights while both remain running.
The task names stay fixed: after the switch, `low` has the larger share.

| Phase | `low` weight | `high` weight | Expected `high / low` throughput | Accepted ratio |
| --- | --- | --- | --- | --- |
| Before | 25 | 75 | 3 | 2.85 to 3.15 |
| After | 75 | 25 | 1/3 | 0.3166667 to 0.35 |

Each phase independently uses
`abs((observed_ratio / expected_ratio) - 1) <= 0.05`. Both must pass. Task `low`
must additionally increase throughput, and task `high` must decrease throughput.
The result reports each task's after/before rate factor, but does not require
absolute rates to remain unchanged across the entire run. GPU clock, power,
and workload interference can change total throughput.

The API's utilization field represents **XSched UP relative queue weight**, not
a hard GPU busy-percentage cap, memory partition, or hardware isolation.
Passing is evidence for this workload, hardware, and configuration, not a
general guarantee for arbitrary workloads.

## Workload and independence

This directory owns its CUDA source, standalone build, configuration,
orchestration, analysis, tests, and results. It does not import experiment 01,
experiment 02, or retired workloads. Only the common command dispatcher and
presentation and role-transport/topology helpers are shared.

Each process repeatedly adds two vectors of 4,194,304 floats into a third.
One iteration launches 100 vector-add kernels. The `event-pipeline-v2` workload
keeps eight iterations in flight by default, records a CUDA completion event
after each iteration, and refills a slot only after observing its event.
This keeps work queued without synchronizing the entire stream after every
iteration. Both tasks use the same bounded pipeline; submissions alone never
count as completed work. Events are reused only after completion.
Both processes use the same binary and arguments except their output/readiness
filenames. They perform five warmup iterations, publish their PID in readiness
markers, wait for the same monotonic-clock barrier, and run without pausing or
restarting across the switch. CSV rows record completed iterations and exact
start/end timestamps. Each task checks the full output vector before successful
exit. Warmup, final pipeline draining, and correctness checking are outside
measured windows. Outstanding tail iterations are not added to measured counts.
The pipeline stays active across window boundaries and the share switch.

Historical `synchronized-v1` results used a stream synchronization after each
iteration. Their configurations remain analyzable without rewriting results.
New runs record the workload mode, pipeline depth, and source/binary hashes;
do not treat results from the two workload versions as identical experiments.

## Commands and prerequisites

Use the [common experiment interface](../README.md#common-commands-and-output)
with selector `gpu-switch`:

All runs follow the [two-node topology](../README.md#two-node-execution).
Local mode simulates separate hosts; SSH mode supports independently prepared
control/device checkouts and build paths. The device owns all sampling and
monotonic timestamps, including update requests and acknowledgement observations.
Public `get`, `submit` and `share` commands execute on control; device-side
inspection never requires control to access GPU files, processes or XSched.

```sh
./experiments/run.sh gpu-switch build -DCMAKE_CUDA_ARCHITECTURES=70
./experiments/run.sh gpu-switch check
./experiments/run.sh gpu-switch run
```

Architecture 70 is for V100; select the appropriate CUDA architecture for other
GPUs. Requirements match the static GPU experiment: Linux unprivileged user,
network, IPC, PID, and mount namespaces; one visible idle NVIDIA GPU; CUDA;
Python 3.10+; CMake 3.22+; `unshare`, `ip`, `mount`, and `nvidia-smi`; built DReX
Controller/Agent/Client binaries; and the pinned XSched CUDA runtime. Prepare
the optional runtime using [node deployment](../../docs/node-deployment.md).
The experiment needs no CPU allocation, delegated CPU cgroup, host Controller,
existing xserver, or persistent system service.

`check` validates control-side files/configuration without starting services or workloads.
Device prerequisites are validated separately on the device at launch.
It is not a physical acceptance run. Direct per-directory `build.sh`, `run.sh`,
and `analyze.py` entrypoints remain available.

Defaults in [config.json](config.json): total 180 seconds, switch at 90 seconds,
5-second windows, 10 seconds of settling, a 20-second application timeout per
update, and a 100,000-microsecond UP timeslice. Override explicitly:

```sh
./experiments/run.sh gpu-switch run --duration-seconds=240 --switch-seconds=120
./experiments/run.sh gpu-switch run --timeslice-us=100000
./experiments/run.sh gpu-switch run --in-flight-iterations=8
```

A duration override defaults the switch to its midpoint unless
`--switch-seconds` is also supplied. Configuration validation reserves enough
time for both update timeouts, settling, and steady windows in each phase.
Shorter configurations that cannot provide sufficient evidence are rejected,
not silently lengthened or retried.
Pipeline depth must be between 2 and 64 and is recorded in each run.

## Runtime switch and evidence

The runner calls the public DReX `share` command, never the XSched weight-write
endpoint. Because the allocations initially consume the complete logical
share capacity, updates are deliberately ordered:

1. Request `high: 75 -> 25` and wait for its exact revision to be `APPLIED`.
2. Only then request `low: 25 -> 75` and wait for its exact revision to be
   `APPLIED`.
3. Read back both running allocations and capture process/XQueue identities.

The expected revision guards subsequent updates when nonzero; the first
update's initial zero uses the existing API's unguarded-first-update semantics.
Responses and later acknowledgements must refer to the original allocation,
GPU resource, and requested target. Pending, rejected, superseded, timed-out,
or wrong-revision updates cannot constitute successful switch evidence.
Failure of the decrease prevents the increase from being submitted.

`switch.json` records request times, response records, revision numbers,
application-observation times, and both allocations before/after. Application
timestamps are when the runner observes Agent acknowledgement, not an exact
GPU hardware transition timestamp. The runner also records workload PIDs and
`/proc` start times, plus XQueue handles/devices from the read-only queue
endpoint. Before/after identities must match; a replacement allocation,
restarted process, or replacement queue invalidates the run.

Analysis retains every complete CSV window inside two deterministic intervals:

- Before: from measurement start plus settling until the first update begins.
- After: from observation of both applied updates plus settling until the
  earlier final-window start across the workloads.

The first/final windows and any window crossing a boundary are excluded.
At least three complete windows per workload per phase are required. Rates
are total iterations divided by total actual elapsed time. The mixed-weight
transition and settling period are not averaged into either phase; all raw
windows are still preserved. A single whole-run ratio cannot pass this test.
Both original task allocations must finish successfully.

## Output, isolation, and cleanup

The console uses the same expanding ASCII workload/result tables and per-window
progress format as the CPU and static GPU experiments. At application, it
prints a workload table with reversed shares. The final phase table reports
shares, both throughputs, observed/expected ratios, error, and PASS/FAIL for
each phase; the overall result also checks throughput direction. Live windows
include transition data; only the documented steady windows determine PASS.

Each local run separates control and device into two network namespaces joined
by veth, with device-private IPC/PID/mount namespaces and workspace/state/logs.
Controller/Client run on control; Agent/XSched and workloads run on device.
SSH mode retains the device host network and requires explicit acknowledgement
and restricted access for XServer's unauthenticated listener. Each run uses
the same per-physical-GPU checkout lock as other GPU experiments and refuses
an initially busy GPU. Namespaces do not partition GPU hardware; keep unrelated
workloads off the GPU throughout measurement. On failure or interruption, only
owned services are stopped, Agent/XServer before Controller; private namespace
teardown contains remaining children. No host service or external source tree
is changed. No automatic retry, timeslice tuning, or relaxed tolerance is used.

Each invocation creates an ignored control-side `results/<timestamp>-control-<suffix>/`
directory. Device originals are retained under `.cache/experiment-devices/`;
control collects regular files with size/SHA-256 validation and independently
recomputes acceptance. No cross-host monotonic clocks are compared.

| File | Evidence |
| --- | --- |
| `config.json`, `node.json` | Effective workload, switch schedule, and private runtime settings |
| `metadata.json` | GPU/driver identity, binary/source hashes, DReX revision, CUDA build settings, and XSched lock |
| `workspace/low.csv`, `workspace/high.csv`, `workspace/start.ns` | Original per-window data and common start marker |
| `switch.json` | Incremental requests, applied acknowledgements, allocations, process identities, and queue snapshots |
| `xsched-queues-before.json`, `xsched-queues-after.json` | Read-only XQueue evidence around the switch |
| `low-latest.json`, `high-latest.json`, `tasks-final.txt` | Task state/placement evidence |
| `control/controller.log`, `node.log`, `preflight.log` | Role-owned runtime and workload diagnostics |
| `topology.json`, `control/metadata.json`, `control/analysis.json` | Role/transport identity, evidence checksums, control binaries and independent analysis |
| `result.json`, optional `error.txt` | Phase metrics, direction checks, outcome, and errors |

Early failures may leave only partial evidence; failures and interruptions are
preserved. Show or reanalyze without launching GPU work:

```sh
./experiments/run.sh gpu-switch show experiments/03-gpu-runtime-share/results/RUN_DIRECTORY
./experiments/run.sh gpu-switch analyze experiments/03-gpu-runtime-share/results/RUN_DIRECTORY
python3 -B experiments/03-gpu-runtime-share/test_experiment.py
```

Completed measurements return 0 by default even if a phase ratio or throughput
direction fails acceptance. Tables separate execution completion from acceptance;
JSON preserves `passed=false` and `status=failed`, with `execution_status=completed`
in new run records. Add `--strict` to `run`, `show`, or `analyze` to return 1
for completed acceptance failures. Prerequisite, evidence, runtime, and cleanup
errors return 2; interruption of the runner returns 130.
Unit tests, compilation, and `check` are not physical switch-throughput evidence.

## Investigating ratio deviation

Do not treat a completed run as accepted just because share updates applied or
the throughput direction reversed. For example, a before-phase ratio of
2.8112 has 6.29% relative error and remains FAIL at 5% tolerance, even if the
after-phase ratio passes. Preserve the whole run and every steady window.

The current benchmark uses a completion-event pipeline to avoid periodically
emptying the queue. Its 100 ms UP round gives nominal 25 ms and 75 ms budgets
for 25:75 weights, reducing the proportion of each budget consumed by scheduling
and switching overhead compared with 5 ms and 15 ms budgets in a 20 ms round.
This is an experiment configuration, not a change to DReX's production defaults
or the XSched implementation. Longer rounds can increase scheduling latency.

For a controlled comparison, keep the same pipeline and change only the
recorded UP timeslice:

```sh
./experiments/run.sh gpu-switch run --timeslice-us=20000
```

Changing the timeslice alone did not fix the historical synchronized workload:
with `synchronized-v1`, a 100 ms round had worse errors than the 20 ms run.
The pipelined workload at 20 ms also missed the before-phase bound (5.45%
error). Keep these failed runs: neither queue supply nor timeslice granularity
should be assumed irrelevant. Local source inspection and these comparisons
support the queue-supply/switching-overhead explanation; they are not direct
measurements of GPU scheduling overhead.

Keep comparison runs separate and record every configuration. Do not retry
until one passes, normalize away the deviation, or exclude inconvenient steady
windows. Repeat the selected fixed configuration to check reproducibility;
passing a benchmark does not imply arbitrary workloads meet the same bound.
