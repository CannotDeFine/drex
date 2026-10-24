# Optional RDMA RPC Transport

## Scope and defaults

DReX keeps bRPC as its only production RPC runtime. TCP remains the build and
runtime default. An RDMA-capable build may request RDMA independently for:

| Component | Flag | Connection |
| --- | --- | --- |
| Client | `--rpc_transport=tcp` or `rdma` | Client to Controller |
| Controller | `--rpc_transport=tcp` or `rdma` | Shared Controller listener |
| Agent | `--rpc_transport=tcp` or `rdma` | Agent to Controller, including heartbeat, command pull and task reports |
| Agent | `--listen_transport=tcp` or `rdma` | Local Agent diagnostic listener, independent of outbound RPCs |

No protobuf package, message field, scheduling rule or resource reservation is
changed. HTTP requests to node-local XSched and SSH experiment setup remain
unchanged; they are not RDMA data paths. An inventory channel labelled RDMA is
not evidence that an RPC uses RDMA, nor does an RPC option reserve fabric
bandwidth. This feature does not provide file upload, bulk task-data transport,
RDMA Read/Write APIs, GPU memory registration or GPUDirect RDMA.

## Dependency and build requirements

The dependency lock selects bRPC 1.18.0, including its RDMA negotiation and
concurrency fixes. DReX's optional adapter uses this version's `socket_mode`
API, not the former `use_rdma` field. No third-party implementation is patched.
The normal bootstrap explicitly builds bRPC with `WITH_RDMA=OFF`; TCP-only
builds need no verbs headers, verbs library or RDMA device. Existing TCP-only
1.14.1 installations remain usable for local TCP development; rebuild pinned
dependencies before releasing the upgraded dependency or enabling RDMA.

On Linux, install the host's RDMA driver and userspace verbs development
package through the operator's usual deployment process. RDMA endpoints need
compatible active ports and a suitable InfiniBand/RoCE fabric. DReX does not
install drivers, load kernel modules, configure switches or change permissions.

Initialize the pinned submodules, then opt into both dependency and application
support:

```sh
git submodule update --init --recursive 3rdparty/brpc 3rdparty/protobuf
./scripts/build_deps.sh --with-rdma
cmake --preset standard -DDREX_ENABLE_RDMA=ON
cmake --build --preset standard
```

The bootstrap verifies initialized direct sources against the dependency lock
and preserves their checkout revisions, including pending gitlink upgrades.
It does not reset verified sources to an older superproject index.

`--with-rdma` may be combined with `--with-xsched=cuda`, but not with
`--xsched-only`. Application configuration checks the selected library's
adjacent `pkgconfig/brpc.pc` version and compile-links the required RDMA
symbols/API. Old version metadata, a TCP-only library, missing verbs development
files, or unsupported APIs/symbols fail configuration rather than silently
disabling the requested feature. This is not a general C++ ABI identity check:
use headers and libraries from the same installation. No device is needed
merely to compile the RDMA build.
The compile/link probe honors the discovered gflags and LevelDB include
directories, including installations outside the bRPC dependency prefix.

Use separate dependency prefixes and build directories when keeping TCP-only
and RDMA-capable installations side by side. Do not point an existing build
cache at an incompatible library/header pair. An RDMA-enabled static bRPC also
requires its verbs dependency even when a particular process selects TCP;
configure that prefix with `DREX_ENABLE_RDMA=ON` and leave runtime flags at TCP.
To return a prefix to a TCP-only build, rerun the normal bootstrap and configure
with `DREX_ENABLE_RDMA=OFF`. The explicit dependency `WITH_RDMA=OFF` prevents
an old CMake cache from retaining RDMA accidentally.

## Runtime configuration

Start an RDMA-capable Controller on an address reachable through the RDMA
fabric. The addresses below are examples, not detected interfaces:

```sh
./build/standard/controller/drex-controller \
  --listen_address=192.0.2.10:8070 --rpc_transport=rdma

./build/standard/client/drex nodes \
  --controller_address=192.0.2.10:8070 --rpc_transport=rdma
```

An Agent can use RDMA outbound while keeping its own listener on TCP. Add these
fields to its existing node configuration:

```json
{
  "agent": {
    "node_id": "device-node",
    "controller_address": "192.0.2.10:8070",
    "rpc_transport": "rdma",
    "listen_transport": "tcp",
    "listen_address": "192.0.2.20:8063",
    "advertise_address": "192.0.2.20:8063"
  },
  "xsched": {"mode": "none"}
}
```

