# Experiment 02: Shared-Core CPU Utilization

## Question and scope

Run two identical, single-threaded CPU workloads on the **same logical CPU**,
in separate cgroup v2 leaves. Cap their CPU time at 25% and 75%, with 64 MiB
of host memory per workload. The high/low throughput ratio must be between
2.85 and 3.15, inclusive:

```text
expected_ratio = 75 / 25 = 3
relative_error = abs(observed_ratio / expected_ratio - 1)
PASS when relative_error <= 0.05
```

This is a **cgroup v2 backend experiment, not DReX end-to-end acceptance**.
It does not start a Controller, Agent, Client, or XSched. DReX currently reserves
CPU cores exclusively; two DReX tasks cannot reserve the same core. This runner
does not bypass or change that production rule. Its console, metadata, and
analysis explicitly distinguish the backend-only evidence.

For product-level CPU quota enforcement and lifecycle validation, use
[experiment 04](../04-cpu-end-to-end/README.md), selector `cpu-e2e`. It exercises
the public Client, Controller and Agent on exclusive cores and checks CPU time
against requested quotas. The two experiments answer different questions.

The workloads perform identical dependent integer operations. They do not sleep
to emulate utilization during measurement. Before either workload executes,
the runner sets `cpuset.cpus` to the same CPU ID in both groups, and `cpu.max`
to `25000 100000` and `75000 100000`. Equal `cpu.weight=100` values leave the
time ceilings as the intentional difference. These are CPU-time quotas, not
XSched weights. See the kernel's [cgroup v2 CPU interface](https://docs.kernel.org/admin-guide/cgroup-v2.html#cpu-interface-files).

This directory owns its workload, build, configuration, runner, launcher,
analysis, tests, and results. It does not import experiment 01, retired workloads,
CUDA, XSched, or DReX runtime libraries.

## Build

From the repository root:

```sh
./experiments/run.sh cpu build
./experiments/run.sh cpu check
```

Requirements are a C++17 compiler, CMake 3.22+, Python 3.10+, Linux cgroup v2
with `cgroup.kill`, and systemd for the temporary-scope helper. No DReX binary
build is needed. Like both GPU experiments, local runs require unprivileged
user/network/IPC/PID/mount namespaces, `unshare`, `nsenter`, `ip` and `mount`.
`check` validates control-side configuration, not physical quota enforcement;
the workload and kernel delegation are checked on the device at launch.

## Run in a temporary delegated scope

As the ordinary user who owns the checkout, use the same `run` action as the
GPU experiment. It requests sudo only for temporary scope preparation:

```sh
./experiments/run.sh cpu run
```

