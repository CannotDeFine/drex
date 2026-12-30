# Multi-node weighted sharing demo

After a standard build run one of these from the repository root:

```bash
build/standard/client/drex demo
build/standard/client/drex demo --cuda
build/standard/client/drex demo --cuda --seconds 5 --plain
build/standard/client/drex demo --cuda --uneven
build/standard/client/drex demo --seconds 5 --plain
```

The demo needs Python 3 and the complete build or installation. It starts a
private loopback Controller and three separate benchmark Agent processes.
It never uses an existing pool, starts an external XSched service, uploads
a workspace or requires credentials. The default mode models V100, A100 and
DPU roles using CPU work. With `--cuda`, the primary GPU role runs cuBLAS on
the first visible GPU, named in the output. CUDA failure is fatal. The
second GPU and DPU roles remain simulations.

In a color terminal of at least 72 columns and 21 rows, the demo refreshes
a single dashboard every 250 ms. The top row counts the confirmed tasks;
the first phase has four and the shared phases have five. Each bar shows a
task's measured fraction of that device's **active service time**, not its
reserved weight or utilization of the whole machine. The last event shows
the revision acknowledged by the Agent. The time column accumulates from
the start of each phase. On exit the previous screen is restored and both
sharing results remain in the terminal. Ctrl+C stops the private pool.

Use `--plain` for logs. Redirected output, `NO_COLOR`, `TERM=dumb` and
smaller initial windows also use the plain view. If a running dashboard
is resized below the minimum, it resumes when there is space again.

1. Reserve weights 50 and 100 on distinct GPU nodes. Start foreground and
   background DPU tasks with weights 2 and 1.
2. Change the first GPU task to weight 2. Start a second task with weight 1
   on the same node. By default both tasks issue the same FP32 matrix
   product once per batch on the same backend and inputs. GPU 01 uses
   384 by 384 with CUDA to reduce the relative impact of launch jitter;
   simulated GPU roles use 96 by 96 to keep host batches short.
3. Change the foreground weight to 3 with `drex share gpu-fg 3`, without
   restarting the jobs. The independent DPU pair stays at 2:1.

The client verifies placement, the native backend label and the applied
revision before sampling each phase. Each Agent uses the DReX
[weighted dispatcher](../agent/scheduling/weighted_dispatcher.h). It chooses
the ready queue with the least accumulated service divided by weight,
charging each completed batch at its current weight. Changes take effect at
batch boundaries; there is no kernel preemption, GPU cap or isolation.

This demo keeps work continuously available. For interactive requests
from two real CLI clients, see the [compute guide](compute.md#reuse-a-resident-matrix-and-share-a-device).
That comparison separates service during competition from service when
one client is waiting for its next input.

Read the two measurements separately:

- The bars and `time` ratio use deltas of measured service nanoseconds.
  With `--cuda` the Agent warms up before registration and records CUDA
  events around each SGEMM on the cuBLAS handle's own stream. The elapsed
  event interval is both the scheduler charge and the reported GPU time.
  It excludes host waiting for the stop event, uploads and result checks.
  It can include stream stalls or contention; it is not SM utilization.
  CPU simulations still use the monotonic host clock.
- `FG` and `BG` show independently counted completed batches per second.
  A batch is normally one FP32 matrix product or a simulated DPU copy
  using 256 KiB buffers. Compare the two queues on GPU 01, not their
  rates against a simulated node. With `--uneven`, the foreground GPU
  batch performs two matrix products. For similar per-product costs,
  a 2:1 service ratio then yields roughly **1:1** batch throughput, and
  a 3:1 ratio yields roughly **1.5:1**.
- The GPU summary compares `time` and `rate` (foreground / background
  throughput) against the target. Signed errors are measured ratio divided
  by target minus one. Throughput is measured independently from completion
  counters in a common sampling window, not inferred from weights. `mean`
  is each task's measured service time per completed batch. Throughput
  error is shown only for equal work. PASS checks the service ratios and
  cleanup, not a guarantee that individual GEMMs have identical costs.

This exercises the real DReX control plane and native dispatch for the
fixed benchmark. It does not intercept arbitrary applications. Real
[remote compute sessions](compute.md#reuse-a-resident-matrix-and-share-a-device)
opt into sharing separately on the compute Agent.

Each phase lasts three seconds by default. Set `--seconds` to 1 through 20
or use `--plain` for one summary per phase. The script cancels the continuous
benchmarks and verifies that all allocations have been returned. For actual
GPU adapter deployment see [GPU acceptance](gpu-acceptance.md).
