# DReX Experiments

This directory contains reproducible experiments for DReX and its backend mechanisms.
Each numbered directory owns its workload, configuration, build entrypoint,
runner, analysis, tests, and documentation.

| Experiment | Question |
| --- | --- |
| [01: GPU utilization](01-gpu-utilization/README.md) | Do identical concurrent CUDA workloads achieve a throughput ratio within 5% of their requested 25:75 shares? |
| [02: CPU utilization](02-cpu-utilization/README.md) | Do identical CPU workloads sharing one core with separate 25% and 75% cgroup time quotas achieve a throughput ratio within 5% of 1:3? Backend-only, not DReX end-to-end acceptance. |
| [03: GPU runtime share](03-gpu-runtime-share/README.md) | Do the same running tasks reverse throughput ratios when their GPU shares change from 25:75 to 75:25, with both steady phases within 5%? |

## Common commands and output

From the repository root, use the same actions for either device:

Selectors are `cpu`, `gpu` (static weights), and `gpu-switch` (runtime weight
exchange). All support the actions below. For example:

```sh
./experiments/run.sh gpu-switch build -DCMAKE_CUDA_ARCHITECTURES=70
./experiments/run.sh gpu-switch check
./experiments/run.sh gpu-switch run
```

| Action | CPU | GPU |
| --- | --- | --- |
| Build the workload | `./experiments/run.sh cpu build` | `./experiments/run.sh gpu build` |
| Check local prerequisites | `./experiments/run.sh cpu check` | `./experiments/run.sh gpu check` |
| Run a measurement | `./experiments/run.sh cpu run` | `./experiments/run.sh gpu run` |
| Show a stored result as tables | `./experiments/run.sh cpu show RUN_DIRECTORY` | `./experiments/run.sh gpu show RUN_DIRECTORY` |
| Recompute analysis as JSON | `./experiments/run.sh cpu analyze RUN_DIRECTORY` | `./experiments/run.sh gpu analyze RUN_DIRECTORY` |

Run as the ordinary checkout owner. CPU `run` requests sudo only to create its
temporary delegated scope, then drops privileges before executing workloads.
GPU `run` retains its unprivileged namespace and managed XSched setup. A check
or stored-result display never prepares a scope or starts a workload. Each
device still needs its documented toolchain and prerequisites.

Pass the same recorded duration option to either run:

```sh
./experiments/run.sh cpu run --duration-seconds=120
./experiments/run.sh gpu run --duration-seconds=120
```

Device-specific options remain explicit. For example, a V100 workload build is
`./experiments/run.sh gpu build -DCMAKE_CUDA_ARCHITECTURES=70`.
`./experiments/run.sh --help` lists actions, and
`./experiments/run.sh cpu run --help` (or `gpu`) lists runner options without
sudo. Existing per-directory build/run/analysis entrypoints remain available.

Both devices print a scope/control header, an expanding ASCII workload table,
the same per-window throughput progress line, and a final workload/result table.
Shares use `25/100` and `75/100`: the header distinguishes CPU-time ceilings
from GPU queue weights. CPU-time diagnostics appear as additional result rows.
Columns grow to fit content without truncation; control characters are escaped.
Workloads may have succeeded while the throughput acceptance outcome is FAIL.
Error and interruption outcomes use the same result table and retain diagnostics.
The runtime-switch experiment adds a phase table using the same table renderer,
with independent before/after ratio checks and an overall direction check.
Stored-result display is read-only and retains the run's original validation
scope; it does not promote backend-only evidence to end-to-end acceptance.
Execution and acceptance are separate. By default, `run`, `show`, and `analyze`
return 0 when a measurement or inspection completes, even if acceptance is FAIL.
The table reports `Execution: COMPLETED` separately from `Acceptance: FAIL`;
JSON retains `passed=false` and `status=failed`. New run records additionally
include `execution_status=completed`. Startup, execution, cleanup, and evidence
errors still return 2, and an interrupted runner returns 130 (`show` of an
interrupted record returns 2).

For automation, append `--strict` to `run`, `show`, or `analyze`: completed
acceptance failures then return 1, while passing measurements return 0.
This explicitly replaces the previous always-strict default. Existing scripts
that relied on exit code 1 must add `--strict` or inspect JSON `passed`.
Historical result files and acceptance thresholds are unchanged.

```sh
./experiments/run.sh gpu-switch run --strict
./experiments/run.sh gpu-switch analyze RUN_DIRECTORY --strict
```

## Independence rules

- Name directories `NN-short-description` and keep their implementation local.
- Do not import another experiment's scripts, configuration, binaries, or data.
- Only command dispatch and stateless presentation are shared in `cli.py` and
  `experiment_output.py`. They do not own measurement, acceptance, device
  setup, or cleanup. Each experiment remains independently runnable and
  analyzable through its per-directory entrypoints without another experiment.
- Use the public DReX Client and the supported Agent launcher to exercise DReX.
  The built runtime and pinned scheduling backend are shared prerequisites.
  A backend-only experiment may omit them, but must explicitly label its
  limited scope in documentation, console output, and machine-readable results.
- Keep experiment builds under that experiment's `build/` directory. Every run
  creates a new directory under its own `results/`, with fresh workspace,
  configuration snapshots, logs, and raw data. End-to-end runs additionally
  use fresh Controller and Agent state.
- Use private network, IPC, PID, and mount namespaces for local GPU runs.
  Supervise only processes started by that run and stop them before exiting.
- Physical GPUs remain shared hardware. Acquire the repository's per-GPU lock
  under `.cache/experiments/` and reject an already busy GPU. Do not run other
  GPU workloads during a measurement. Namespaces do not partition the GPU.
- CPU experiments own a fresh delegated cgroup subtree and acquire per-CPU
  locks under `.cache/experiments/`. They must preserve other experiments'
  cgroups and record the kernel limits and the component applying them.
- State the acceptance formula, sampling method, workload, and prerequisites.
  Retain failures and interrupted-run diagnostics as well as successes.
- Commit sources and portable configuration. Generated builds, machine
  metadata, logs, and results are ignored and must not be committed.
- Register deterministic analysis and orchestration tests with the development
  gate. GPU measurements remain explicit operator actions.

Each experiment owns its workload build; no retired workload directory is a
source or build dependency.
