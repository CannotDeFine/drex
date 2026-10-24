# Experiment 01: GPU Utilization

## Question and acceptance criterion

Run two identical CUDA workloads through a control-side DReX Controller/Client
and a separate device-side Agent/XSched backend. Request shares of 25 and 75 on the same GPU.
The throughput of the 75-share workload divided by the throughput of the
25-share workload must be within 5% of 3:

```text
relative_error = abs((throughput_high / throughput_low) / (75 / 25) - 1)
PASS when relative_error <= 0.05
accepted ratio: 2.85 through 3.15, inclusive
```

The experiment measures completed workload iterations per second. GPU busy
percentage is not the acceptance metric. Passing applies to this hardware,
workload, and configuration; UP provides weighted queue scheduling, not a
general throughput guarantee or hardware isolation.

## Workload and method

Each process allocates three device vectors containing 4,194,304 `float`
elements each, initializes input data once, and repeatedly computes
`C[i] = A[i] + B[i]`. One measured iteration launches 100 identical vector-add
kernels. The `event-pipeline-v2` workload keeps eight iterations in flight by
default, records a CUDA completion event after each iteration, and refills a
slot only after its event completes. It does not synchronize the entire stream
after each measured iteration. Submitting work alone never counts as completion;
events are reused only after observing completion. Each array is 16 MiB.
The workload is primarily a memory-bandwidth workload. Both processes use the same binary
and arguments except their output and readiness filenames.

Both workloads perform five warmup iterations, report readiness, and wait for
a shared monotonic-clock start barrier. The default measurement lasts 75
seconds with 5-second windows. CSVs retain exact monotonic timestamps and
completed iteration counts. Successful task exit additionally requires a
full-vector correctness check after measurement.
The pipeline stays active across window boundaries. Final draining is outside
the measured windows, and outstanding tail iterations are not added to counts.

Analysis excludes the first and last windows and retains every complete
interior window that lies inside both workloads' shared steady interval.
Boundary alignment can exclude another window; at least three retained windows
per workload are required. Throughput is total completed iterations divided
by their total measured time, not the arithmetic average of window rates.
Warmup, waiting at the start barrier, and final correctness checks are outside
the measured windows. Live output includes boundary windows; final acceptance
uses only the documented retained windows.

The default UP round is explicitly 100 ms in [config.json](config.json), giving
nominal queue budgets of 25 ms and 75 ms. This reduces the fraction of each
budget consumed by switching overhead compared with shorter rounds, at the
cost of potentially higher scheduling latency. It changes only this experiment's
configuration, not DReX's production defaults or XSched's implementation.
The experiment does not silently tune shares or retry until it passes.
Every run retains its own result, including a failed result.

Historical `synchronized-v1` runs synchronized the stream after each iteration;
earlier defaults used 5 ms or 20 ms rounds. Those results remain analyzable
without changing their data or acceptance verdicts. New runs record the workload
mode, pipeline depth, and source/binary hashes. Compare configurations explicitly:
a pipelined workload is not identical to the historical synchronized workload.
This directory owns its pipeline implementation and tests; it does not import
another numbered experiment, its binary, or its results.

## Prerequisites

- Linux with unprivileged user, network, IPC, PID, and mount namespaces enabled.
- One visible NVIDIA GPU, a working driver, and a compatible CUDA Toolkit.
- Python 3.10+, CMake 3.22+, `unshare`, `ip`, `mount`, and `nvidia-smi`.
- Built DReX binaries in `build/standard`, or a supplied `--drex-build-dir`.
- The optional pinned XSched CUDA runtime prepared with
  `bash scripts/build_deps.sh --with-xsched=cuda --xsched-only` when the core
  dependencies are already installed; see [node deployment](../../docs/node-deployment.md).
- An otherwise idle GPU for the complete run.

This GPU-only experiment requests no host CPU or memory allocation and needs
no CPU cgroup preparation or system service. It creates its own services and
does not require an existing Controller or xserver.

## Build and run

