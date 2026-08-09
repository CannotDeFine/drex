# Agent API

## Scope

Each device node runs one `drex-agent`. It connects outbound to the global
Controller for registration and heartbeats and serves the node-local
`drex.agent.v1.AgentService` through bRPC. The current v1 Agent service is an
operational status API; it does not accept tasks or allocation authority.

The listen address and advertised address are intentionally separate. For
example:

```sh
./build/standard/agent/drex-agent \
  --controller_address=10.0.0.10:8070 \
  --node_id=device-node-a \
  --listen_address=0.0.0.0:8063 \
  --advertise_address=10.0.0.11:8063
```

`listen_address` is the local bind address. `advertise_address` is stored in
Controller inventory and must be reachable by future pool clients and
Controller-to-Agent calls.

## Opt-in CPU execution

Task execution remains disabled by default. A trusted deployment enables the
complete outbound command loop only after its service manager delegates an
empty cgroup v2 subtree with `cpuset`, `memory`, and `pids` controllers:

```sh
./build/standard/agent/drex-agent \
  --controller_address=10.0.0.10:8070 \
  --node_id=device-node-a \
  --listen_address=0.0.0.0:8063 \
  --advertise_address=10.0.0.11:8063 \
  --enable_task_execution \
  --workspace_root=/srv/drex/workspaces \
  --executable_root=/srv/drex/bin \
  --state_directory=/var/lib/drex \
  --cgroup_root=/sys/fs/cgroup/drex-agent \
  --task_pids_limit=256
```

The workspace and executable roots must be existing absolute directories. The
state directory is absolute and contains the exclusively locked,
restart-recoverable `task-results` outbox. The Agent pulls launch and cancel
commands from the Controller, executes shell-free processes, persists terminal
results, reports them until acknowledged, and releases Controller capacity.

The cgroup root must be an existing absolute directory on a cgroup v2
filesystem. It must be exclusively delegated to this Agent, contain no
unrelated child cgroups, and allow the Agent to enable controllers, create task
children, configure their control files, and attach processes. Startup creates
and removes a probe cgroup and fails closed if any operation is unavailable.
Stale `drex-task-*` groups from a previous Agent process are killed and removed
before the node registers.

This composition is deliberately CPU-only. Without an explicit scheduling
backend the Agent advertises only the discovered online CPU IDs that also
belong to the delegated cpuset, plus node memory. Every task must reserve at
least one CPU and a positive number of memory bytes. It also rejects accelerator
or network allocations defensively if one reaches the executor.

The task cgroup applies assigned CPUs through `cpuset.cpus`, copies the delegated
NUMA memory-node set, writes `memory.max`, disables task swap, enables group OOM
handling, and applies the configured `pids.max`. The direct child joins through
a pre-opened `cgroup.procs` file before `execve`, closing the launch-time race.
On normal exit, cancellation, lease expiry, or Agent shutdown, the Agent kills
remaining descendants and does not report a terminal result until the cgroup is
empty and removed.

This is resource enforcement, not yet an untrusted multi-tenant sandbox. Tasks
still share the Agent's operating-system credentials and host namespaces;
filesystem namespace confinement, credential separation, seccomp, output
capture, authentication, device-node isolation, and Controller persistence
remain absent.

When execution is disabled, the Agent may still report discovered accelerator
and network inventory for inspection, but registers `accepts_tasks=false`.
Controller placement skips that node, preventing a status-only Agent from
holding an allocation it will never pull.

## Status semantics

`GetStatus` returns the stable node ID, the current Agent process instance ID,
the last acknowledged heartbeat generation, and the current Controller
connection state:

- `STARTING`: the runtime has not completed its first Controller call;
- `REGISTERED`: the latest registration or heartbeat succeeded;
- `RETRYING`: the latest Controller call failed and will be retried;
- `STOPPED`: the runtime has stopped.

When state is `RETRYING`, `last_error_code` and `last_error` describe the latest
failure. A DReX Controller application error uses a stable
`drex.control.v1.ErrorCode`; other values may be bRPC or operating-system
transport errors. Callers must not parse error text for control flow.

## Protocol compatibility and security

`drex.agent.v1` is a new versioned protobuf package, so it changes no existing
wire fields. Within v1, field numbers and enum values are never reused; an
incompatible redesign requires a new package version. Generated protobuf files
remain build artifacts and are not committed.

The current service has no authentication or authorization. `GetStatus` also
exposes operational error text, so the endpoint must remain on a trusted
resource-pool network. Task commands travel only through the outbound
Controller channel and are bound to the node, Agent instance, allocation, and
lease, but transport authentication is still required before untrusted use.
