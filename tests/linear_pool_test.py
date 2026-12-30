"""Demand-driven, bounded scheduling of independent blocks across compute Agents."""

from array import array
from concurrent.futures import wait
import os
from pathlib import Path
import subprocess
import sys
import threading
from unittest.mock import patch

root = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(root / "python"), str(root / "scripts")]
from compute_pool import local_pool
from compute_demo import endpoint, service
from drex import BatchInfo, ComputeError, Linear, LinearPool, NoCapacity
from python_compute_test import expect


def skewed_producer(pool, prefetch=2):
    # Hold the first worker until every other worker together has returned
    # a full lookahead window minus one. Round-robin dispatch would hang.
    window = prefetch * len(pool.sessions)
    full = threading.Event()
    lock = threading.Lock()
    fast = 0
    apply = Linear.__call__

    def delayed(worker, block):
        nonlocal fast
        if worker is pool.sessions[0]:
            if not full.wait(10):
                raise RuntimeError("fast workers were starved by a blocked session")
        result = apply(worker, block)
        if worker is not pool.sessions[0]:
            with lock:
                fast += 1
                if fast == window - 1:
                    full.set()
        return result

    produced = consumed = 0

    def source():
        nonlocal produced
        shared = array("f", [0, 0, 0, 0])
        for i in range(79):
            produced += 1
            if produced - consumed > window:
                raise RuntimeError("unbounded lookahead")
            shared[0], shared[1], shared[2], shared[3] = i, -i, i + 17, -1
            yield shared

    with patch.object(Linear, "__call__", delayed):
        receipts = []
        for block in pool.map(source()):
            i = consumed
            if block != array("f", [-i, i, -1, i + 17]):
                raise RuntimeError(f"out-of-order or overwritten input: {block} at {i}")
            info = pool.last_batch
            if (not isinstance(info, BatchInfo) or info.index != i or not info.task_id
                    or not info.compute_ns or info.yield_hint is not None):
                raise RuntimeError(f"incorrect attribution: {info}")
            receipts.append(info)
            consumed += 1
    if produced != 79 or consumed != 79 or not full.is_set():
        raise RuntimeError("incomplete dispatch")
    for member in pool.sessions:
        progress = member.status()["compute_progress"]
        blocks = [r for r in receipts if r.task_id == member.task_id]
        if (len(blocks) != int(progress["completed_batches"])
                or sum(r.compute_ns for r in blocks) != int(progress["compute_ns"])
                or any(r.device != member.device or r.timer != progress["timer"] for r in blocks)):
            raise RuntimeError("buffered metadata does not match the actual task measurements")

def elastic(devices, weights, options):
    blocks = [[i, 2, 3, 4] for i in range(40)]
    with LinearPool(devices[:1], weights, **options) as pool:
        first, = pool.sessions
        iterator = pool.map(blocks)
        if next(iterator) != array("f", [2, 0, 4, 3]):
            raise RuntimeError("incorrect first result")
        initial = first.status()["allocation"]["allocation_id"]
        expect(ComputeError, lambda: pool.remove(first))
        # A slot with weight 50 already exists; 51 cannot fit. The rejected
        # addition must not change membership or consume an input block.
        expect(NoCapacity, lambda: pool.add(devices[0], weight=51))
        expect(NoCapacity, lambda: pool.add("asic"))
        if pool.sessions != (first,) or first.status()["allocation"]["allocation_id"] != initial:
            raise RuntimeError("rejected scale-out disturbed the original allocation")
        other = pool.add(devices[1])
        if int(other.status()["compute_progress"].get("completed_batches", 0)):
            raise RuntimeError("new member already submitted a batch")
        for i, result in enumerate(iterator, start=1):
            if result != array("f", [2, i, 4, 3]):
                raise RuntimeError("dropped or reordered input while resizing")
            if i == 7:
                pool.remove(other)
                if other.status()["state"] != "TASK_STATE_SUCCEEDED":
                    raise RuntimeError("drained worker did not release")
                expect(ComputeError, lambda: pool.remove(other))
            elif i == 13:
                replacement = pool.add(devices[1])
            elif i == 20:
                if first.status()["allocation"]["allocation_id"] != initial:
                    raise RuntimeError("worker was restarted unexpectedly")
                pool.remove(first)
    counts = [int(worker.status()["compute_progress"]["completed_batches"])
              for worker in (first, other, replacement)]
    if i != len(blocks) - 1 or sum(counts) != len(blocks) or min(counts) < 1:
        raise RuntimeError(f"lost batches on resize: {counts}")
    print(f"elastic 1 -> 2 -> 1 -> 2 -> 1, verified 40 batches, counts={counts}", flush=True)


