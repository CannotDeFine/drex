# Node Deployment

The Agent defaults to TCP. `agent.rpc_transport` selects the outbound Controller
channel and `agent.listen_transport` independently selects its diagnostic
listener; each accepts `tcp` or `rdma`. Optional RDMA requires matching build
support and hardware. The node-local XSched connection remains unchanged.
See [RDMA transport](rdma.md) for prerequisites and negotiation/fallback limits.

DReX can build, package, and supervise an optional XSched CUDA runtime. XSched
remains an unmodified external project behind the Agent's scheduling adapter;
Controller, Client, and CPU-only builds do not depend on it. No service unit is
installed, and the launcher stays in the foreground.

## Build once

On the target Linux node, provide the normal DReX prerequisites, Python 3.10 or
newer, a C++20 compiler, and a CUDA Toolkit compatible with its NVIDIA driver:

```sh
./scripts/build_deps.sh --with-xsched=cuda
cmake --preset standard
cmake --build --preset standard
```

If the bRPC dependency toolchain is already installed, use
`./scripts/build_deps.sh --with-xsched=cuda --xsched-only` instead. The default
bootstrap without these options still builds only the core dependencies.

`cmake/xsched.lock.json` pins the upstream repository and full commit SHA.
Recursive submodule gitlinks pin XSched's own dependencies. Sources and build
outputs live under the ignored `3rdparty/build/xsched/<revision>/` directory;
the runtime is installed under `3rdparty/install/xsched/<revision>/`. Setting
`RPC_THIRD_PARTY_PREFIX` changes the installation parent, not the source cache.
The existing local `xsched/` reference tree is never used or modified.

The bootstrap rejects dirty or mismatched cached sources and unmanaged or
incomplete installations. A completed matching installation is reused, not
overwritten while running. If an interrupted installation needs recovery,
inspect that exact revision directory or select a new dependency prefix; the
script never deletes it automatically. Builds are separate from DReX's C++17
graph and do not patch upstream sources.

## Configure once, launch with one command

Copy [the example](../config/node.example.json) to an ignored local location:

```sh
mkdir -p build/node
cp config/node.example.json build/node/node.json
```

Edit the file before launching:

- Set `controller_address`, `node_id`, and the listen/advertise addresses for
  this machine. Loopback example addresses are not remotely reachable.
- Set `workspace_root`, `executable_root`, and `state_directory` to appropriate
  directories, and prepare their permissions. Relative paths resolve against
  the JSON file's directory, not the shell's working directory. There is no
  shell evaluation, tilde expansion, or environment-variable substitution.
- The example enables GPU-only execution and needs no cgroup delegation. To
  also offer CPU allocations, supply an already delegated cgroup v2
  `cgroup_root` with `cpuset`, `memory`, and `pids`; `task_pids_limit` applies
  only to tasks requesting CPU resources. The launcher does not create
  privileged delegations, change ownership, or install drivers. CPU-only mode
  (`xsched.mode=none`) still requires a valid cgroup root.
- For managed XSched, restrict the scheduler HTTP port using your existing
  firewall/network policy, then set `allow_remote_listener` to `true`. The
  pinned upstream xserver listens on **all IPv4 interfaces**, not just
  loopback, and its administrative HTTP endpoints are not authenticated.
  The launcher refuses managed startup without this explicit acknowledgement.

Then use:

```sh
./scripts/run_node.sh --config=build/node/node.json --check
./scripts/run_node.sh --config=build/node/node.json
```

`--check` validates the configuration, executables, libraries, and shim aliases
and prints the launch settings without starting anything. It does not prove
Controller connectivity, cgroup delegation, GPU availability, or HTTP port
availability. The Agent performs its normal runtime validation at startup.

The `agent` object accepts the Agent's operational flags using their existing
underscore names. Scheduler selection, library directory, and server address
are owned by the launcher and cannot be overridden there. Unknown fields,
duplicate JSON keys, gflags flag files, and shell command strings are rejected.
`agent_binary` can override the default source-tree `build/standard/agent/drex-agent`.
`xsched.prefix` can override the default locked installation, including when
using a custom dependency prefix. These path overrides can also be relative
to the configuration file.

## Scheduler modes and lifecycle

