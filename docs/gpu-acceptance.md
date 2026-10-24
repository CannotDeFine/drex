# GPU Acceptance

## Scope

This procedure records that one deployed DReX GPU Agent can execute a real CUDA
workload through the optional XSched CUDA UP adapter and apply a runtime
weighted-share update. It is an operator acceptance procedure, not a unit test
and not evidence of GPU hardware isolation or a fixed utilization ratio.

The Client and Controller may run on hosts other than the GPU Agent. The task
working directory and executable paths below name paths on the selected Agent.
The Controller must be reachable through the deployment's trusted network or
authenticated overlay.

## Prerequisites

GPU-only acceptance does not require CPU allocation or cgroup preparation.
The script defaults to zero host CPU cores and memory; for an explicit combined
test, supply both `--cpu-core-count` and `--memory-bytes` and configure CPU
cgroup delegation on the Agent. Host overhead of a GPU-only workload is not
reserved or limited by DReX.

Before running the procedure, ensure that:

- the GPU Agent has a functional NVIDIA driver and CUDA runtime;
- `cmake --preset standard` and `cmake --build --preset standard` completed on
  the host used for the commands below;
- the GPU Agent is execution-enabled with
  `--scheduling_backend=xsched-cuda-up`, a node-local XSched UP service, and a
  valid XSched shim directory as described in
  [Scheduling Backends](scheduling-backends.md);
- `drex-client nodes --output=json` shows an accepting healthy GPU resource
  with `drex.control.backend=xsched-cuda-up` and
  `drex.control.share=weighted`;
- a permitted absolute workload executable exists on the GPU Agent, accepts a
  duration in seconds as its first argument, issues CUDA work through the
  XSched CUDA shim, and remains alive for that duration;
- the workload duration is shorter than its requested DReX lease.

First verify actual GPU discovery on the GPU Agent. This command fails rather
than accepting a skipped test:

```sh
./scripts/run_hardware_tests.sh --build-dir build/standard
```

## Run the execution and share-update check

Run the following from any host that has the built `drex-client`, Python 3, and
network access to the Controller. Choose a GPU profile that uniquely selects a
compatible Agent when more than one GPU Agent is accepting tasks:

Set `DREX_DEVICE_WORKING_DIRECTORY` and `DREX_DEVICE_EXECUTABLE` to the absolute
paths prepared on that GPU Agent. Do not derive them from the Client host's
current directory or assume a particular device deployment prefix.

```sh
./scripts/accept_gpu.sh \
  --controller-address=controller.example.internal:8070 \
  --working-directory="${DREX_DEVICE_WORKING_DIRECTORY:?Set the GPU Agent working directory}" \
  --executable="${DREX_DEVICE_EXECUTABLE:?Set the GPU Agent workload executable}" \
  --gpu-profile=nvidia-gpu \
  --gpu-share=40 \
  --updated-gpu-share=70 \
  --hold-seconds=30 \
  --lease-duration-ms=120000
```

The initial and updated shares must differ so the procedure verifies an actual
runtime change.

The script performs four checks in order:

1. It verifies that the Controller advertises a healthy, accepting GPU with
   the expected XSched UP capability labels.
2. It submits one GPU task with a logical share of 40 and waits until the task
   is running.
3. It requests a share update to 70 and polls until the Agent reports that the
   revision is applied.
4. It waits for a successful task exit. On failure or interruption it requests
   task cancellation before removing its temporary files.

Save the command, DReX revision, Agent configuration summary, and successful
output with the deployment record. If the script reports an unavailable GPU,
rejected update, or terminal task failure, investigate the Agent's XSched
readiness and workload logs before claiming GPU execution support.

## Interpretation

XSched UP weights runnable command queues relative to one another and is
work-conserving. A passing result proves that DReX delivered and the Agent
applied a runtime weight to the workload's observed queues. It does not prove
a particular throughput ratio, hard compute cap, GPU memory partition, device
isolation, or behavior for workloads that escape the trusted process group.

For a separate, reproducible 25:75 throughput-ratio measurement with a 5%
acceptance threshold, run [Experiment 01](../experiments/01-gpu-utilization/README.md).
That experiment owns its workload, private local runtime, configuration, and
raw results independently of this lifecycle/share-update procedure.

To measure throughput changes while the same tasks remain running, use
[Experiment 03](../experiments/03-gpu-runtime-share/README.md), available through
`./experiments/run.sh gpu-switch run`. It exchanges 25:75 weights to 75:25
through DReX, confirms applied revisions, and checks each steady phase against
its own expected throughput ratio with 5% tolerance. It does not restart tasks
or include transition windows in the phase averages. Availability of this
experiment is not evidence of a passing hardware measurement.
