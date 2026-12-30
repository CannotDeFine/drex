#!/usr/bin/env python3
"""Exercise two renewable compute sessions per selected private Agent."""

import argparse
from array import array
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import json
from pathlib import Path
import subprocess
import sys
import time

from compute_demo import install_stop_handler
from compute_pool import local_pool
from compute_scenario import DIM, Search, request
from compute_sdk import load_sdk
from share_demo import default_build


def verify_pair(pair, identity):
    for task in pair:
        snapshot = task.status()
        allocation = snapshot["allocation"]
        current = (allocation["allocation_id"], allocation["lease"]["generation"])
        if identity.setdefault(task.task, current) != current:
            raise RuntimeError("session replaced while active")


def rebalance(pair):
    first, second = pair
    if first.weight == 60:
        first.share(25)
        second.share(75)
    else:
        second.share(40)
        first.share(60)


def exercise(client, devices, seconds):
    identity = {}
    with ExitStack() as stack:
        pairs = []
        for device in devices:
            pair = [Search(stack, client, device, weight, row, renew_seconds=30)
                    for row, weight in enumerate((60, 40))]
            for row, task in enumerate(pair):
                task.receive(row)
            verify_pair(pair, identity)
            pairs.append(pair)
        print(f"Active: {', '.join(devices)}  |  2 clients each  |  lease 30s", flush=True)
        start = time.monotonic()
        changes = 0
        ticks = 0
        while time.monotonic() - start < seconds:
            ticks += 1
            for index, pair in enumerate(pairs):
                for j, task in enumerate(pair):
                    task.query((ticks + j + index) % DIM)
            if time.monotonic() - start >= (changes + 1) * 10:
                for pair in pairs:
                    rebalance(pair)
                    verify_pair(pair, identity)
                changes += 1
                print(f"{time.monotonic() - start:.1f}s  |  {ticks + 1} queries/client  |  "
                      f"weights {pairs[0][0].weight}:{pairs[0][1].weight}", flush=True)
            time.sleep(0.25)
        for pair in pairs:
            verify_pair(pair, identity)
            for task in pair:
                task.finish()
        results = request(client, "tasks")["tasks"]
        if len(results) != len(identity) or any("allocation" in r for r in results):
            raise RuntimeError("sessions survived release or unexpected new sessions")
        return dict(devices=devices, sessions=len(identity), queries=sum(s.count for p in pairs for s in p),
                    weight_changes_per_session=changes, elapsed_s=round(time.monotonic() - start, 2))


def mixed_batch(pair, tick):
    # A rolling permutation with distinguishable rows and steps repeated
    # on the Agent. No intermediate products should appear on the wire.
    model, index = pair
    offset = tick % 1024
    first = array("f", range(offset, offset + 128))
    block = array("f")
    expected = array("f")
    for row in range(65):
        values = first[row:] + first[:row]
        block.extend(values)
        expected.extend(values[-16:] + values[:-16])

    def transform():
        if model(block).tobytes() != expected.tobytes():
            raise RuntimeError(f"incorrect rotation on {model.device}")

    def rank():
        # Each bank vector encodes two base-32 digits. Exactly one score
        # is 2; every row matching just one digit ties for second place.
        ids = [(offset + i * 131) % 1024 for i in range(8)]
        queries = [digit_vector(i) for i in ids]
        results = list(index.search_many(queries))
        if len(results) != len(ids):
            raise RuntimeError("incomplete query batch")
        for i, hits in zip(ids, results):
            x, y = divmod(i, 32)
            second = min(32 * x + (y == 0), 32 * (x == 0) + y)
            if [(h["index"], h["score"]) for h in hits] != [(i, 2), (second, 1)]:
                raise RuntimeError(f"incorrect ranking on {index.device}")

    return transform, rank