def automatic(devices, weights, options):
    extra = devices[1]
    with LinearPool(devices[:1], weights, **options) as pool:
        base, = pool.sessions
        for choices, delay in [("gpu", 0), (["unknown"], 0), (["gpu"] * 6, 1),
                               ([extra], -1), ([extra], float("nan"))]:
            expect(ValueError, lambda: list(pool.map([], burst=choices, scale_after=delay)))
        with patch.object(pool, "_add", wraps=pool._add) as join:
            if list(pool.map([], burst=[extra], scale_after=0)):
                raise RuntimeError("empty map yielded work")
            list(pool.map([[1, 2, 3, 4]], burst=[extra], scale_after=0))
            list(pool.map([[1, 2, 3, 4]] * 5, burst=[extra], scale_after=100))
            join.assert_not_called()

        # Hold the other device. The first admission fails; the prefetched
        # block belongs to the original worker. Advance just the policy clock.
        blocker_options = dict(options, weight=100, prepare=True)
        with (Linear(extra, weights, **blocker_options) as blocker,
              patch("drex._linear_pool.time") as clock,
              patch.object(pool, "_add", wraps=pool._add) as join):
            clock.monotonic.return_value = 10.0
            rows = ([i, -i] for i in range(61))
            results = pool.map_rows(rows, burst=[extra], scale_after=0)
            added = None
            for i, result in enumerate(results):
                if result != array("f", [-i, i]):
                    raise RuntimeError(f"incorrect result at automatic resize: {i}")
                if i == 8:
                    join.assert_called_once()
                    expect(ComputeError, lambda: pool.remove(base))
                    expect(ComputeError, lambda: pool.add(extra))
                    blocker.close()
                    clock.monotonic.return_value = 12.0
                if len(pool.sessions) == 2:
                    added = pool.sessions[-1]
            if i != 60 or join.call_count != 2 or added is None or pool.sessions != (base,):
                raise RuntimeError("did not retry, admit and drain exactly one worker")
            if (added.status()["state"] != "TASK_STATE_SUCCEEDED" or
                    base.status()["state"] != "TASK_STATE_RUNNING"):
                raise RuntimeError("automatic drain changed the wrong sessions")
            counts = [int(s.status()["compute_progress"]["completed_batches"]) for s in (base, added)]
            if sum(counts) != 6 + 31 or min(counts) < 1:
                raise RuntimeError(f"automatic resize replayed or dropped work: {counts}")
            print(f"burst: 1 -> busy -> 2 -> 1, 61 ordered rows, counts={counts}", flush=True)


def variable_demand(base_device, client, address):
    # One real idle CPU to borrow. Advance only the policy clock, so
    # scheduling decisions do not depend on local hardware speeds.
    with (LinearPool([base_device], [2], inputs=1, outputs=1, controller=address,
                     executable=client[0], renew_seconds=20) as pool,
          patch("drex._linear_pool.time") as clock):
        clock.monotonic.return_value = 10.0
        base, = pool.sessions
        calls = 0

        def measured(futures, **kwargs):
            nonlocal calls
            result = wait(futures)
            calls += 1
            clock.monotonic.return_value += 5 if calls == 1 else 0.25
            return result

        def idle():
            wait(pool._running.values())
            clock.monotonic.return_value += 1

        def source():
            for i in range(120):
                if i < 20 or 40 <= i < 60:
                    idle()
                yield [i]

        changes = []
        seen = set()
        with patch("drex._linear_pool.wait", measured):
            for i, row in enumerate(pool.map(source(), burst="auto", scale_after=1)):
                if row != array("f", [2 * i]) or pool.last_batch.index != i:
                    raise RuntimeError("incorrect result while demand changed")
                seen.add(pool.last_batch.task_id)
                if not changes or changes[-1][1] != len(pool.sessions):
                    changes.append((i, len(pool.sessions)))
                if 80 <= i < 100:
                    idle()
        if (i != 119 or [n for _, n in changes] != [1, 2, 1, 2, 1, 2]
                or not all(lo <= i < lo + 20 for (i, _), lo in zip(changes, range(0, 120, 20)))
                or len(seen) != 4 or pool.sessions != (base,)):
            raise RuntimeError(f"expected demand-driven release and return: {changes}")
        print(f"auto: 120 ordered calls, workers by demand {changes}", flush=True)


def base_first(client, address):
    # A volunteer requesting the same exclusive worker must never get
    # ahead of a lazy primary, even when the latter starts slowly.
    with LinearPool(["cpu"], [3], inputs=1, outputs=1, controller=address,
                    executable=client[0], try_now=True) as pool:
        base, = pool.sessions
        apply = Linear.__call__
        joined = threading.Event()

        def slow_start(worker, data):
            if worker is base and not worker.task_id:
                joined.wait(timeout=0.1)
            return apply(worker, data)

        def join(*args, **kwargs):
            joined.set()
            if not base.task_id:
                raise RuntimeError("optional worker raced required admission")
            raise NoCapacity("test refusal")

        with patch.object(Linear, "__call__", slow_start), patch.object(pool, "_add", side_effect=join):
            rows = pool.map(([i] for i in range(8)), burst=["cpu"], scale_after=0)
            if [row[0] for row in rows] != [3 * i for i in range(8)] or not joined.is_set():
                raise RuntimeError("eager refusal lost results or disabled growth")


