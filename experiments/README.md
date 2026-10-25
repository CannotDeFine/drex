# DReX Experiments

This directory contains reproducible experiments for DReX and its backend mechanisms.
Each numbered directory owns its workload, configuration, build entrypoint,
runner, analysis, tests, and documentation.

| Experiment | Question |
| --- | --- |
| [01: GPU utilization](01-gpu-utilization/README.md) | Do identical concurrent CUDA workloads achieve a throughput ratio within 5% of their requested 25:75 shares? |
| [02: CPU utilization](02-cpu-utilization/README.md) | Do identical CPU workloads sharing one core with separate 25% and 75% cgroup time quotas achieve a throughput ratio within 5% of 1:3? Backend-only, not DReX end-to-end acceptance. |
| [03: GPU runtime share](03-gpu-runtime-share/README.md) | Do the same running tasks reverse throughput ratios when their GPU shares change from 25:75 to 75:25, with both steady phases within 5%? |
| [04: CPU end-to-end](04-cpu-end-to-end/README.md) | Do public DReX CPU requests enforce 25%/75% CPU-time quotas within 5%, release resources on completion/cancellation, and permit full-pool reuse? Exclusive-core execution. |

## Common commands and output

From the repository root, use the same actions for either device:

Selectors are `cpu` (shared-core backend), `cpu-e2e` (DReX exclusive-core
acceptance), `gpu` (static weights), and `gpu-switch` (runtime weight exchange).
All support the actions below. For example:

```sh
./experiments/run.sh gpu-switch build -DCMAKE_CUDA_ARCHITECTURES=70
./experiments/run.sh gpu-switch check
./experiments/run.sh gpu-switch run
```

Use `./experiments/run.sh cpu-e2e build`, `check`, and `run --strict` for
product-level CPU quota acceptance. It measures each task's CPU time relative
to its own requested ceiling; cross-core throughput ratios are diagnostic.

| Action | CPU | GPU |
| --- | --- | --- |
| Build the workload | `./experiments/run.sh cpu build` | `./experiments/run.sh gpu build` |
| Check local prerequisites | `./experiments/run.sh cpu check` | `./experiments/run.sh gpu check` |
| Run a measurement | `./experiments/run.sh cpu run` | `./experiments/run.sh gpu run` |
| Show a stored result as tables | `./experiments/run.sh cpu show RUN_DIRECTORY` | `./experiments/run.sh gpu show RUN_DIRECTORY` |
| Recompute analysis as JSON | `./experiments/run.sh cpu analyze RUN_DIRECTORY` | `./experiments/run.sh gpu analyze RUN_DIRECTORY` |

