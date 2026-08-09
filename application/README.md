# Hardware Experiments

This directory contains standalone workloads used to investigate accelerator
behavior and validate external scheduling mechanisms. These programs are not
part of the DReX Controller, Agent, or Client runtime.

## Contents

| Directory | Purpose |
| --- | --- |
| `cpu/` | CPU priority and contention workloads. |
| `gpu/` | Basic CUDA priority workloads. |
| `gpu_transparent_cuda/` | CUDA workload using XSched's transparent interception path. |
| `gpu_transparent_up/` | TensorRT workload for transparent utilization scheduling. |
| `gpu_dynamic_up/` | TensorRT workload for runtime utilization changes. |
| `gpu_token_up/` | TensorRT workload for token-based throttling experiments. |
| `dpu/` | DOCA DPA priority workloads. |
| `dpu_ts/` | DPA time-slice microbenchmark; see its [experiment guide](dpu_ts/README.md). |

## Environment

Each experiment owns its build and run scripts and may require a separate CUDA,
TensorRT, DOCA, or XSched installation. XSched is an external project and must
not be copied into or built as part of DReX. Set the path variables consumed by
the selected script, such as `XSCHED_ROOT` or `XSCHED_BUILD_DIR`, instead of
embedding machine-specific paths in repository files.

Models, engine files, build directories, result files, and logs are local
artifacts and must not be committed. Run an experiment directly on a compatible
device host; these directories are not production remote-execution examples.

Production task execution uses the DReX Controller, Agent, and Client. See the
[Agent API](../docs/agent-api.md) and
[scheduling backend design](../docs/scheduling-backends.md) for the supported
XSched integration boundary.