def pinned_burst(build, client, address):
    command = [build / "compute/drex-compute-agent", f"--controller_address={address}",
               "--device=cpu", "--node_id=cpu@2", "--max_sessions=2", f"--listen_address={endpoint()}"]
    opts = dict(inputs=1, outputs=1, weight=50, controller=address, executable=client[0])
    for name in ("auto@2", "cpu@", "cpu@" + "x" * 256):
        expect(ValueError, lambda: Linear(name, [3], **opts))
    expect(ValueError, lambda: Linear("cpu@2", [3], node="other", **opts))
    with (service(command, b"compute.ready"),
          LinearPool(["cpu@local-cpu"], [3], **opts) as pool,
          patch("drex._linear_pool.time") as clock):
        clock.monotonic.return_value = 10.0
        base, = pool.sessions
        borrowed = set()
        for i, row in enumerate(pool.map(([i] for i in range(160)), burst=["cpu@cpu@2"],
                                         scale_after=0, cooperative=True)):
            if row[0] != 3 * i or pool.last_batch.device != "cpu":
                raise RuntimeError("incorrect pinned result")
            if len(pool.sessions) == 2:
                borrowed.add(pool.sessions[1])
            if i == 8:
                subprocess.check_output([*client, "drain", "cpu@2"], timeout=5)
            if i == 64:
                clock.monotonic.return_value = 12.0
            if i == 96:
                if pool.sessions != (base,) or len(borrowed) != 1:
                    raise RuntimeError("borrowed a spare share from the wrong node")
                subprocess.check_output([*client, "resume", "cpu@2"], timeout=5)
                clock.monotonic.return_value = 14.0
        if i != 159 or len(borrowed) != 2 or any(
                job.status()["placement"]["node_id"] != "cpu@2" for job in borrowed):
            raise RuntimeError("burst did not rejoin on its original node")


def discover(build, client, address):
    command = [build / "compute/drex-compute-agent", f"--controller_address={address}",
               "--device=cpu", "--node_id=late-cpu", "--max_sessions=2", f"--listen_address={endpoint()}"]
    options = dict(inputs=1, outputs=1, weight=50, controller=address, executable=client[0])
    with (LinearPool(["cpu"], [3], **options) as pool,
          patch("drex._linear_pool.time") as clock):
        clock.monotonic.return_value = 10.0
        base, = pool.sessions
        with (patch.object(base, "_json_command", wraps=base._json_command) as query,
              patch.object(pool, "_add", wraps=pool._add) as join):
            list(pool.map([], burst="auto", scale_after=0))
            list(pool.map([[3]], burst="auto", scale_after=0))
            list(pool.map([[1]] * 4, burst="auto", scale_after=200))
            query.assert_not_called()
            results = pool.map(([i] for i in range(40)), burst="auto", scale_after=0, cooperative=True)
            for i in range(5):
                if next(results) != array("f", [3 * i]):
                    raise RuntimeError("incorrect result before discovery")
            # Half a share here is free. Discovery should not take it,
            # nor should it use any of the idle CPU reference Agents.
            query.assert_called_once_with("capacity")
            join.assert_not_called()
            # An exclusive device cannot take a half-share. Do not
            # redirect the speculative worker back onto the busy CPU.
            with service(command[:4] + [f"--listen_address={endpoint()}"], b"compute.ready"):
                with Linear("cpu", [3], try_now=True, idle_only=True, **options) as probe:
                    expect(NoCapacity, lambda: probe([1]))
            with service(command, b"compute.ready"):
                clock.monotonic.return_value = 12.0
                tasks = {base.task_id}
                for i, row in enumerate(results, start=5):
                    if row != array("f", [i * 3]):
                        raise RuntimeError("incorrect result after discovery")
                    tasks.add(pool.last_batch.task_id)
                if i != 39 or query.call_count != 2 or len(tasks) != 2 or pool.sessions != (base,):
                    raise RuntimeError("unexpected discovery, growth or release count")
                join.assert_called_once_with("cpu", weight=None, try_now=True, cooperative=True, idle_only=True)
                temporary = (tasks - {base.task_id}).pop()
                task = base._json_command("status", temporary)
                if task["placement"]["node_id"] != "late-cpu" or task["state"] != "TASK_STATE_SUCCEEDED":
                    raise RuntimeError(f"expected the newly arrived worker to finish: {task}")
            print("auto: one CPU -> late CPU -> original CPU; 40 ordered results", flush=True)


