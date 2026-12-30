"""An explicitly cooperative burst can make space without replaying its input."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import argparse
import json
from pathlib import Path
from statistics import median
import subprocess
import sys
import time
from unittest.mock import patch

root = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(root / "python"), str(root / "scripts")]
from compute_pool import local_pool
from drex import Linear, LinearPool
from python_compute_test import expect


def observe(client, *args):
    return json.loads(subprocess.check_output([*client, *args, "--output=json"], timeout=6))


def wait_for_priority(client):
    deadline = time.monotonic() + 4
    while time.monotonic() < deadline:
        if any(row.get("highest_pending_priority") == 8 for row in observe(client, "capacity")["groups"]):
            return
        time.sleep(0.02)
    raise RuntimeError("priority request did not queue")


def run(build, device):
    devices = ["cpu"] if device == "cpu" else ["cpu", device]
    with local_pool(build, devices, 2) as (client, address, _):
        options = dict(inputs=2, outputs=2, weight=50, prepare=True, executable=client[0], controller=address)
        test_priority(client, device, options)
        test_drain(client, device, options)
        test_joint(client, device, options)
        for group in observe(client, "capacity")["groups"]:
            if int(group.get("reserved_slots", 0)) or int(group.get("pending_sessions", 0)):
                raise RuntimeError(f"leaked a cooperative session: {group}")


def test_priority(client, device, options):
    high = dict(options, priority=8, queue_seconds=8, weight=50 if device == "cpu" else 100)
    interactive = Linear(device, [2, 0, 0, 3], **high)
    with (ThreadPoolExecutor(max_workers=1) as thread,
          LinearPool(["cpu"], [0, 1, 1, 0], rows=2, steps=3, **options) as pool,
          patch("drex._linear_pool.time") as clock):
        clock.monotonic.return_value = 10.0
        base, = pool.sessions
        expect(ValueError, lambda: list(pool.map([], cooperative=True)))
        expect(ValueError, lambda: list(pool.map([], burst=[device], cooperative=1)))
        values = ([i, -i] for i in range(127))
        blocks = {}
        results = pool.map_rows(values, burst=[device], scale_after=0, cooperative=True)
        borrowed = replacement = None
        prepared = None
        yielded = False
        try:
            for i, row in enumerate(results):
                if list(row) != [-i, i]:
                    raise RuntimeError(f"incorrect result {i} after yielding")
                receipt = pool.last_batch
                if receipt.index != i // 2 or blocks.setdefault(receipt.index, receipt) is not receipt:
                    raise RuntimeError("rows from a single block must share one execution record")
                if i == 0:
                    _, borrowed = pool.sessions
                    prepared = thread.submit(interactive.__enter__)
                    wait_for_priority(client)
                if not yielded and pool.sessions == (base,):
                    if borrowed.yield_hint != "priority" or i >= 80:
                        raise RuntimeError("did not release the borrowed session for real pressure")
                    if list(prepared.result(timeout=5)([2, 3])) != [4, 9]:
                        raise RuntimeError("wrong interactive result")
                    interactive.close()
                    clock.monotonic.return_value = 12.0
                    yielded = True
                elif yielded and replacement is None and len(pool.sessions) == 2:
                    _, replacement = pool.sessions
        finally:
            if prepared is not None and not prepared.done():
                results.close()
                prepared.result(timeout=12)
            interactive.close()
        if i != 126 or not isinstance(replacement, Linear) or replacement is borrowed or pool.sessions != (base,):
            raise RuntimeError("pool did not shrink, readmit a worker and drain at end")
        tasks = [worker.status() for worker in (base, borrowed, replacement)]
        handoffs = [info for info in blocks.values() if info.yield_hint is not None]
        if len(handoffs) != 1 or handoffs[0].task_id != borrowed.task_id or handoffs[0].yield_hint != "priority":
            raise RuntimeError(f"missing handoff attribution: {handoffs}")
        counts = [int(t["compute_progress"]["completed_batches"]) for t in tasks]
        if sum(counts) != 64 or min(counts) == 0 or tasks[0]["state"] != "TASK_STATE_RUNNING":
            raise RuntimeError(f"lost, replayed or interrupted work: {counts}")
        print(f"{device}: yielded and rejoined with {counts} ordered batches", flush=True)


def test_drain(client, device, options):
    node = "local-" + device
    with LinearPool(["cpu"], [2, 0, 0, 3], **options) as pool:
        base, = pool.sessions
        for cooperative in (False, True):
            source = ([i, -i] for i in range(64))
            results = pool.map(source, burst=[device], scale_after=0, cooperative=cooperative)
            for i, row in enumerate(results):
                if list(row) != [i * 2, -i * 3]:
                    raise RuntimeError("lost a product during drain")
                if i == 0:
                    _, borrowed = pool.sessions
                    observe(client, "drain", node)
                if not cooperative and len(pool.sessions) != 2:
                    raise RuntimeError("normal scaling must not change existing reservations mid-map")
            if borrowed.yield_hint != ("drain" if cooperative else None):
                raise RuntimeError("borrowed worker did not respect the cooperation setting")
            if i != 63 or pool.sessions != (base,) or base.status()["state"] != "TASK_STATE_RUNNING":
                raise RuntimeError("drain interrupted a fixed participant")
            observe(client, "resume", node)
        print(f"{device}: explicit drain preserves the base session", flush=True)


def test_joint(client, device, options):
    # Neither 50% volunteer can individually admit a 100% request.
    high = dict(options, priority=8, queue_seconds=8, weight=100)
    with ExitStack() as stack:
        interactive = Linear(device, [2, 0, 0, 3], **high)
        stack.callback(interactive.close)
        thread = stack.enter_context(ThreadPoolExecutor(max_workers=1))
        workers = [stack.enter_context(Linear(device, [i, 0, 0, i], yield_hints=True, **options))
                   for i in (1, 2)]
        pending = thread.submit(interactive.__enter__)
        wait_for_priority(client)
        deadline = time.monotonic() + 2
        remaining = {1, 2}
        while remaining and time.monotonic() < deadline:
            for i in sorted(remaining):
                worker = workers[i - 1]
                if list(worker([2, 3])) != [2 * i, 3 * i]:
                    raise RuntimeError("incorrect product ahead of joint handoff")
                if worker.yield_hint == "priority":
                    worker.close()
                    remaining.remove(i)
            time.sleep(0.005)
        if remaining:
            raise RuntimeError(f"missing joint handoff from workers {remaining}")
        if list(pending.result(timeout=5)([2, 3])) != [4, 9]:
            raise RuntimeError("joint handoff lost the interactive result")
        print(f"{device}: two 50% volunteers made room for one 100% priority session", flush=True)


def measure(client, address, device, cooperative):
    # On one CPU share two slots. With a second target, both participants
    # initially take an exclusive reservation on their own device.
    options = dict(executable=client[0], controller=address, inputs=2, outputs=1,
                   weight=50 if device == "cpu" else 100, prepare=True)
    with ExitStack() as stack:
        high = Linear(device, [2, 5], priority=8, queue_seconds=12, **options)
        stack.callback(high.close)
        thread = stack.enter_context(ThreadPoolExecutor(max_workers=1))
        pool = stack.enter_context(LinearPool(["cpu"], [2, 3], **options))
        blocks = 640
        source = ([i, 1] for i in range(blocks))
        results = pool.map(source, burst=[device], scale_after=0, cooperative=cooperative)
        if list(next(results)) != [3] or len(pool.sessions) != 2:
            raise RuntimeError("missing original or temporary worker")
        base, borrowed = pool.sessions
        start = time.monotonic()
        prepared = thread.submit(high.__enter__)
        wait_for_priority(client)

        def reply():
            if list(prepared.result(timeout=5)([2, 1])) != [9]:
                raise RuntimeError("incorrect interactive result")
            return time.monotonic() - start

        elapsed = None
        for i, result in enumerate(results, 1):
            if list(result) != [2 * i + 3]:
                raise RuntimeError(f"bad transform at {i}")
            if elapsed is None and prepared.done():
                position, elapsed = i + 1, reply()
            # Pace the local consumer equally for both policies. Never
            # delay the interactive request or manufacture device timings.
            time.sleep(0.002)
        if elapsed is None:
            position, elapsed = blocks, reply()
        if (i + 1 != blocks or pool.sessions != (base,) or
                borrowed.yield_hint != ("priority" if cooperative else None)):
            raise RuntimeError("unexpected handoff or incomplete batch stream")
        return position, elapsed


def compare(build, device, pairs):
    if not 1 <= pairs <= 50:
        raise ValueError("choose 1..50 comparison pairs")
    devices = ["cpu"] if device == "cpu" else ["cpu", device]
    results = {False: [], True: []}
    with local_pool(build, devices, 2 if device == "cpu" else 1) as (client, address, _):
        print(f"Loan: {device}   |   priority 8   |   640 blocks, paced consumer (2 ms)")
        for pair in range(pairs):
            for cooperative in ((False, True) if pair % 2 == 0 else (True, False)):
                count, elapsed = measure(client, address, device, cooperative)
                groups = observe(client, "capacity")["groups"]
                if any(int(g.get("reserved_slots", 0)) or int(g.get("pending_sessions", 0)) for g in groups):
                    raise RuntimeError("comparison leaked sessions")
                results[cooperative].append(elapsed)
                mode = "cooperative" if cooperative else "fixed"
                print(f"{pair + 1:2}  {mode:<12}  reply {1000 * elapsed:8.2f} ms  |  {count:3}/640 consumed",
                      flush=True)
    print(f"Median response: fixed {1000 * median(results[False]):.2f} ms, "
          f"cooperative {1000 * median(results[True]):.2f} ms")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("device", choices=["cpu", "gpu"])
    parser.add_argument("--compare", type=int, metavar="PAIRS", help="run a paced priority comparison instead")
    args = parser.parse_args()
    if args.compare is None:
        run(args.build, args.device)
    else:
        compare(args.build, args.device, args.compare)
