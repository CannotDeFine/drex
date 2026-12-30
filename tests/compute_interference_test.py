"""Measure small transforms sharing one Agent with retrieval or a long chain."""

import argparse
from array import array
from concurrent.futures import ProcessPoolExecutor
import json
import multiprocessing
from pathlib import Path
import random
import sys
import time

root = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(root / "python"), str(root / "scripts")]
from compute_burst_test import check_pool
from compute_demo import install_stop_handler
from compute_pool import local_pool
from drex import Linear, VectorIndex


def summary(times):
    times.sort()
    return dict(samples=len(times), p50_us=times[(len(times) - 1) // 2] / 1000,
                p95_us=times[(len(times) - 1) * 95 // 100] / 1000,
                p99_us=times[(len(times) - 1) * 99 // 100] / 1000)


def measure(channel, invoke, valid, warmup):
    samples = []
    started = time.monotonic()
    while not channel.poll():
        if time.monotonic() - started > 30:
            raise RuntimeError("missing foreground completion")
        before = time.perf_counter_ns()
        output = invoke()
        samples.append(time.perf_counter_ns() - before)
        if not valid(output):
            raise RuntimeError("incorrect background reply")
        if len(samples) == warmup:
            channel.send("ready")
    if channel.recv() != "stop" or len(samples) <= warmup:
        raise RuntimeError("missing concurrent samples")
    return samples[warmup:]


def search(channel, device, options):
    rng = random.Random(9517)
    rows = 15872
    bank = array("f", (rng.randint(-100, 100) for _ in range(rows * 16)))
    expected = [rng.randrange(rows) for _ in range(32)]
    queries = [bank[16 * i:16 * (i + 1)] for i in expected]
    with channel, VectorIndex(device, bank, dimensions=16, k=64, query_batch=32, **options) as index:
        def correct(groups):
            return ([hits[0]["index"] for hits in groups] == expected and
                    all(len(hits) == 64 for hits in groups))

        times = measure(channel, lambda: list(index.search_many(queries)), correct, warmup=4)
        return summary(times)


def chain(channel, device, options, steps):
    width = 512
    weights = array("f", [0]) * width ** 2
    for i in range(width):
        weights[width * i + (i + 1) % width] = 1
    row = array("f", range(width))
    values = row * width
    expected = ((row[-steps:] + row[:-steps]) * width).tobytes()
    with channel, Linear(device, weights, inputs=width, outputs=width,
                         rows=width, steps=steps, **options) as model:
        times = measure(channel, lambda: model(values), lambda out: out.tobytes() == expected, warmup=1)
        metrics = model.status()["compute_progress"]
        count = len(times) + 1
        slices, remainder = divmod(int(metrics["slices"]), count)
        if (int(metrics["completed_batches"]) != count or int(metrics["macs"]) != count * steps * width ** 3
                or remainder or slices < steps or slices > 16 * steps):
            raise RuntimeError("incorrect background work")
        return dict(**summary(times), steps=steps, slices=slices)


def run(build, device, seconds, steps):
    # Separate interpreters keep background JSON decoding out of the probe's GIL.
    ctx = multiprocessing.get_context("spawn")
    with local_pool(build, [device], 2) as (client, address, _):
        options = dict(executable=client[0], controller=address, prepare=True, weight=50, renew_seconds=30)
        parent, child = ctx.Pipe()
        with parent, child, ProcessPoolExecutor(1, mp_context=ctx) as pool:
            with Linear(device, [2], inputs=1, outputs=1, **options) as model:
                worker = (pool.submit(chain, child, device, options, steps) if steps
                          else pool.submit(search, child, device, options))
                samples = []
                try:
                    if not parent.poll(12) or parent.recv() != "ready":
                        if worker.done():
                            worker.result()
                        raise RuntimeError("background did not become ready")
                    check_pool(client, [device], 2, 2)
                    deadline = time.monotonic() + seconds
                    while time.monotonic() < deadline:
                        before = time.perf_counter_ns()
                        product = model([3])
                        samples.append(time.perf_counter_ns() - before)
                        if product[0] != 6:
                            raise RuntimeError("incorrect foreground product")
                        if worker.done():
                            worker.result()
                            raise RuntimeError("background stopped early")
                finally:
                    parent.send("stop")
                background = worker.result(timeout=12)
        check_pool(client, [device], 2, 0)
        print(json.dumps(dict(device=device, scope="loopback", foreground=summary(samples),
                              background=background)), flush=True)


if __name__ == "__main__":
    install_stop_handler()
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("device", choices=("cpu", "gpu"))
    parser.add_argument("--seconds", type=float, default=0.5)
    parser.add_argument("--steps", type=int, help="use a 512x512 dense chain instead of retrieval")
    args = parser.parse_args()
    if not 0.25 <= args.seconds <= 15:
        parser.error("--seconds must be in 0.25..15")
    if args.steps is not None and not 1 <= args.steps <= 128:
        parser.error("--steps must be in 1..128")
    run(args.build, args.device, args.seconds, args.steps)