Run as the ordinary checkout owner. Every `run` now separates control and device
roles; see [Two-node execution](#two-node-execution). Local CPU runs request sudo
only to create a temporary delegated scope, then drop privileges. A check or
stored-result display never prepares a scope or starts a workload.
`check` validates control-side files and experiment settings; device prerequisites
are validated on the device at launch. The control host needs neither CUDA nor
the workload binary. Build workloads separately on the device.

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

## Two-node execution

Every experiment has two roles, even when running on one physical machine:

| Role | GPU / GPU switch | CPU |
| --- | --- | --- |
| Control | Controller, public DReX Client, orchestration, collected results | Orchestration and collected results; no DReX execution claim |
| Device | Agent, managed XSched, CUDA workload, sampling, queue/process inspection | Delegated cgroups, CPU workloads, kernel readback and sampling |

For `cpu-e2e`, control owns the Controller and public Client, and device owns
the Agent, two exclusively allocated CPUs, workloads and cgroup readback. It
uses the same network separation and evidence transfer, without XSched. See
the [experiment 04 procedure](04-cpu-end-to-end/README.md) for scope preparation
on two physical hosts; its task root requires two CPUs, unlike experiment 02.

The device never invokes the DReX Client or starts a Controller. It requests
public Client operations through the auxiliary role channel; the control role
executes the Client locally and returns its response. Actual task submission,
state queries and GPU share changes still use bRPC between Client/Controller
and Controller/Agent. The auxiliary pipe/SSH stream only coordinates test
setup and copies evidence; it is not a new production RPC or file-upload API.
CPU experiment 02 remains cgroup-backend-only in both modes.

### Local simulation

The existing commands now create two private network namespaces joined by a
temporary veth pair: control `10.203.0.1`, device `10.203.0.2`. These addresses
exist only inside the new namespaces; no host interface, route, firewall rule,
system service or external XSched instance is modified. This requires Linux
unprivileged user/network/IPC/PID/mount namespaces, `unshare`, `nsenter`, `ip`,
and `mount`, including for CPU runs. No SSH server or root network setup is
required locally. CPU delegation is the sole sudo step.

```sh
./experiments/run.sh gpu run
./experiments/run.sh cpu run
./experiments/run.sh gpu-switch run
```

Each role has a different result/workspace tree. Local mount namespaces hide
the other role's result tree: the control role cannot inspect device CSVs or
readiness markers directly. Only the device reads `/proc`, cgroups, GPU state,
or XSched queues. Device clocks define start barriers, sample windows and GPU
share-switch observation times. No control-host monotonic timestamp is compared
with a device-host timestamp.

### Two physical machines

Prepare matching experiment sources on both machines. Build Controller and
Client on the control host, and Agent, XSched and the selected CUDA workload on
the GPU device. CPU devices need only their standalone workload, toolchain and
cgroup support. Do not copy a CMake build tree between hosts. Configure trusted
SSH access and verify host keys beforehand; the runner uses noninteractive SSH
and never disables host-key verification or installs an SSH server. Source
hash disagreement fails before measurement.

For GPU experiments, supply a control interface reachable from the device and
the device's interface address. The addresses below are examples to replace
with your own private or Tailscale addresses; the checkout paths may differ:

```sh
./experiments/run.sh gpu run \
  --device-host=gpu-node \
  --device-root="${DREX_DEVICE_ROOT:?Set the absolute device checkout path}" \
  --controller-address=100.64.0.10:18070 \
  --device-address=100.64.0.20 \
  --allow-device-listener
```

Use the same options with selector `gpu-switch`. `--drex-build-dir` selects
the control build; `--device-build-dir` selects the independently built device
runtime (default: DEVICE_ROOT/build/standard). The Controller binds the supplied
control address, and the Agent binds the supplied device address on port 18063.
The managed XServer uses port 50000. SSH GPU workers retain the host network;
XSched's unauthenticated listener must be restricted by existing network or
firewall policy. `--allow-device-listener` explicitly acknowledges this exposure;
do not use it on an unrestricted public interface. No firewall is changed and
no existing service is stopped. Occupied ports or a busy GPU fail the run.

For a remote CPU run, first hold a new scope in a device-side terminal:

```sh
sudo systemd-run --scope --quiet \
  --unit="drex-cpu-experiment-$(date +%s)-$$" \
  --property='Delegate=cpu cpuset memory pids' \
  /usr/bin/python3 -B "$PWD/experiments/02-cpu-utilization/delegate.py" \
  --uid="$(id -u)" --gid="$(id -g)" --prepare-only
```

Keep that terminal open, copy its printed task-root path, then run on control:

```sh
./experiments/run.sh cpu run \
  --device-host=cpu-node \
  --device-root="${DREX_DEVICE_ROOT:?Set the absolute device checkout path}" \
  --cgroup-root="${DREX_DEVICE_CGROUP_ROOT:?Set the printed device task-root path}"
```

After the run has stopped and task groups have been removed, Ctrl+C the device
preparation terminal. No persistent service or passwordless sudo is required.
Never supply a live Agent's cgroup root.

### Evidence and validation

Console tables and 5% acceptance formulas are unchanged. A control-side run
directory contains copied device evidence plus `topology.json` and
`control/metadata.json`; GPU runs also contain `control/controller.log`.
Each transferred regular file has a size and SHA-256 check, bounded file/count
limits, and a path confined to the new run directory. Symlinks, duplicate paths,
incomplete transfers and disconnected peers fail explicitly. Original device
evidence is retained; no old result is overwritten or automatically deleted.

The control role independently recomputes analysis from the collected files.
`control/analysis.json` stores this recomputation. `topology.json` records both
roles, network identity, transport, transfer checksums and completion. `show`
and `analyze` refuse incomplete or modified transported evidence. Historical
local records without topology metadata remain readable, but do not prove role
separation. An error record is still retained for diagnosis even if startup or
collection fails. A successful local simulation is not a substitute for final
two-machine acceptance with actual routing, firewall and runtime differences.

Deterministic transport tests run in the development gate. An additional
hardware-free check exercises actual namespaces, TCP and separate evidence:

```sh
DREX_EXPERIMENT_NETWORK_TESTS=1 python3 -B experiments/test_topology.py
```

The production-startup fixtures require the standard Controller/Client/Agent
binaries. They supply simulated busy-GPU metadata and stop before Agent, XSched
or GPU workload startup. Temporary Controllers run only inside private test
networks; no existing host service or host networking is changed.

## Independence rules

- Name directories `NN-short-description` and keep their implementation local.
- Do not import another experiment's scripts, configuration, binaries, or data.
- Command dispatch, presentation, role transport, and topology setup are shared.
  `topology.py`, `device_worker.py`, and `role_transport.py` do not implement
  workloads, sampling, device-specific controls, or acceptance formulas.
  Each numbered experiment owns those behaviors and imports no other experiment.
- Use the public DReX Client and the supported Agent launcher to exercise DReX.
  The built runtime and pinned scheduling backend are shared prerequisites.
  A backend-only experiment may omit them, but must explicitly label its
  limited scope in documentation, console output, and machine-readable results.
- Keep builds under each experiment's `build/`. Control results go under its
  `results/`; device originals go under `.cache/experiment-devices/`.
  Runs own fresh workspace, snapshots, logs, and raw data; GPU runs additionally
  own fresh Controller and Agent state.
- Use two private network namespaces for local runs and a device-private IPC,
  PID, and mount namespace. SSH GPU runs use the device host network with an
  explicit unauthenticated-listener acknowledgement. Supervise only owned
  processes and stop the device before the Controller.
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
