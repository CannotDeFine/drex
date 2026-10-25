# Multi-node CPU acceptance

## Scope

This procedure validates the current trusted-network deployment boundary: one
Controller, at least two execution-enabled CPU Agents, and a Client on a
separate host. It does not exercise GPU workloads, authentication, Controller
persistence, or network-bandwidth enforcement.

The automated integration test `multi_node_execution_test` covers two Agent
sessions using one bRPC Controller, real child-process launch, capacity-driven
placement on both nodes, remote cancellation, heartbeat loss, lease expiry,
resource release, old-instance fencing, and replacement-Agent execution. It
uses an unprivileged isolation adapter; every deployed Agent still performs the
real cgroup v2 capability probe before registering as execution capable.

For real kernel CPU-utilization enforcement, run the independent
[CPU end-to-end experiment](../experiments/04-cpu-end-to-end/README.md). It uses
separate control/device roles on one machine or two physical hosts, checks
25%/75% CPU-time ceilings through the public Client, and verifies cancellation
and reusable capacity. It complements this two-Agent placement acceptance;
it does not replace it or establish same-core sharing in DReX.

## Deployment prerequisites

- Build the same DReX revision on the Controller, Agent, and Client hosts.
- Keep every endpoint on a trusted network until authentication is implemented.
- Give every Agent a stable, unique `node_id` and a pool-reachable advertised
  address.
- Prepare an exclusive empty cgroup v2 subtree per Agent with `cpuset`,
  `memory`, and `pids` delegated.
- Create the same absolute acceptance working directory and executable path on
  every participating Agent. These are Agent-host paths, not Client-host paths.
- Choose an executable that accepts a duration in seconds as its first
  argument, such as `/usr/bin/sleep`, and include it in each Agent's configured
  executable root.

Before deployment, use `drex-controller --helpfull`, `drex-agent --helpfull`,
and `drex-client --helpfull` to inspect the flags supported by the exact binary
revision installed on each host.

Start the Controller on its host:

```sh
./build/standard/controller/drex-controller \
  --listen_address=0.0.0.0:8070 \
  --heartbeat_timeout_ms=5000 \
  --maintenance_interval_ms=200
```

Start one Agent on each device host. The two hosts may use the same local port
and filesystem layout, but their node IDs, advertised addresses, state
directories, and cgroup roots are node-local and must not be shared:

```sh
DREX_NODE_ROOT="$(pwd -P)/deploy/cpu-node-a"

./build/standard/agent/drex-agent \
  --controller_address=10.0.0.10:8070 \
  --node_id=cpu-node-a \
  --listen_address=0.0.0.0:8063 \
  --advertise_address=10.0.0.11:8063 \
  --heartbeat_interval_ms=1000 \
  --enable_task_execution \
  --workspace_root="$DREX_NODE_ROOT/workspaces" \
  --executable_root="$(dirname -- "$(command -v sleep)")" \
  --state_directory="$DREX_NODE_ROOT/state" \
  --cgroup_root="${DREX_CGROUP_ROOT:?Set the delegated cgroup root for this Agent}"
```

Use `cpu-node-b`, the second host address, its own state directory, and its own
delegated cgroup root for the second Agent. Prepare the workspace directories
under each node's chosen deployment root before starting its Agent.

From the Client host, confirm that both Agents are visible and accepting work:

```sh
drex-client nodes --controller_address=10.0.0.10:8070
```

Investigate `health`, `accepts_tasks`, and `workload_health_error` before
submitting work. During later steps, `drex-client tasks` provides a pool-wide
view without contacting either Agent directly.

## Automated pool smoke test

From the Client host, set `DREX_DEVICE_WORKING_DIRECTORY` and
`DREX_DEVICE_EXECUTABLE` to the prepared absolute working directory and
executable shared by both Agents' filesystem layouts, then run. Do not resolve
these paths from the Client's own checkout:

```sh
./scripts/accept_multi_node.sh \
  --controller-address=10.0.0.10:8070 \
  --working-directory="${DREX_DEVICE_WORKING_DIRECTORY:?Set the Agent-host working directory}" \
  --executable="${DREX_DEVICE_EXECUTABLE:?Set the Agent-host sleep executable}" \
  --cpu-core-count=8 \
  --memory-bytes=67108864
```

The script submits holding tasks until allocations contain two distinct node
IDs. If submission initially returns `PENDING`, it polls that task until the
Controller assigns a node or the state timeout expires. It then waits until
every submitted task is running, cancels them through the Controller, and
requires every task to reach `CANCELED`. It never contacts an Agent directly
and always attempts to cancel submitted tasks on exit.

Choose `--cpu-core-count` large enough that one node fills before
`--max-tasks` is reached, but no larger than the smallest participating Agent.
Use `--client-binary` when the Client executable is not in the standard build
directory. `--help` lists all timeouts and limits.

## Node-loss and replacement check

After the smoke test passes:

1. Use `drex-client submit` to start long holding tasks with the same resource
   sizes. Submit enough tasks for their returned allocations to name both node
   IDs, and record those task IDs.
2. Stop one Agent before its holding task exits, without stopping the
   Controller or the other Agent.
3. Wait longer than both the heartbeat timeout and task lease, then query the
   recorded tasks with `drex-client get`. The affected
   task must become `EXPIRED`; tasks on the surviving node remain independent.
4. Restart the stopped Agent with the same `node_id`. Its generated instance ID
   changes, so the Controller accepts it only after the old node is stale and
   its allocation is released.
5. Run the smoke test again and confirm allocations once again name both node
   IDs.

Do not stop or restart existing remote services through this acceptance script.
The operator or deployment system owns host access; this script stays limited
to the public Client-to-Controller API. The independent numbered
[experiments](../experiments/README.md#two-node-execution) may use opt-in SSH to
launch and collect their own temporary device workers, never to control an
existing host service. Actual GPU task operations still use the public Client.
