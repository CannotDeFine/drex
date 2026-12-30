#!/usr/bin/env python3
"""Measure verified resident cosine queries on a private loopback pool."""

import argparse
from array import array
from contextlib import ExitStack
import json
import math
from pathlib import Path
import random
import subprocess
import sys
from time import perf_counter_ns

from compute_demo import endpoint_pair, install_stop_handler, service
from compute_pool import local_pool

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "python"))
from drex import ShardedVectorIndex, max_index_rows


def percentile(values, pct):
    ordered = sorted(values)
    return ordered[math.ceil(len(ordered) * pct / 100) - 1]


def samples(args):
    # Query exact rows from a seeded random corpus. The test suite also
    # verifies all ranks against a separate double precision cosine oracle.
    rng = random.Random(args.seed)
    bank = [array("f", (rng.randint(-7, 7) for _ in range(args.dim))) for _ in range(args.rows)]
    expected = [rng.randrange(args.rows) for _ in range(args.warmup + args.queries)]
    return bank, expected


def dataset(args):
    rows, expected = samples(args)
    bank = [" ".join(str(int(value)) for value in row) for row in rows]
    return "\n".join(bank + [bank[i] for i in expected]) + "\n", expected


def measure(args, device, data, expected):
    address, agent_address = endpoint_pair()
    target = f"--controller_address={address}"
    controller = [args.build / "controller/drex-controller", f"--listen_address={address}"]
    agent = [args.build / "compute/drex-compute-agent", target, f"--device={device}",
             f"--listen_address={agent_address}", f"--max_sessions={args.sessions}"]
    client = [args.build / "client/drex", target, "search", device, str(args.rows), str(args.dim),
              str(args.top), "--timings", f"--weight={100 if args.sessions == 1 else 50}"]
    if args.batch > 1:
        client.append(f"--query_batch={args.batch}")
    with ExitStack() as stack:
        stack.enter_context(service(controller, b"server.started"))
        stack.enter_context(service(agent, b"compute.ready"))
        reply = subprocess.run(client, input=data, capture_output=True, text=True, timeout=70)
        if reply.returncode:
            raise RuntimeError(f"{device} failed ({reply.returncode}): {reply.stderr[-500:]}")
    groups = [json.loads(line) for line in reply.stdout.splitlines()]
    if args.batch == 1:
        groups = [[hits] for hits in groups]
    if len(groups) * args.batch != len(expected) or any(len(g) != args.batch for g in groups):
        raise RuntimeError(f"{device}: incorrect number of replies or batch size")
    for idx, results in zip(expected, (hits for group in groups for hits in group)):
        if (len(results) != args.top or idx != results[0]["index"]
                or abs(results[0]["score"] - 1) > 1e-4):
            raise RuntimeError(f"{device}: incorrect result for candidate {idx}")
    samples = [dict(token.split("=", 1) for token in line.split())
               for line in reply.stderr.splitlines() if line.startswith("query=")]
    timer = "cuda-event" if device == "gpu" else "host"
    if len(samples) != len(groups) or any(row["timer"] != timer for row in samples):
        raise RuntimeError(f"{device}: missing query timing")
    steady = samples[args.warmup // args.batch:]
    duration = [int(row["query_us"]) for row in steady]
    compute = [int(row["compute_ns"]) / 1000 for row in steady]
    record = {
        "device": device, "scope": "loopback", "timer": timer,
        "samples": len(steady), "warmup": args.warmup, "session_limit": args.sessions,
        "rows": args.rows, "dimensions": args.dim, "top_k": args.top,
        "bank_bytes": args.rows * args.dim * 4, "query_bytes": args.dim * 4,
        "batch_size": args.batch, "compute_p50_us": percentile(compute, 50),
        "timed_queries_per_s": args.queries * 1e6 / max(1, sum(duration)),
    }
    prefix = "query" if args.batch == 1 else "batch"
    for pct in (50, 95, 99):
        record[f"{prefix}_p{pct}_us"] = percentile(duration, pct)
    return record


def split_ratio(value):
    try:
        cpu, gpu = map(int, value.split(":"))
    except ValueError as exc:
        raise argparse.ArgumentTypeError("expected CPU:GPU, e.g. 1:3") from exc
    if not 1 <= cpu <= 10000 or not 1 <= gpu <= 10000:
        raise argparse.ArgumentTypeError("expected weights in 1..10000")
    return cpu, gpu


def compare_splits(args):
    rows, expected = samples(args)
    bank = array("f", (x for row in rows for x in row))
    devices = ["cpu", "gpu"]
    with local_pool(args.build, devices, args.sessions) as (client, address, _):
        for weights in args.split:
            duration = []
            compute = {name: [] for name in devices}
            with ShardedVectorIndex(devices, bank, dimensions=args.dim, k=args.top,
                                    query_batch=args.batch, shard_weights=weights, prepare=True,
                                    weight=100 if args.sessions == 1 else 50,
                                    controller=address, executable=client[0]) as index:
                for start in range(0, len(expected), args.batch):
                    wanted = expected[start:start + args.batch]
                    batch = [rows[i] for i in wanted]
                    before = perf_counter_ns()
                    groups = list(index.search_many(batch))
                    elapsed = perf_counter_ns() - before
                    if len(groups) != args.batch or any(
                            len(hits) != args.top or hits[0]["index"] != row or
                            not math.isclose(hits[0]["score"], 1, abs_tol=1e-4)
                            for row, hits in zip(wanted, groups)):
                        raise RuntimeError(f"{weights}: incorrect merged matches")
                    if start >= args.warmup:
                        duration.append(elapsed / 1000)
                        for shard, timer in zip(index.shards, ("host", "cuda-event")):
                            if shard.timer != timer or not shard.compute_ns:
                                raise RuntimeError(f"{shard.device}: missing {timer} measurements")
                            compute[shard.device].append(shard.compute_ns / 1000)
            print(json.dumps({
                "scope": "loopback-python-merged", "samples": len(duration), "warmup": args.warmup,
                "rows": args.rows, "dimensions": args.dim, "top_k": args.top, "batch_size": args.batch,
                "shard_weights": dict(zip(devices, weights)), "shard_rows": dict(zip(devices, index.shard_rows)),
                "compute_p50_us": {dev: percentile(times, 50) for dev, times in compute.items()},
                "batch_p50_us": percentile(duration, 50), "batch_p95_us": percentile(duration, 95),
                "timed_queries_per_s": args.queries * 1e6 / sum(duration),
            }), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=Path(__file__).resolve().parents[1] / "build/standard")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--cuda", action="store_true", help="measure CPU and CUDA on identical input")
    mode.add_argument("--split", type=split_ratio, nargs="+", metavar="CPU:GPU",
                      help="measure merged Python searches instead, e.g. --split 1:1 1:3")
    parser.add_argument("--rows", type=int, default=515)
    parser.add_argument("--dim", type=int, default=768)
    parser.add_argument("--top", type=int, default=5)
    parser.add_argument("--seed", type=int, default=83)
    parser.add_argument("--sessions", type=int, choices=[1, 2], default=2)
    parser.add_argument("--queries", type=int, default=300)
    parser.add_argument("--warmup", type=int, default=12)
    parser.add_argument("--batch", type=int, choices=range(1, 33), default=1)
    args = parser.parse_args()
    if args.queries % args.batch or args.warmup % args.batch:
        parser.error("--queries and --warmup must both be multiples of --batch")
    if not (1 <= args.top <= min(64, args.rows) and 16 <= args.dim <= 4096
            and 1 <= args.queries <= 2000
            and 0 <= args.warmup <= 100):
        parser.error("invalid layout or sample count")
    count = 2 if args.split else 1
    limit = max_index_rows(args.dim, query_batch=args.batch) * count
    if not count <= args.rows <= limit:
        parser.error(f"invalid --rows for this layout (max {limit})")
    if args.split:
        return compare_splits(args)
    data, expected = dataset(args)
    for device in (["cpu", "gpu"] if args.cuda else ["cpu"]):
        print(json.dumps(measure(args, device, data, expected)), flush=True)


if __name__ == "__main__":
    try:
        install_stop_handler()
        main()
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        sys.exit(f"search benchmark: {error}")