def digit_vector(i):
    row = array("f", [0]) * 64
    row[i // 32] = row[32 + i % 32] = 1
    return row


def check_mixed(pairs, identities, elapsed, ticks, changes, released=False):
    for pair in pairs:
        for i, job in enumerate(pair):
            task = job.status()
            stats = task["compute_progress"]
            macs = 1024 * 64 * 8 if i else 65 * 128 * 128 * 16
            elements = (1024 + 8 * ticks) * 64 if i else (128 + 65 * ticks) * 128
            timer = "cuda-event" if job.device == "gpu" else "host"
            if (int(stats["completed_batches"]) != ticks or int(stats["macs"]) != macs * ticks
                    or int(stats["input_bytes"]) != elements * 4 or stats["timer"] != timer
                    or int(stats["compute_ns"]) != elapsed[job]):
                raise RuntimeError(f"incorrect mixed accounting on {job.device}: {stats}")
            if released:
                if "allocation" in task or task["state"] != "TASK_STATE_SUCCEEDED":
                    raise RuntimeError("failed to release mixed workloads")
                continue
            allocation = task["allocation"]
            identity = job.task_id, allocation["allocation_id"], allocation["lease"]["generation"]
            weight = (25, 75) if changes % 2 else (60, 40)
            if (identities.setdefault(job, identity) != identity or task["state"] != "TASK_STATE_RUNNING"
                    or allocation["node_id"] != "local-" + job.device
                    or allocation["compute_resources"][0]["utilization_percent"] != weight[i]):
                raise RuntimeError("incorrect placement, allocation identity or weight")


def mixed(client, address, devices, seconds):
    sdk = load_sdk()
    identities = {}
    weights = array("f", [0]) * 128 ** 2
    for i in range(128):
        weights[128 * i + (i + 1) % 128] = 1
    bank = array("f", (v for i in range(1024) for v in digit_vector(i)))
    with ExitStack() as stack:
        pairs = []
        for device in devices:
            opts = dict(controller=address, executable=client[0], prepare=True, renew_seconds=30)
            model = sdk.Linear(device, weights, inputs=128, outputs=128, rows=65, steps=16, weight=60, **opts)
            index = sdk.VectorIndex(device, bank, dimensions=64, k=2, query_batch=8, metric="dot", weight=40, **opts)
            pairs.append((stack.enter_context(model), stack.enter_context(index)))
        pool = stack.enter_context(ThreadPoolExecutor(max_workers=2 * len(pairs)))
        elapsed = {job: 0 for pair in pairs for job in pair}
        start = time.monotonic()
        ticks = changes = 0
        while time.monotonic() - start < seconds:
            calls = [pool.submit(fn) for i, pair in enumerate(pairs) for fn in mixed_batch(pair, ticks + i)]
            for call in calls:
                call.result()
            ticks += 1
            for job in elapsed:
                elapsed[job] += job.compute_ns
            if time.monotonic() - start >= (changes + 1) * 10:
                for model, index in pairs:
                    if changes % 2:
                        index.set_weight(40)
                        model.set_weight(60)
                    else:
                        model.set_weight(25)
                        index.set_weight(75)
                changes += 1
                print(f"{time.monotonic() - start:.1f}s  |  {ticks} batches/client  |  {changes} changes", flush=True)
                check_mixed(pairs, identities, elapsed, ticks, changes)
            elif ticks == 1:
                check_mixed(pairs, identities, elapsed, ticks, changes)
            time.sleep(0.25)
        check_mixed(pairs, identities, elapsed, ticks, changes)
    check_mixed(pairs, identities, elapsed, ticks, changes, released=True)
    return dict(devices=devices, sessions=len(identities), queries=ticks * len(pairs) * 8,
                transformed_rows=ticks * len(pairs) * 65, weight_changes_per_session=changes,
                elapsed_s=round(time.monotonic() - start, 2))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=default_build())
    parser.add_argument("--seconds", type=int, default=90)
    parser.add_argument("--cuda", action="store_true")
    parser.add_argument("--reference", action="store_true")
    parser.add_argument("--mixed", action="store_true", help="run concurrent transforms and dot-product retrieval")
    args = parser.parse_args()
    if not 1 <= args.seconds <= 3600:
        parser.error("--seconds must be 1..3600")
    devices = ["cpu"]
    if args.cuda:
        devices.append("gpu")
    if args.reference:
        devices.extend(["sim-fpga", "sim-npu", "sim-dpu", "sim-asic"])
    with local_pool(args.build, devices, 2) as (client, address, _):
        result = (mixed(client, address, devices, args.seconds) if args.mixed else
                  exercise(client, devices, args.seconds))
    print(json.dumps(result))


if __name__ == "__main__":
    try:
        install_stop_handler()
        main()
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        sys.exit(f"compute soak: {error}")
