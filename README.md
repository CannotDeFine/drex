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
  connecting directly to device nodes.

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

- Run `drex demo` for a [three-node sharing demo](docs/sharing-demo.md).
  Add `--cuda` to run the primary queue on an actual NVIDIA GPU. Add
  `--uneven` to compare native weighted service with unequal batch costs.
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
| NVIDIA GPU support | Discovery, Client requests, and opt-in XSched CUDA UP execution implemented; lifecycle and throughput acceptance must be recorded per deployment |
| XSched integration | Launch-time and runtime weighted, work-conserving XQueue control implemented; GPU isolation remains unavailable and physical validation must be run per deployment |
| NPU, FPGA, DPU, and ASIC | Control-plane modeling implemented; hardware providers and validation require suitable devices |
| Persistence, authentication, and high availability | Planned |

The current runtime is not a hardened multi-tenant production service. It does
not yet provide Controller persistence, authentication, workload credentials,
or complete accelerator and network isolation. Do not expose it to an
untrusted network.

## Documentation

- **System design:** [Architecture](docs/architecture.md) and
  [Heterogeneous Resource Requirements](docs/requirements.md)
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