| `xsched.mode` | Behavior |
| --- | --- |
| `none` | Launch only the Agent with `scheduling_backend=none`; no XSched files or service needed. |
| `managed` | Launch this installation's `xserver UP <port>`, wait for policy 4, then launch the Agent. |
| `external` | Wait for an existing local server's policy 4, then launch the Agent; never start, reconfigure, or stop that server. |

The HTTP probe connects directly to `127.0.0.1`, ignoring HTTP proxy variables.
`xsched.port` defaults to 50000 and `startup_timeout_seconds` to 15. The launcher
sets XSched's library search path only for its xserver child. The existing
Agent adapter independently injects the shim path into GPU workloads; the
Agent itself does not inherit that interception directory from the launcher.

For your already running xserver, choose `external` and set `xsched.prefix` to
its installed runtime directory (the directory containing `lib/`). It must use
a compatible XSched build and run in the same IPC namespace as the workloads.

Ctrl+C or SIGTERM stops the Agent first, allowing normal task cleanup, and only
then stops the owned xserver with SIGINT. The launcher waits for Agent cleanup
instead of forcibly killing it after an arbitrary timeout. A failed managed
xserver leaves the Agent alive: backend health drains GPU admission without
disabling independently configured CPU execution. It is never automatically
restarted under running workloads. External server outages have the same
per-device admission behavior. Initial launcher startup still requires a ready
XSched server. Abrupt Agent or launcher death is not a substitute for task
cleanup: inspect task cgroups, workload process groups, and remaining processes before
restarting. This launcher is not a crash-recovery service manager.

XSched's pinned Linux implementation uses node-global SysV message queue key 1.
Managed mode refuses an occupied key or HTTP port and serializes DReX-managed
launchers in the same network/IPC namespaces. It does not delete stale queues
or kill existing processes. Do not start a manual xserver concurrently with a
managed launcher, or run separate managed launchers in different network
namespaces sharing one IPC namespace: upstream does not provide an atomic
non-destructive ownership protocol. A different HTTP port does not create an
independent scheduling domain. The current adapter still supports only one
visible GPU per Agent and provides weighted queues, not hardware isolation.

## Install together

After the optional dependency build, enable runtime packaging:

```sh
DREX_INSTALL_PREFIX="$(pwd -P)/build/install"
cmake --preset standard -DDREX_BUNDLE_XSCHED=ON
cmake --build --preset standard
cmake --install build/standard --prefix "$DREX_INSTALL_PREFIX"
"$DREX_INSTALL_PREFIX/bin/drex-node" --config=node.json
```

Use an installation prefix writable by the deploying user, or your normal
deployment privileges. `DREX_XSCHED_ROOT` can point CMake at a matching runtime
built under a custom dependency prefix. Configuration fails if its provenance
does not match the lock or required artifacts/notices are missing. The private
`libexec/drex/xsched/` directory contains xserver, shared libraries, CUDA shim
aliases, upstream license/notice files, and the recorded source revisions.
The two CUDA interception aliases are packaged as relative links to
`libshimcuda.so`, even if the source installation used absolute links. The
bundle therefore does not depend on the source machine's alias paths.
`drex-node` automatically locates the adjacent installed Agent and runtime.
An explicit `xsched.prefix` or `agent_binary` in the configuration overrides
these installed defaults; remove source-machine overrides when deploying.

Never place these `libcuda.so` aliases in the system library directory or
export their directory globally. XSched is built without embedded build-host
RPATHs; only its supervised processes and GPU workloads receive the private
runtime path. Core DReX bRPC/Protobuf dependencies and system libraries retain
the requirements in [the development guide](development.md#installation): this
is not a fully static or cross-distribution binary bundle.

Packaging retains the license and notice files present in the pinned source
trees; it does not grant additional rights to redistribute upstream binary
components. In particular, the pinned cuXtra subtree contains prebuilt archives
without a standalone license file. Review upstream distribution terms before
distributing the bundle outside your deployment.

The normal `scripts/check.sh` tests bootstrap policy and launcher behavior with
fake processes and temporary loopback services. It does not download XSched,
start a real scheduler, or run GPU workloads. Run the separate
[GPU acceptance procedure](gpu-acceptance.md) on each deployment before
claiming physical scheduling validation.
