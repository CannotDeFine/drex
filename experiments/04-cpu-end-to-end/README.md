# Experiment 04: CPU End-to-End Utilization

## Question and acceptance

Does a CPU-utilization request survive the complete public Client -> Controller
-> Agent -> real cgroup v2 execution path, with correct cleanup and reusable
pool capacity?

Two identical single-threaded workloads request one exclusive logical CPU and
64 MiB each, at 25% and 75% CPU-time ceilings. The Agent advertises exactly two
delegated CPUs and a 128 MiB pool memory budget. Each workload records process CPU time using
`CLOCK_PROCESS_CPUTIME_ID` and elapsed time using device `CLOCK_MONOTONIC`.
Discard the first and last windows, include elapsed sampling/CSV-flush gaps,
and reject gaps longer than one 100 ms quota period. Require for each workload:

```text
observed_util = process_cpu_seconds / elapsed_seconds
relative_error = abs(observed_util / requested_util - 1)
PASS when relative_error <= 0.05
```

The experiment also requires:

- submitted request, actual argv/workspace, running allocation and terminal
  placement to agree, with kernel group names bound to allocation IDs;
- real `cpu.max`, CPU-set, memory and PID-limit readback to match the grant;
- the workload PID to belong to the Agent-created cgroup;
- both measured tasks to reach `SUCCEEDED`, with no active allocation;
- no task processes or cgroups remaining after completion;
- a two-core/full-memory task to start and reach `CANCELED` through the Client;
- the same full capacity to be allocated again and finish successfully;
- no remaining task processes or cgroups after cancellation and recovery.

Throughput is retained and displayed but is not an acceptance ratio: the tasks
run on different exclusive cores, whose frequency and throughput per CPU
second can differ. Experiment 02 separately proves same-core 25:75 throughput
with cgroup quotas. DReX still reserves CPU cores exclusively; this experiment
does not implement fractional shared-core placement or runtime CPU-share changes.

## Build and run

Build the DReX runtime and this independent workload on the appropriate hosts:

```sh
cmake --preset standard
cmake --build --preset standard --parallel 4
./experiments/run.sh cpu-e2e build
./experiments/run.sh cpu-e2e check
./experiments/run.sh cpu-e2e run --strict
```

Run as the ordinary checkout owner. Local `run` requests sudo for a fresh
temporary systemd scope with `cpu cpuset memory pids` delegation, selects two
different physical cores, and drops back to that user. It installs no service
and changes no existing Agent or scheduler. Keep the selected cores and their
SMT siblings otherwise idle. The default measurement is 75 seconds in 5-second
windows; `--duration-seconds=30` is the shortest supported measurement.

Like the other experiments, control and device run in separate network, PID
and mount namespaces connected by veth. Controller and Client stay on control;
Agent, workload, cgroup inspection and measurement stay on device. Only the
Agent creates task groups and writes quotas. The test helper reads kernel
state and submits/cancels work through the public Client. Source hashes and
checksummed evidence transfer follow the [common topology](../README.md#two-node-execution).

Requirements: a C++17 compiler, CMake 3.22+, Python 3.10+, Linux cgroup v2 with
`cgroup.kill`, systemd, and user/network/IPC/PID/mount namespaces. Local namespace
setup additionally needs `unshare`, `nsenter`, `ip`, and `mount`. CUDA and XSched
are not needed. `check` validates control-side configuration and executables;
it cannot establish that device-side cgroup delegation or quota execution works.

## Two physical hosts

Prepare matching experiment sources on both hosts. Build Controller and Client
on control, and Agent and the CPU workload on device. On device, hold a new
scope open:

```sh
sudo systemd-run --scope --quiet \
  --unit="drex-cpu-experiment-$(date +%s)-$$" \
  --property='Delegate=cpu cpuset memory pids' \
  /usr/bin/python3 -B "$PWD/experiments/04-cpu-end-to-end/delegate.py" \
  --uid="$(id -u)" --gid="$(id -g)" --prepare-only
```

Copy its printed task-root path. On control, run with device-host paths and
addresses reachable on the trusted network:

```sh
./experiments/run.sh cpu-e2e run --strict \
  --device-host=cpu-node \
  --device-root="${DREX_DEVICE_ROOT:?Set the device checkout path}" \
  --cgroup-root="${DREX_DEVICE_CGROUP_ROOT:?Set the printed device task-root path}" \
  --controller-address=100.64.0.10:18070 \
  --device-address=100.64.0.20
```

Use `--device-build-dir` and `--drex-build-dir` for independently built runtime
locations. SSH uses existing trusted host keys. No XSched listener is created.
For a custom per-task memory setting, supply twice that value as
`delegate.py --memory-bytes=BYTES` on the device; the runner verifies this pool
limit before starting the Agent. An explicitly supplied `--cgroup-root` likewise
requires exactly two CPUs and that aggregate `memory.max` limit.
After the run ends, Ctrl+C the device preparation terminal. Never use a live
Agent's cgroup root; the runner refuses a nonempty task subtree.

## Evidence and exit codes

Each new result directory contains configuration, binary hashes, node inventory,
submitted/running/final public task records, CPU CSV files, kernel readback,
completion/cancellation/recovery cleanup snapshots, and the Agent log. Control
retains its own Controller log and independently recomputes acceptance after
checking file sizes and SHA-256 checksums. Use the same inspection commands:

```sh
./experiments/run.sh cpu-e2e show RUN_DIRECTORY
./experiments/run.sh cpu-e2e analyze RUN_DIRECTORY --strict
```

Tables expand to fit content and show CPU-time errors and lifecycle checks.
Completed acceptance failures return 0 by default or 1 with `--strict`;
configuration, execution or incomplete-evidence failures return 2, and operator
interruption returns 130. Physical acceptance requires running this procedure
with real delegated cgroups. Unit tests use synthetic evidence and do not claim
that hardware validation passed.