def run(build, devices):
    with local_pool(build, devices, 2) as (client, address, _):
        with patch.dict(os.environ, DREX_CONTROLLER_ADDRESS=address,
                        PATH=str(client[0].parent.resolve()) + os.pathsep + os.environ["PATH"]):
            with LinearPool([devices[0]], [2], inputs=1, outputs=1, weight=50, prepare=True) as pinned:
                os.environ.update(DREX_CONTROLLER_ADDRESS="127.0.0.1:0", PATH="")
                first, = pinned.sessions
                second = pinned.add(devices[0])
                pinned.remove(first)
                pinned.add(devices[0])
                if second([3])[0] != 6:
                    raise RuntimeError("late join changed Controller or CLI")
        options = dict(controller=address, executable=client[0], renew_seconds=20, weight=50,
                       inputs=2, outputs=2, rows=2, steps=3)
        weights = [0, 1, 1, 0]
        elastic(devices, weights, options)
        automatic(devices, weights, dict(options, queue_seconds=20))
        variable_demand(devices[1], client, address)
        if "gpu" not in devices:
            base_first(client, address)
            discover(build, client, address)
            pinned_burst(build, client, address)
        batched = dict(options, rows=65)
        with LinearPool(devices, weights, **batched) as pool:
            for count in (0, 1, 64, 65, 66, 130, 1067):
                answers = list(pool.map_rows(([i, -i] for i in range(count))))
                if len(answers) != count or any(row != array("f", [-i, i]) for i, row in enumerate(answers)):
                    raise RuntimeError(f"bad output at {count} rows")
        with LinearPool(devices[:1], [2, 3], inputs=2, outputs=1, rows=65, controller=address,
                        executable=client[0]) as single:
            if list(single.map_rows([[1, 5]])) != [array("f", [17])]:
                raise RuntimeError("rectangular partial batch lost its output")
            expect(ValueError, lambda: list(single.map_rows([[2, 3], [4]])))
            expect(ComputeError, lambda: list(single.map_rows([])))
        for invalid in ("cpu", [], ["cpu"] * 7):
            expect(ValueError, lambda: LinearPool(invalid, weights, **options))
        for invalid in (1, 9, True, 2.5, None):
            expect(ValueError, lambda: LinearPool(devices, weights, prefetch=invalid, **options))
        with LinearPool(devices[:2], weights, prefetch=8, **options) as widened:
            skewed_producer(widened, prefetch=8)
        with LinearPool(devices, iter(weights), **options) as pool:
            if list(pool.map([])) or any(member.task_id for member in pool.sessions):
                raise RuntimeError("empty input allocated work")
            skewed_producer(pool)
            if list(pool.map([])) or pool.last_batch is not None:
                raise RuntimeError("empty iteration retained previous metadata")
            if list(pool.map([[1, 2, 3, 4]])) != [array("f", [2, 1, 4, 3])]:
                raise RuntimeError("failed to reuse existing sessions")
        expect(ComputeError, lambda: list(pool.map([])))
        states = [member.status() for member in pool.sessions]
        counts = []
        for state in states:
            progress = state["compute_progress"]
            count = int(progress["completed_batches"])
            counts.append(count)
            if (state["state"] != "TASK_STATE_SUCCEEDED" or "allocation" in state
                    or int(progress["input_bytes"]) != 16 * (1 + count)
                    or int(progress["slices"]) != 3 * count):
                raise RuntimeError(f"bad final state: {state}")
        if sum(counts) != 80 or min(counts) < 1:
            raise RuntimeError(f"incorrect distribution: {counts}")
        print(f"80 ordered outputs; session batch counts {dict(zip(devices, counts))}", flush=True)

        def verify_release(group):
            for session in group.sessions:
                if session.task_id and "allocation" in session.status():
                    raise RuntimeError("left a worker allocated")
                if session._child.poll() is None:
                    raise RuntimeError("did not reap a client")

        with LinearPool(devices, weights, **options) as pool:
            iterator = pool.map([[1, 0, 2, 0]] * 30)
            next(iterator)
            expect(ComputeError, lambda: list(pool.map([])))
            iterator.close()
            expect(ComputeError, lambda: list(pool.map([])))
        verify_release(pool)
        with LinearPool(devices, weights, **options) as pool:
            list(pool.map([[1] * 4] * len(devices)))
            subprocess.check_output([*client, "cancel", pool.sessions[0].task_id], timeout=6)
            expect(ComputeError, lambda: list(pool.map([[2] * 4] * len(devices))))
            expect(ComputeError, lambda: list(pool.map([])))
        verify_release(pool)
        print("early stop and canceled worker both release peers", flush=True)


if __name__ == "__main__":
    run(Path(sys.argv[1]), sys.argv[2:])
