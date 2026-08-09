# DPU Time-Slice Test

This task is a DPA microbenchmark for validating the XSched `UP` policy's
time-slice behavior.

It launches many short DPA kernels and counts how many kernels complete inside
the same fixed measurement window. The test uses
`doca_dpa_kernel_launch_update_add()` with a shared completion event so that the
result is directly tied to the scheduler launch budget.

The experiment requires a compatible DOCA installation and an independently
built XSched tree. Set `XSCHED_BUILD_DIR` to that tree's absolute build path.

## Build

```bash
cd application/dpu_ts
export XSCHED_BUILD_DIR=/absolute/path/to/xsched/build
make build
```

## Local Run

Start XSched's node server with the `UP` policy according to the XSched version
deployed on the device host.

Then run both roles:

```bash
cd application/dpu_ts
export XSCHED_BUILD_DIR=/absolute/path/to/xsched/build
make run-base
```

Or run them separately:

```bash
bash ./run.sh fg
bash ./run.sh bg
```

## Important Env Vars

- `XSCHED_BUILD_DIR`: absolute path to the external XSched build tree.
- `XSCHED_AUTO_XQUEUE_UTILIZATION`: `fg` defaults to `2`; `bg` defaults to `1`.
- `XSCHED_AUTO_XQUEUE_TIMESLICE`: defaults to `100000`.
- `DPA_TS_WARMUP_MS`: defaults to `300` for `*-token`; otherwise `1000`.
- `DPA_TS_RUNTIME_MS`: defaults to `3000` for `*-token`; otherwise `8000`.
- `DPA_TS_KERNEL_ITERS`: defaults to `2000`.
- `DPA_TS_MAX_INFLIGHT`: defaults to `1` for `*-token`; otherwise `2`.
- `DPA_TS_SKIP_BUILD`: set to `1` only when the binary is already built.

## Output

Each role prints one terminal summary line:

```text
RESULT role=fg completed=... submitted=... runtime_s=... throughput=... kernels/s iters=... inflight=...
```

The same line is also written to:

- `results/fg.result.txt`
- `results/bg.result.txt`