Every run follows the [two-node topology](../README.md#two-node-execution):
control orchestrates and receives results; device owns cgroups, workloads and
sampling. Locally, these are distinct network/process/mount environments with
separate result trees. For two machines, use the common SSH options and the
documented `delegate.py --prepare-only` device terminal. No DReX Controller,
Agent or Client is introduced by this experiment's control role.

The common launcher executes the following low-level preparation command;
manual execution remains supported:

```sh
sudo systemd-run --scope --quiet \
  --unit="drex-cpu-experiment-$(date +%s)-$$" \
  --property='Delegate=cpu cpuset memory pids' \
  /usr/bin/python3 -B "$PWD/experiments/02-cpu-utilization/delegate.py" \
  --uid="$(id -u)" --gid="$(id -g)"
```

This transient scope ends with the experiment; no persistent service is
installed. The helper accepts only a new `drex-cpu-experiment-*.scope` that
contains just that helper. It moves itself into the scope's supervisor cgroup,
enables the four delegated controllers, and creates an empty task root limited
to the highest available logical CPU ID. It delegates access only within that
scope and drops back to the specified ordinary user before starting the runner.
It never modifies a global slice or another workload's cgroups.

Pass runner options after `run` to change duration without changing the quotas
or acceptance threshold:

```sh
./experiments/run.sh cpu run --duration-seconds=120
```

An operator with an already prepared, empty, exclusively owned task root can
instead use `bash experiments/02-cpu-utilization/run.sh --cgroup-root=PATH`.
It must contain exactly one effective logical CPU and expose writable `cpu`,
`cpuset`, `memory`, and `pids` controllers. Cross-sibling migration additionally
requires writable common-ancestor `cgroup.procs`; the helper supplies it. Do not
supply a live Agent's root. Existing DReX services need not be stopped, but keep
the selected physical core and any SMT sibling otherwise idle.

For selected CPU 31, both rows in the common workload table show `CPU 31` and
shares `25/100` and `75/100`. The header explicitly states:

```text
Scope: cgroup-v2-backend (not DReX end-to-end)
Control: cgroup v2 cpu.max (CPU-time ceilings)
```

## Measurement and cleanup

[config.json](config.json) uses `cpu_layout=shared-core`, 75 seconds, 5-second
windows, five warmup iterations, and 131,072 integer operations per iteration.
Both child processes join their prepared cgroups before replacing themselves
with the same workload binary. After warmup, they wait for a common
monotonic-clock start barrier. Each CSV row records monotonic start/end
timestamps, completed iterations, and process CPU time. A checksum at exit
retains observable work.

The runner verifies both effective CPU sets, independent group membership,
memory limits, equal weights, successful process exits, and kernel quotas.
It retains every complete interior window inside the shared steady interval,
requiring at least three retained windows per workload. Throughput is total
iterations divided by actual elapsed time, not an average of window rates.
The acceptance criterion is the raw throughput ratio; CPU-time percentages and
iterations per CPU second are diagnostic evidence, not normalization factors.

Each run uses a fresh ignored control-side `results/<timestamp>-control-<suffix>/`
directory, with device originals under `.cache/experiment-devices/`, and
acquires the checkout's per-CPU lock under `.cache/experiments/`. Both workloads
share one core, reducing cross-core execution-speed differences. This does not
eliminate host interference, SMT contention, frequency changes, or scheduler
effects, and does not guarantee a passing ratio.

On completion, failure, or Ctrl+C, the runner terminates and reaps its own child
processes, escalates to `SIGKILL` if necessary, kills remaining members of only
its newly created cgroups, and removes those groups. Failures and interrupted
runs are retained. The enclosing temporary scope remains systemd-owned.

## Evidence and historical runs

| File | Evidence |
| --- | --- |
| `config.json` | Effective layout, workload, quotas, duration, and threshold |
| `metadata.json` | Backend-only scope, selected CPU ID, platform, repository identity, and source/binary hashes |
| `cpu-controls.json` | Initial kernel quotas, weights, CPU sets, memory limits, and concrete workload process membership |
| `cpu-stats-last.json` | Last observed cgroup CPU accounting |
| `processes.json` | Child process IDs and exit codes |
| `workspace/low.csv`, `workspace/high.csv` | Raw throughput and process CPU-time measurements |
| `low.log`, `high.log` | Workload diagnostics |
| `result.json`, optional `error.txt` | Outcome, retained windows, rates, ratio, scope, and errors |
| `topology.json`, `control/metadata.json`, `control/analysis.json` | Role/transport identity, verified evidence checksums, source identity and independently recomputed acceptance |

Earlier runs used two exclusive cores through DReX, including the failed
original and swapped-core runs. Their records are preserved and remain
analyzable: absence of `cpu_layout` means the legacy exclusive-core layout.
Those records must still show distinct core assignments. New shared-core
records require the same CPU in both groups and successful child exit evidence.
Schema version 2 reports the layout and validation scope explicitly; historical
`result.json` files are not overwritten by standalone analysis. Do not combine
the two layouts as evidence for the same experiment configuration.

The former `--swap-cpus` and `--drex-build-dir` options no longer apply. Neither
unit tests nor a built workload constitute physical acceptance evidence.

```sh
./experiments/run.sh cpu show \
  experiments/02-cpu-utilization/results/RUN_DIRECTORY
./experiments/run.sh cpu analyze \
  experiments/02-cpu-utilization/results/RUN_DIRECTORY
python3 -B experiments/02-cpu-utilization/test_experiment.py
```

Completed measurements return 0 by default, including acceptance FAIL; tables
and JSON keep the acceptance verdict separate from execution completion.
Add `--strict` to `run`, `show`, or `analyze` to return 1 for acceptance failure.
Configuration, execution, cleanup, and evidence errors return 2; interruption
of the runner returns 130. No automatic tuning,
retry-until-pass behavior, threshold relaxation, or rate normalization is used.

See the [common interface](../README.md#common-commands-and-output) for shared
command and table conventions. Shared helpers own presentation, dispatch,
topology and evidence transport, not workload, configuration, measurement,
analysis or device control.
