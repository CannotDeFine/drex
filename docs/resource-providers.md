# Resource Providers

## Scope

The Agent inventory layer discovers node-local hardware and converts it into
the shared DReX resource model. Discovery itself does not register nodes, send
heartbeats, enforce allocations, or assign scheduling tiers automatically.
Those concerns remain separate so providers can be tested without a Controller
or privileged runtime. The `drex-agent` process composes the collector with the
bRPC Controller client after a complete inventory has been produced.

The current provider integration covers Linux CPU and NVIDIA GPU inventory.
NPU, FPGA, DPU, and ASIC remain valid control-plane kinds, but their real
providers will be implemented and hardware-validated only on suitable hosts.

## Provider contract

`agent/resource_provider.h` defines a replaceable `ResourceProvider` interface.
A provider returns one inventory contribution containing any node scalar
capacity, compute resources, and network channels it owns. A failed discovery
returns an error without a partial inventory.

`InventoryCollector` merges contributions into one `NodeDescriptor` and
enforces these boundaries:

- only one provider may own CPU core capacity;
- explicit CPU IDs must be unique and match that capacity;
- only one provider may own node memory capacity;
- compute-resource and network-channel IDs must be unique across providers;
- a required provider failure rejects the complete inventory;
- an optional provider failure preserves the remaining inventory and emits a
  warning.

The node Agent always registers the Linux CPU provider as required. NVIDIA GPU
discovery is optional for status-only nodes, omitted from the default CPU
execution composition, and required when the XSched CUDA UP backend is enabled.
This keeps CPU-only nodes usable while preventing an explicitly configured GPU
node from registering executable capacity after discovery fails.

Each Agent process generates a new opaque instance ID, registers its complete
inventory, and then advances a heartbeat generation. Inventory from multiple
device nodes is never merged inside an Agent; it is pooled only by the central
Controller under distinct stable node IDs.

## Linux CPU provider

`LinuxCpuProvider` reads:

- online logical CPUs from `/sys/devices/system/cpu/online`;
- vendor and model identity from `/proc/cpuinfo`;
- node memory capacity from `MemTotal` in `/proc/meminfo`;
- the machine architecture through `uname`.

It publishes node CPU and memory capacity plus one aggregate `cpu:host`
compute resource. It preserves the actual online CPU IDs, including a
non-contiguous Linux CPU set. In execution mode, the Agent intersects those IDs
with its delegated cgroup cpuset before registration. Node memory remains the
allocatable RAM pool, so the CPU compute resource does not advertise a second
independent memory capacity.

## NVIDIA GPU provider

`NvidiaGpuProvider` uses NVML when its header and library are available during
configuration. Each physical GPU is identified by its UUID rather than its
enumeration index and publishes:

- UUID and PCI bus identity;
- NVIDIA model name;
- total device memory;
- CUDA compute capability when available;
- streaming multiprocessor count when the CUDA Driver API can resolve the
  NVML PCI identity.

When NVML is not part of the build, or the driver is inaccessible at runtime,
the provider reports an explicit error. The collector can treat that error as
an optional-provider warning on CPU-only nodes. A zero compute-unit capacity is
preserved and labeled `unavailable` when NVML succeeds but the CUDA Driver API
cannot report the multiprocessor count.

## Profiles and hardware evidence

Both providers mark discovered resources with `hardware_backed=true` and a
provider label. Profile names and low/medium/high tiers come from provider
options; the implementation deliberately does not infer a performance tier
from a product model. Deployment configuration will own that policy.

Simulated controller catalogs remain useful for six-kind scheduling coverage,
but they are not provider or hardware evidence. The deterministic provider
tests use injected files or device sources. The NVIDIA hardware smoke test runs
real NVML discovery and reports a CTest skip when its prerequisites are not
available.

Provider discovery and task admission are separate. A status-only Agent can
publish complete discovered inventory with `accepts_tasks=false`. The current
opt-in CPU execution mode filters accelerator and network inventory before
registration because no production scheduling/enforcement backend is composed
for those resources yet.

## Validation

Run every available project check through the standard entrypoint:

```sh
./scripts/check.sh
```

To inspect the NVIDIA hardware test result directly after a standard build:

```sh
ctest --test-dir build/standard -R nvidia_gpu_provider_hardware_test -V
```
