#!/usr/bin/env python3
"""Compare competing service time with interactive throughput on private loopback."""

import argparse
from array import array
from concurrent.futures import FIRST_EXCEPTION, ThreadPoolExecutor, wait
from contextlib import ExitStack
import json
from pathlib import Path
import threading
import time

from compute_demo import install_stop_handler
from compute_scenario import request
from compute_sdk import load_sdk
from share_demo import default_build


def progress(job, node, weight):
    record = job.status()
    allocation = record.get("allocation", {})
    if (record["state"] != "TASK_STATE_RUNNING" or allocation.get("node_id") != node
            or allocation["compute_resources"][0]["utilization_percent"] != weight):
        raise RuntimeError("unexpected placement or weight during measurement")
    totals = record["compute_progress"]
    if not all(k in totals for k in ("macs", "contended_ns")):
        raise RuntimeError("measurement requires current Agent and Controller counters")
    return {key: int(totals[key]) for key in
            ("completed_batches", "compute_ns", "contended_ns", "input_bytes", "slices", "macs")}


def ratio(left, right):
    return round(left / right, 4) if right else None


def phase(executor, jobs, inputs, seconds, depths, rows, node, shares):
    before = [progress(job, node, w) for job, w in zip(jobs, shares)]
    barrier = threading.Barrier(2, timeout=10)
    stop = threading.Event()

    def run(job, sample):
        data, expected = sample
        barrier.wait()
        start = time.monotonic_ns()
        batches = service = elapsed = 0
        while not stop.is_set() and (batches == 0 or elapsed < seconds * 1e9):
            output = job(data)
            if memoryview(output).cast("B") != expected:
                raise RuntimeError(f"incorrect rotation at batch {batches}")
            batches += 1
            service += job.compute_ns
            elapsed = time.monotonic_ns() - start
        return batches, service, elapsed

    try:
        pending = [executor.submit(run, job, sample) for job, sample in zip(jobs, inputs)]
        done, _ = wait(pending, return_when=FIRST_EXCEPTION)
        observations = [future.result() for future in pending if future in done]
    finally:
        # Stop both producers on a signal or a failure in either stream.
        # Let a call already in flight finish before closing its CLI.
        stop.set()
        barrier.abort()
    streams = []
    for job, initial, steps, w, (count, service, elapsed) in zip(jobs, before, depths, shares, observations):
        delta = {k: v - initial[k] for k, v in progress(job, node, w).items()}
        quantum = 32
        if job.device == "gpu":
            quantum = rows if steps >= 16 else 32 * max(1, rows * steps // 512)
        slices = (rows + quantum - 1) // quantum
        if (count != delta["completed_batches"] or service != delta["compute_ns"]
                or delta["input_bytes"] != count * 4 * 512 * rows
                or delta["macs"] != count * rows * 512 * 512 * steps
                or delta["slices"] != count * slices * steps
                or not 0 <= delta["contended_ns"] <= service):
            raise RuntimeError(f"Controller totals disagree with client: {delta}")
        streams.append(dict(**delta, task_id=job.task_id, steps=steps, elapsed_ns=elapsed,
                            batches_s=count * 1e9 / elapsed, gmac_s=delta["macs"] / elapsed))

    a, b = streams
    contested = a["contended_ns"] + b["contended_ns"]
    total = a["compute_ns"] + b["compute_ns"]
    return dict(timer=jobs[0].timer, streams=streams,
                competing_fraction=contested / total if total else None,
                competing_ratio=ratio(a["contended_ns"], b["contended_ns"]),
                total_compute_ratio=ratio(a["compute_ns"], b["compute_ns"]),
                throughput_ratio=ratio(a["batches_s"], b["batches_s"]),
                mac_rate_ratio=ratio(a["gmac_s"], b["gmac_s"]))


def sample(value, steps, rows):
    row = array("f", (i * value for i in range(512)))
    rotated = row[-steps:] + row[:-steps]
    return row * rows, (rotated * rows).tobytes()


def run_pair(linear, client, address, device, seconds, steps, uneven, *, rows=512, node=None, provider=False):
    node = node or "local-" + device
    depth = steps or (128 if device == "gpu" else 12)
    depths = depth, depth // 2 if uneven else depth
    weights = array("f", [0]) * (512 * 512)
    for row in range(512):
        weights[row * 512 + (row + 1) % 512] = 1
    inputs = [sample(value, steps, rows) for value, steps in zip((1, 2), depths)]
    with ExitStack() as stack:
        options = dict(inputs=512, outputs=512, rows=rows, node=node, try_now=True,
                       controller=address, executable=client[0], renew_seconds=30)
        jobs = [stack.enter_context(linear(device, weights, weight=w, idle_only=w == 50, steps=depth, **options))
                for w, depth in zip((50, 25), depths)]
        timers = {"cuda-event"} if device == "gpu" else {"host"}
        if provider:
            timers.add("device-event")
        for job, (data, expected) in zip(jobs, inputs):
            if job(data).tobytes() != expected or job.timer not in timers or job.timer != jobs[0].timer:
                raise RuntimeError(f"warm-up failed on {device}")
        with ThreadPoolExecutor(max_workers=2) as executor:
            for weight in (50, 75):
                if weight != 50:
                    jobs[0].set_weight(weight)
                shares = [weight, 25]
                result = phase(executor, jobs, inputs, seconds, depths, rows, node, shares)
                yield dict(node_id=node, device=device, rows=rows, steps=depths[0], weights=shares, **result)
    for job in jobs:
        status = job.status()
        if status["state"] != "TASK_STATE_SUCCEEDED" or "allocation" in status:
            raise RuntimeError(f"{device}: unreleased session {job.task_id}")


def add_options(parser):
    parser.add_argument("--seconds", type=float, help="minimum seconds per fairness phase (default: 3)")
    parser.add_argument("--steps", type=int, help="products per fairness batch (default: CPU 12, GPU 128)")
    parser.add_argument("--uneven", action="store_true", help="give A twice the products per batch in --fairness")


def validate_options(parser, args):
    if not args.fairness and (args.uneven or args.seconds is not None or args.steps is not None):
        parser.error("--uneven, --seconds and --steps require --fairness")
    if args.steps is not None and not 1 <= args.steps <= 128:
        parser.error("--steps must be in [1, 128]")
    if args.uneven and args.steps is not None and args.steps % 2:
        parser.error("--uneven needs an even number of steps")
    if args.seconds is not None and not 0.1 <= args.seconds <= 300:
        parser.error("--seconds must be in [0.1, 300]")


def table_header(devices):
    print("A/B: shared = competing time, total = all compute, B/s = batches/s")
    print("both% = fraction of service with both ready  |  n/a = no denominator")
    if any(d in ("fpga", "sim-fpga") for d in devices):
        print("FPGA: compare weight with total. Shared counts catch-up but excludes solo turns.")
    if any(d.startswith("sim-") for d in devices):
        print("sim-* = CPU reference, not accelerator hardware")
    print("device   timer       steps weight both% shared  total    B/s  MAC/s  batches", flush=True)


def table_row(row):
    device = row["device"]
    a, b = row["streams"]
    weights = ":".join(map(str, row["weights"]))
    ratios = ["n/a" if row[k] is None else f"{row[k]:.3f}"
              for k in ("competing_ratio", "total_compute_ratio", "throughput_ratio", "mac_rate_ratio")]
    label = f"{a['steps']}:{b['steps']}"
    fraction = row["competing_fraction"]
    both = "n/a" if fraction is None else f"{fraction:.1%}"
    print(f"{device:<8} {row['timer']:<10} {label:>7} {weights:>6} {both:>5}"
          + "".join(f"{value:>7}" for value in ratios)
          + f"  {a['completed_batches']}:{b['completed_batches']}", flush=True)


def measure(client, address, devices, seconds, uneven, output, *, steps=None, rows=512):
    linear = load_sdk().Linear
    reports = []
    if output == "table":
        table_header(devices)
    for device in devices:
        for row in run_pair(linear, client, address, device, seconds, steps, uneven, rows=rows):
            if output == "json":
                reports.append(row)
            elif output == "jsonl":
                print(json.dumps(row), flush=True)
            else:
                table_row(row)
    if any(g.get("reserved_slots") or g.get("pending_sessions") for g in request(client, "capacity")["groups"]):
        raise RuntimeError("remaining sessions after fairness checks")
    if output == "json":
        print(json.dumps(reports))
    elif output == "table":
        print("Verified all batches and counters  |  all sessions released")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=default_build())
    parser.add_argument("--cuda", action="store_true", help="also test a real CUDA Agent")
    parser.add_argument("--uneven", action="store_true", help="run half as many products per batch on B")
    parser.add_argument("--seconds", type=float, default=4, help="minimum duration per weight setting")
    parser.add_argument("--steps", type=int, help="resident products per batch (default: CPU 12, GPU 128)")
    parser.add_argument("--rows", type=int, default=512, help="equal input rows per client, 1..512")
    parser.add_argument("--json", action="store_true", help="one record per pair and weight setting")
    args = parser.parse_args()
    if not 1 <= args.rows <= 512:
        parser.error("expected 1..512 rows")
    if not 0.1 <= args.seconds <= 300 or args.steps is not None and not 1 <= args.steps <= 128:
        parser.error("seconds must be in [0.1, 300], steps in [1, 128]")
    if args.uneven and args.steps is not None and args.steps % 2:
        parser.error("--uneven needs an even number of steps")
    install_stop_handler()
    from compute_pool import local_pool

    devices = ("cpu", "gpu") if args.cuda else ("cpu",)
    with local_pool(args.build, devices, 2) as (client, address, _):
        measure(client, address, devices, args.seconds, args.uneven, "jsonl" if args.json else "table",
                steps=args.steps, rows=args.rows)


if __name__ == "__main__":
    main()
