# DReX

**Heterogeneous resource pooling and remote execution over bRPC.**

DReX is an independently implemented system for managing compute resources
across multiple device nodes. It provides a unified control plane for resource
discovery, admission, placement, leasing, execution, and accounting while
keeping hardware-specific behavior behind replaceable node-local interfaces.

DReX uses bRPC as its only first-party RPC transport. It does not depend on
XSched or other device schedulers for control-plane correctness; such systems
are optional execution backends.

## Architecture

DReX follows a Controller-Agent-Client architecture:

- **Controller** maintains the global resource-pool view, places tasks, owns
  allocation leases, and accounts for capacity.
- **Agent** runs on each device node, publishes local inventory, pulls work from
  the Controller, and enforces allocations through node-local providers and
  execution backends.
- **Client** submits and manages remote tasks through the Controller without
  connecting directly to device nodes. Compute sessions can send their data
  [straight to the Agent](docs/compute.md#send-data-directly-to-an-agent).

```text
                          resource pool

  drex-client  ───────>  drex-controller
                                ▲
                                │ registration, heartbeat,
                                │ command pull, task results
                    ┌───────────┼───────────┐
                    │           │           │
               drex-agent  drex-agent  drex-agent
                 node A      node B      node N
```

## Capabilities

- Extend the pool without changing it: [operators and new device types](docs/operators.md)
  are plug-in libraries. Applications ask for an operation such as
  `drex call auto thermal.hotspot` and DReX finds a device that offers it.
  Run `drex operators` to list what a pool can do.
- Run `drex demo` for a [three-node sharing demo](docs/sharing-demo.md).
  Add `--cuda` to run the primary queue on an actual NVIDIA GPU. Add
  `--uneven` to compare native weighted service with unequal batch costs.
- Run `drex pool --fairness --cuda` to compare two interactive clients
  before and after a live weight change. Add `--uneven` for twice the
  work per batch on A and compare the batch and multiply-accumulate rates.
- Try `drex pool --u55c-sim --elastic` for an offline [Alveo U55C kernel](docs/u55c.md)
  running as an explicitly labeled CPU reference, without changing the board.
  From a standard build, run `./demo-u55c --fairness --steps=2 --seconds=12`
  in the source root for the equal-work 2:1 to 3:1 simulation.
- Run `drex pool --cuda --reference --elastic` for a private job that
  grows from one worker to six, verifies every output and drains back
  to one. CPU and GPU run natively; `sim-*` workers use CPU references.
- Run `drex pool --cuda --reference --demo` for a [six-target exercise](docs/compute.md#exercise-a-private-pool).
  Search resident data, reweight two sessions, and watch a waiting client
  take the canceled client's slot. Four targets are CPU reference implementations.
  Use `drex pool --cuda --reference --coverage` to check model and tier
  coverage with verified workloads. See [compute acceptance](docs/compute-acceptance.md)
  for repeatable CPU and CUDA suites and physical hardware gaps.
- With an idle compute Agent in a trusted pool, use
  [`drex probe NODE`](docs/compute-provider.md#check-a-registered-agent)
  to verify products, ranking, timing and release on that exact node.
  Name several idle Agents in one command to check them in sequence
  and summarize six-kind coverage, e.g. `drex probe cpu-1 gpu-2`.
  On an approved test node, `drex probe gpu-2 --fairness` measures
  two competing jobs on the existing Agent.
- Use `drex capacity` for device tiers, available shares and pending demand.
  `drex sessions --follow` shows just the live compute jobs and their IDs.
  `drex compute auto` tries available native devices without queueing.
  Give interactive compute sessions a higher `--priority` when waiting;
  set `--weight` for the relative service share once running.
- Pause new sessions for [maintenance](docs/client.md#compute-node-maintenance)
  with `drex drain NODE --follow` and restore admission with `drex resume NODE`.
- [Remote compute prototype](docs/compute.md) with a C++ device API, CPU
  streaming and optional GPU sharing. Use `drex pool --cuda --reference --check`
  for two hardware and four explicitly simulated targets. The SDK uses CPU
  and optional cuBLAS backends. Run `python3 scripts/compute_demo.py cpu`
  after the standard build. No workspace or executable upload is needed.
- Use `drex predict` to [apply a local model](docs/python-compute.md#apply-a-local-model-to-a-table)
  or `drex nearest` to [match CSV rows](docs/python-compute.md#match-rows-from-two-local-tables).
  Both use the built-in [Python SDK](docs/python-compute.md).
  [Fit a small classifier](docs/python-compute.md#fit-a-classifier-from-your-own-rows)
  from a labeled CSV locally, then rank its outputs on the pool.
  Only selected numerical inputs go to the compute pool. The model example
  can [borrow idle native devices](docs/python-compute.md#discover-idle-native-workers)
  with `--burst auto`. For classifiers, [return just the top labels](docs/python-compute.md#return-just-the-highest-scores)
  with `drex predict MODEL.json --top 3`.
- A versioned resource model for CPU, GPU, NPU, FPGA, DPU, ASIC, custom
  accelerators, and heterogeneous network channels.
- Multi-node inventory, health tracking, admission control, placement, leases,
  and transactional resource accounting.
- Remote task submission, pool-status inspection, lookup, cancellation,
  waiting, runtime accelerator-share updates, and automatic rescheduling when
  capacity becomes available.
- Outbound Agent command pulling, allowing Clients, the Controller, and device
  nodes to run at separate network locations.
- A trusted-environment CPU execution path with constrained process lifecycle,
  resource enforcement, lease renewal, and restart-safe terminal reporting.
- Independent CPU and GPU requests on the same node, with per-device admission;
  GPU-only execution does not require CPU reservations or cgroup delegation.
- Optional per-task CPU-utilization limits enforced by cgroup v2 bandwidth
  control, with independent [CPU and GPU experiments](experiments/README.md).
- Linux CPU and NVIDIA GPU discovery, plus a DReX-owned adapter boundary for
  optional node schedulers such as XSched, with an opt-in
  [combined node deployment](docs/node-deployment.md) workflow.
- A unified development gate covering formatting, tests, sanitizers, static
  analysis, repository policy, and CUDA source validation.

## Project status

DReX is under active development. The current implementation provides a
complete multi-node CPU task lifecycle for trusted environments and validates
the heterogeneous control-plane model with deterministic tests.

| Area | Current status |
| --- | --- |
| Heterogeneous control plane | Implemented for six built-in compute kinds, custom resources, and network channels |
| Multi-node CPU execution | Implemented with cgroup v2 enforcement and repeatable acceptance coverage |
| Primitive compute sessions | Native CPU and cuBLAS execution, weighted sharing, runtime reweighting, and resident vector search across Agents; no XSched required |
| Plug-in operators | One contract on CPU, CUDA and the simulated U55C kernel with identical results; new device types added by library alone |
| Direct data path | Clients exchange up to 8 MiB per call directly with an Agent that advertises an address; the Controller keeps admission, leases and accounting and relays when there is no route |
| NVIDIA GPU support | Discovery, Client requests, and opt-in XSched CUDA UP execution implemented; lifecycle and throughput acceptance must be recorded per deployment |
| XSched integration | Launch-time and runtime weighted, work-conserving XQueue control implemented; GPU isolation remains unavailable and physical validation must be run per deployment |
| NPU, FPGA, DPU, and ASIC | Explicit CPU references and a [board provider ABI](docs/compute-provider.md); actual vendor integrations and hardware validation remain open |
| Persistence, authentication, and high availability | Planned |

The current runtime is not a hardened multi-tenant production service. It does
not yet provide Controller persistence, authentication, workload credentials,
or complete accelerator and network isolation. Do not expose it to an
untrusted network.

## Documentation

- **Everyday commands:** [Submit and watch a task with drex](docs/client.md#everyday-commands)
- **System design:** [Architecture](docs/architecture.md) and
  [Heterogeneous Resource Requirements](docs/requirements.md)
- **Extending DReX:** [Operators and new device types](docs/operators.md) and
  [Native compute providers](docs/compute-provider.md)
- **Public interfaces:** [Controller API](docs/controller-api.md),
  [Agent API](docs/agent-api.md), and [Client CLI](docs/client.md)
- **Node runtime:** [Resource Providers](docs/resource-providers.md),
  [Process Executor](docs/process-executor.md),
  [Scheduling Backends](docs/scheduling-backends.md), and
  [Task Result Outbox](docs/task-result-outbox.md)
- **Operations and validation:**
  [Multi-Node Acceptance](docs/multi-node-acceptance.md),
  [GPU Acceptance](docs/gpu-acceptance.md), [Experiments](experiments/README.md),
  and [Development Guide](docs/development.md)
- **Contributing:** [Development Workflow](docs/workflow.md),
  [Git Guidelines](docs/git-guidelines.md), and
  [CONTRIBUTING.md](CONTRIBUTING.md)

Reproducible DReX experiments live under `experiments/`, with independent
workloads, configuration, and results per experiment. Each experiment documents
its required hardware, toolchains, and validation scope.
