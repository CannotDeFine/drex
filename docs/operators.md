# Operators and new device types

DReX manages work it does not understand. This page describes the boundary
that makes that possible and how to extend a pool across it.

## The idea

An operating system supports hardware it has never seen because the kernel
owns scheduling and protection while a driver owns the device. DReX draws the
same line for a pool of computers:

| Layer | Owns | Knows nothing about |
| --- | --- | --- |
| Application | Input, output and the name of an operation | Devices, nodes, drivers |
| Framework (Controller, Agent, client) | Admission, leases, fair shares, cancellation, accounting, placement | What any operation computes |
| Operator library | The computation | Other sessions, the network, scheduling |
| Device | A few primitives, or a vendor SDK behind a library | DReX |

Three rules keep the line in place:

1. **Ask for a capability, not a device.** An operator is a name, a version
   and a contract on bytes. A request names the operator. Any device that
   offers it qualifies.
2. **Write once, specialize later.** An operator built from the device
   primitives runs on every matrix device. A library can replace it on one
   kind of device with a faster version of the same contract. Applications
   see no difference.
3. **Prove it before offering it.** Every operator carries one known answer.
   The Agent checks it byte for byte on its own device, and measures it,
   before the pool can see it. A failed check stops the Agent.

Adding a device type or an operation therefore changes no Controller code, no
protocol message and no client code. `operator_framework_test` enforces this:
it compiles [one C file](../examples/operators/xor_parity.c) after the build
has finished, and adds its device type to a running pool.

## Use operators

```bash
drex pool --operators --cuda --u55c-sim
# In a second terminal, after the printed export command:
drex operators
python3 examples/operators/find_hotspots.py
python3 examples/operators/find_hotspots.py --device=gpu
```

`drex operators` lists what the pool can do and where. CODE is `native` for a
version specific to that device and `portable` for one built from primitives.
CHECK MS is the time of the built-in sample, one 640 by 512 frame here.

```text
drex call DEVICE|auto NAME[@VERSION] [--config=FILE] [--frame=BYTES] < input > output
```

The configuration is sent once and stays on the device for the session. By
default all of stdin is one input. `--frame=N` runs every N bytes as one call
on the same session, in order, such as the frames of a camera. The version
defaults to 1 and always matches exactly. Session flags such as `--weight`,
`--priority`, `--node`, `--min_tier`, `--try_now`, `--renew_seconds` and
`--timings` work as for [other compute sessions](compute.md).

`auto` reads one pool snapshot and tries the devices that offer the operator,
fastest checked sample first, then the least reserved. It never selects a
simulation. Named targets never change kind. In C++ set `Target::needs`, then
call `Device::OpenOperator` once and `Device::RunOperator` per input.

### thermal.hotspot

The bundled `drex-operators.so` finds the hottest 16 by 16 blocks of a thermal
image, for example an overheated joint on a power line. The contract is at the
top of [thermal.cc](../compute/operators/thermal.cc). The portable version
computes block sums as two matrix products, so the existing cuBLAS backend and
the unmodified U55C kernel run it without new device code. Block sums are
exact in FP32, which is why all devices return the same bytes. CPU Agents use
plain loops instead. These are faster for this small computation, and `auto`
picks them where the measurement says so.

## Add an operator

Implement [operator_v1.h](../compute/operator_v1.h), a C interface that is
also installed as `drex/compute/operator_v1.h`. Describe each operator with
its limits, its sample and three functions:

- `create` validates the configuration and prepares whatever later calls
  reuse, such as a model. It receives the device primitives, if there are any.
- `step` does a bounded amount of work and returns `DREX_OPERATOR_MORE` or
  `DREX_OPERATOR_DONE`. The framework runs other sessions, applies weights
  and honors cancellation **between** steps. Keep a step to a few milliseconds.
- `destroy` releases the state. Device buffers it forgot are reclaimed.

Choose a sample of typical size. Its measured time is how `auto` ranks the
devices that offer the operator, and a tiny one favors the wrong device.

Start the Agent with one or more libraries:

```bash
drex-compute-agent --device=gpu --node_id=gpu-1 --operators=/opt/drex/lib/mine.so
```

Names use `a-z`, `0-9`, `.` and `-`. Increase the version whenever the meaning
of the configuration, input or output changes, not for a faster version.

## Add a device type

The same library can drive a device DReX has no name for:

```bash
drex-compute-agent --device=custom:storage-card --node_id=card-1 \
  --operators=/opt/drex/lib/storage-card.so
```

Without a compute provider, `open` is first called with no `uid` and must
report vendor, model, a stable UID and usable memory. Such a device offers
operators only. It does not have to pretend to multiply matrices: a storage or
network card can offer parity or compression. `fpga`, `npu`, `dpu` and `asic`
work the same way, or combine `--provider` for
[matrix primitives](compute-provider.md) with `--operators`.

Use `sim-custom:NAME`, and `hardware_backed = 0`, for software that stands in
for a device. Native requests never reach it, and it only accepts a loopback
pool.

## Limits

- Libraries are trusted code with the Agent's privileges. Only the operator of
  the Agent chooses them. Clients can name an operator, never a file.
- Configuration, input and output are at most 8 MiB each on a
  [direct data path](compute.md#send-data-directly-to-an-agent), and 1 MiB
  each through the Controller. Device memory from primitives is at most 4 MiB
  per session, so larger models need a library with its own device memory.
- A session runs one operator, one call at a time. A step cannot be
  interrupted, and an Agent offers at most 16 operators.
- Service time of an operator is host time for its steps, including transfers.
  It is charged against the session's weight like matrix work.
- The startup sample orders devices for `auto`. It does not predict the time
  of other input sizes or the cost of the network.
- A simulated device proves the path through the framework. It is not evidence
  for the hardware it names, and does not count toward the
  [hardware acceptance](compute-acceptance.md#what-remains-for-hardware-acceptance).