All runs use the [two-node topology](../README.md#two-node-execution). The
commands below simulate control and device roles on one machine; use the SSH
options documented there for two machines. In that mode, build Controller and
Client on control, and Agent, XSched and this workload on the device. Device
paths need not exist on control. Sampling, readiness markers and GPU inspection
stay on the device; public DReX Client commands execute only on control.

Run from the repository root. Build the DReX runtime if necessary:

```sh
cmake --preset standard
cmake --build --preset standard --target drex_controller drex_agent drex_cli
```

Build this experiment's workload. For the V100, use CUDA architecture 70:

```sh
./experiments/run.sh gpu build -DCMAKE_CUDA_ARCHITECTURES=70
```

Select the appropriate architecture for other GPUs. This standalone build
does not use another experiment, retired workloads, or an existing local workload
binary.

```sh
./experiments/run.sh gpu check
./experiments/run.sh gpu run
```

`check` validates configuration and control-side executable files without
starting services. Device executables, GPU and XSched readiness are checked
on the device at launch.
Actual startup verifies these conditions and fails explicitly if unavailable.
Run with an ordinary user; the launcher creates a private user namespace.

An explicit comparison against a shorter round, keeping the pipeline unchanged, is:

```sh
./experiments/run.sh gpu run --timeslice-us=20000
```

`--duration-seconds`, `--in-flight-iterations` (2 through 64), and `--config`
allow recorded configuration changes.
Overrides are applied before validation and saved in the run snapshot.
The two shares must sum to 100 and the error tolerance cannot exceed 5%.
New measurements require the versioned pipeline configuration; legacy
configurations remain supported for analysis, not silently upgraded on launch.

## Isolation and cleanup

Each local invocation owns two network namespaces joined by a private veth
pair, plus device-private IPC, PID and mount namespaces. Controller and Client
run on control; Agent and XSched run on device. Private IPC and `/dev/shm`
prevent interference with existing host queues. Local XSched is contained in
the device network; SSH mode instead requires the explicit listener exposure
acknowledgement described in the common topology documentation.

Fresh Controller memory, Agent state, workspaces, and logs are created for
every run. The runner acquires the checkout's per-GPU lock and refuses a GPU
with existing compute processes. Other applications can still use the physical
GPU, so keep it otherwise idle while measuring. These namespaces do not
provide GPU hardware isolation.

On completion, failure, or Ctrl+C, the runner stops its node launcher first,
which stops the Agent and then its managed xserver. It stops its Controller
afterwards. No host service, existing process, IPC queue, or global
environment variable is reconfigured. PID-namespace teardown contains remaining
test processes if orderly cleanup fails; such a run is reported as an error.
The namespace launcher also kills its child if the launcher itself dies.

## Results and reproduction

Every invocation prints a new control-side `results/<timestamp>-control-<suffix>/`
directory. Device originals remain separately under
`.cache/experiment-devices/`; files arrive at control through checksum-verified
transfer, never a shared-workspace read.

Files are retained as their stages complete; early failures may have no GPU
metadata or workload CSVs. A new run never overwrites an earlier run.

| File | Contents |
| --- | --- |
| `config.json` | Effective workload settings and acceptance threshold |
| `node.json` | The run's resolved Agent and XSched configuration |
| `metadata.json` | GPU, driver, DReX revision and worktree status, source and binary hashes, CUDA build settings, and XSched source lock |
| `control/controller.log`, `node.log`, `preflight.log` | Role-owned runtime and workload diagnostics |
| `topology.json`, `control/metadata.json`, `control/analysis.json` | Role/transport identity, transferred checksums, control binaries and independent analysis |
| `workspace/low.csv`, `workspace/high.csv` | Original per-window timestamps and iteration counts |
| `low-latest.json`, `high-latest.json` | Latest observed task state and allocations |
| `xsched-queues.json` | Queue inventory after warmup |
| `result.json` | Retained windows, exact aggregate rates, ratio, error, and outcome |
| `error.txt` | Diagnostics for an orchestration or analysis error, when present |

By default, completed measurements return 0 regardless of ratio acceptance.
The console separates execution completion from PASS/FAIL, and JSON retains
the unmodified acceptance verdict. Add `--strict` to `run`, `show`, or `analyze`
to return 1 for completed acceptance failures. Prerequisite, execution, cleanup,
and evidence errors return 2; an interrupted runner returns 130.
Incomplete or non-overlapping data cannot produce a passing result.
Offline analysis also requires successful terminal task records: the two
distinct allocations must refer to the same node and GPU, with both requested
and assigned shares matching the recorded configuration. CSVs alone cannot
establish DReX end-to-end acceptance.

Recompute analysis without starting services or touching the GPU:

```sh
./experiments/run.sh gpu show \
  experiments/01-gpu-utilization/results/RUN_DIRECTORY
./experiments/run.sh gpu analyze \
  experiments/01-gpu-utilization/results/RUN_DIRECTORY
```

The standalone deterministic tests are also included in `scripts/check.sh`:

```sh
python3 -B experiments/01-gpu-utilization/test_experiment.py
```

Builds and results remain local ignored artifacts. Preserve a run directory
when collecting experimental evidence; a revision alone does not reproduce
uncommitted runtime changes, which are identified by the recorded worktree
status and binary hashes.

The experiment was renamed from GPU Weighted Share to GPU Utilization.
Historical records retain their original experiment identifier and recorded
paths; `gpu show` accepts that identifier without rewriting evidence. Stored
results can be moved with the experiment directory and reanalyzed at their new
location. Rebuild the standalone workload after renaming the source directory;
CMake build caches contain absolute paths and cannot simply be relocated.