CPU cgroup and GPU XSched execution settings remain independent; retain the
rest of a node's existing configuration. An ordinary Client may still use TCP
against an RDMA-capable Controller. A Controller in TCP-only mode cannot
establish an RDMA data path; bRPC may negotiate TCP fallback instead.

The shared adapter rejects unknown transport names and requests on a binary
built without RDMA. Before requesting RDMA initialization, it checks for an
accessible active verbs port 1, matching the pinned backend's default automatic
device/GID and port selection. These checks do not prove remote reachability,
GID compatibility, memory registration, QP allocation or successful negotiation.
Device, port/GID overrides and automatic per-fabric routing are not exposed in
this first implementation; unsuitable multi-fabric deployments must not assume
the automatically selected port is correct.

bRPC registers pinned host memory and allocates queue pairs when RDMA starts.
The pinned defaults include a 1 GiB initial memory pool and prepared QPs;
provide sufficient RAM, locked-memory allowance and driver resources. DReX
does not raise `RLIMIT_MEMLOCK` or grant capabilities. bRPC initialization can
still fail after the lightweight device probe. A successful probe is not a
guarantee that the process can initialize the backend.

## Negotiation and evidence

`rdma` means **request RDMA with bRPC's negotiation/fallback semantics**. It is
not a strict RDMA-only guarantee. Missing build support or no accessible active
port is an explicit startup error; peer negotiation or resource failures inside
bRPC may still fall back to TCP. Logs identify the requested policy and state
`actual_transport=unverified`. The Client writes the same warning to stderr so
protobuf JSON on stdout remains unchanged. DReX deliberately does not infer the
actual transport from the requested option or inspect private bRPC structures.

Physical acceptance must retain evidence from the actual long-lived Agent RPC
connection, not an unrelated HTTP inspection connection. With the pinned
bRPC diagnostics, inspect Controller `/connections` to identify the Agent's
socket and `/sockets/<SocketId>` for that socket. A negotiated RDMA connection
shows `rdma_state=ON` and its handshake/window state in the RDMA section;
an empty RDMA section or a TCP connection is not RDMA evidence. These built-in
diagnostics are operator-only and must not be exposed to untrusted networks.
Retain socket/peer identity and matching NIC counters or fabric telemetry while
exercising registration, heartbeat, task operations and failures. A successful
Client command alone does not establish that the data used RDMA.

bRPC uses TCP for the initial RDMA handshake even when later RPC payloads use
RDMA. RoCEv2 itself uses UDP/IP encapsulation; RDMA is not synonymous with
"no IP". Ordinary SSH port forwarding, Tailscale connectivity and the local
veth-only experiment topology do not establish an RNIC-backed RDMA fabric.
Do not reclassify existing TCP CPU/GPU results as RDMA measurements. A software
RDMA setup may validate integration but is not physical RNIC performance proof.

## Validation boundary

`scripts/check.sh` includes deterministic option/probe tests, invalid-flag CLI
tests, dependency bootstrap wiring and node-config validation. RDMA unit tests
inject readiness outcomes and do not initialize RDMA hardware. Existing TCP
integration suites must continue to pass with both build variants.

Compile and test an RDMA-enabled build with a compatible dependency prefix;
then validate actual negotiation on two suitable device hosts. Neither the
build, injected probes, local namespaces nor a successful TCP fallback is
physical RDMA acceptance. This implementation adds optional RPC integration;
physical link and performance validation remain deployment-specific.

For a separately configured build, the same development gate can include its
configure/build/tests using `DREX_RDMA_BUILD_DIR` (an existing RDMA-enabled build
for this checkout). The gate enables `BUILD_TESTING` even if the directory was
configured without tests, and fails if no tests are discovered or any test
fails. Unset it for normal TCP development; that optional variant is explicitly
reported as skipped. Example:

```sh
DREX_RDMA_BUILD_DIR=build/rdma ./scripts/check.sh
```

References: [bRPC RDMA](https://github.com/apache/brpc/blob/1.18.0/docs/en/rdma.md),
[bRPC 1.18.0 release](https://github.com/apache/brpc/releases/tag/1.18.0),
[NVIDIA RoCE](https://networking-docs.nvidia.com/doca/archive/3-4-0/rdma-over-converged-ethernet).
