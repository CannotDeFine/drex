#!/usr/bin/env python3
"""Measure a remote transform loop or compare whole ordered jobs on a private pool."""

import argparse
from array import array
from collections import Counter
import json
import math
from pathlib import Path
import random
import select
import subprocess
import sys
import time

from compute_demo import install_stop_handler
from compute_pool import local_pool
from compute_scenario import request
from compute_sdk import load_sdk
from search_benchmark import percentile
from share_demo import default_build


def encode(values):
    return (" ".join(map(str, values)) + "\n").encode()


def transform(client, device, args):
    rng = random.Random(73)
    matrix = [rng.randrange(-3, 4) for _ in range(args.inner * args.columns)]
    samples = []
    # Verify every reply against integer products calculated independently.
    for _ in range(16):
        values = [rng.randrange(-3, 4) for _ in range(args.inner)]
        expected = [sum(x * y for x, y in zip(values, matrix[j::args.columns]))
                    for j in range(args.columns)]
        samples.append((encode(values), expected))
    cmd = [*client, "apply", device, "1", str(args.inner), str(args.columns), "--weight=50"]
    times = []
    with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        try:
            process.stdin.write(encode(matrix))
            for i in range(args.warmup + args.batches):
                data, expected = samples[i % len(samples)]
                start = time.monotonic_ns()
                process.stdin.write(data)
                process.stdin.flush()
                if not select.select([process.stdout], [], [], 12)[0]:
                    raise RuntimeError("idle transform client")
                reply = process.stdout.readline()
                elapsed = (time.monotonic_ns() - start) / 1000
                if list(map(float, reply.split())) != expected:
                    raise RuntimeError(f"unexpected transform result at batch {i}")
                if i >= args.warmup:
                    times.append(elapsed)
            out, _ = process.communicate(timeout=10)
            if process.returncode or out:
                raise RuntimeError("transform did not close normally")
        finally:
            if process.poll() is None:
                process.kill()
    return dict(scope="loopback-cli", device=device, batches=args.batches, inner=args.inner,
                columns=args.columns, warmup=args.warmup, p50_us=percentile(times, 50),
                p95_us=percentile(times, 95), p99_us=percentile(times, 99))


def compare_pool(args):
    """Measure whole ordered jobs, including provisioning, verification and release."""
    sdk = load_sdk()
    width, rows, steps = args.compare_pool
    # An exact column permutation. Cycle inputs to catch misplaced
    # blocks, and compute the expected answer without a matrix library.
    weights = array("f", (float(i == (j + 1) % width) for i in range(width) for j in range(width)))
    inputs = [array("f", (j + z for j in range(width))) * rows for z in range(17)]
    expected = [(array("f", ((j + steps) % width + z for j in range(width))) * rows).tobytes()
                for z in range(17)]
    modes = [("cpu", ["cpu"], ()), ("gpu", ["gpu"], ()),
             ("pair", ["cpu", "gpu"], ()), ("grow", ["cpu"], "auto")]
    with local_pool(args.build, ["cpu", "gpu"], 2) as (client, address, _):
        for trial in range(args.repetitions):
            shift = trial % len(modes)
            for mode, devices, burst in modes[shift:] + modes[:shift]:
                counts = Counter()
                compute_ns = Counter()
                start = time.monotonic_ns()
                with sdk.LinearPool(devices, weights, rows=rows, inputs=width, outputs=width, steps=steps,
                                    controller=address, executable=client[0], renew_seconds=30,
                                    prefetch=args.prefetch) as pool:
                    stream = (inputs[k % len(inputs)] for k in range(args.batches))
                    results = pool.map(stream, burst=burst, scale_after=args.scale_after, cooperative=bool(burst))
                    for i, out in enumerate(results):
                        if not i:
                            first_ms = (time.monotonic_ns() - start) / 1e6
                        if out.tobytes() != expected[i % len(expected)]:
                            raise RuntimeError(f"incorrect {mode} product at batch {i}")
                        receipt = pool.last_batch
                        if receipt.compute_ns is None or receipt.device not in ("cpu", "gpu"):
                            raise RuntimeError("expected measured CPU or CUDA execution")
                        counts[receipt.device] += 1
                        compute_ns[receipt.device] += receipt.compute_ns
                elapsed_ms = (time.monotonic_ns() - start) / 1e6
                groups = request(client, "capacity")["groups"]
                if (sum(counts.values()) != args.batches or
                        any(g.get("reserved_slots") or g.get("pending_sessions") for g in groups)):
                    raise RuntimeError("incomplete job or leaked reservation")
                print(json.dumps(dict(scope="loopback-pool", mode=mode, trial=trial + 1, width=width,
                                      rows=rows, steps=steps, batches=args.batches, counts=counts, prefetch=args.prefetch,
                                      compute_ns=compute_ns, first_ms=first_ms, elapsed_ms=elapsed_ms,
                                      rows_per_second=args.batches * rows * 1e3 / elapsed_ms)), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=default_build())
    parser.add_argument("--cuda", action="store_true")
    parser.add_argument("--inner", type=int, default=256)
    parser.add_argument("--columns", type=int, default=32)
    parser.add_argument("--warmup", type=int, default=12)
    parser.add_argument("--batches", type=int, default=500)
    parser.add_argument("--compare-pool", type=int, nargs=3, metavar=("WIDTH", "ROWS", "STEPS"),
                        help="compare CPU, CUDA, both, and native growth on a fixed-size ordered job")
    parser.add_argument("--repetitions", type=int, default=3, help="runs per pool policy (1..20)")
    parser.add_argument("--prefetch", type=int, choices=range(2, 9), default=2,
                        help="ordered window in blocks per pool worker")
    parser.add_argument("--scale-after", type=float, default=0.5, help="seconds waiting before growth")
    args = parser.parse_args()
    if args.compare_pool:
        width, rows, steps = args.compare_pool
        if not (1 <= width <= 512 and 1 <= rows <= 512 and 1 <= steps <= 128 and 1 <= args.batches <= 2000
                and 1 <= args.repetitions <= 20 and math.isfinite(args.scale_after) and args.scale_after >= 0):
            parser.error("invalid pool workload, wait threshold or repetition count")
        compare_pool(args)
        return
    if not (1 <= args.inner <= 512 and 1 <= args.columns <= 512
            and 1 <= args.warmup <= 100 and 1 <= args.batches <= 2000):
        parser.error("invalid transform size or sample count")
    for device in (["cpu", "gpu"] if args.cuda else ["cpu"]):
        with local_pool(args.build, [device], 2) as (client, _, _):
            print(json.dumps(transform(client, device, args)), flush=True)


if __name__ == "__main__":
    try:
        install_stop_handler()
        main()
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        sys.exit(f"apply benchmark: {error}")
