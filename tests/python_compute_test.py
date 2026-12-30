"""Exercise local Python arrays through unmodified DReX CLI processes."""

from array import array
import json
import os
from pathlib import Path
from unittest.mock import patch
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(root / "python"), str(root / "scripts"), str(root / "examples")]
from compute_pool import local_pool
from compute_scenario import request
from drex import ComputeError, Linear, LinearPool, NoCapacity, ShardedLinear, ShardedVectorIndex, VectorIndex
from drex._stream import _Stream
from faq_search import answer
from share_demo import wait_for


def expect(error, call):
    try:
        call()
    except error:
        return
    raise RuntimeError(f"expected {error}")


def check_broken_pipe():
    # Feed a frame larger than a pipe. The client closes the read-side
    # reporting pipes before closing its input without consuming it.
    stream = Linear("cpu", array("f", [1]) * (512 * 512), inputs=512, outputs=512, timeout=2)
    stream._argv = [sys.executable, "-c", "import os, time; os.close(1); os.close(2); time.sleep(0.1)"]
    with stream:
        expect(ComputeError, lambda: stream([1] * 512))
    if stream._child.poll() is None:
        raise RuntimeError("failed client not reaped")


def check_group_failure(client, device, options):
    # Hold the second input until the first CLI really is queued. It must
    # be canceled by the group, not expire and mask the original error.
    exchange = _Stream._exchange
    queued = []

    def pending():
        return next((t["spec"]["task_id"] for t in request(client, "sessions").get("tasks", [])
                     if t["state"] == "TASK_STATE_PENDING"), None)

    def delayed(worker, *args):
        if worker.device == device:
            queued.append(wait_for(pending, "pending peer"))
        return exchange(worker, *args)

    names = ["fpga", device]
    opts = dict(options, queue_seconds=10)
    nan = float("nan")
    with Linear(device, [2], inputs=1, outputs=1, prepare=True, **options) as independent:
        cases = [
            (ShardedLinear(names, [1, 2], inputs=2, outputs=1, **opts), lambda job: job([1, nan])),
            (ShardedVectorIndex(names, [1, 1, 0, 0], dimensions=2, **opts), lambda job: job([1, 2])),
            (LinearPool(names, [1], inputs=1, outputs=1, **opts), lambda job: list(job.map([[1], [nan]]))),
        ]
        for group, call in cases:
            try:
                with group, patch.object(_Stream, "_exchange", delayed):
                    call(group)
            except ComputeError as exc:
                if "finite" not in str(exc):
                    raise
            else:
                raise RuntimeError("expected invalid input to abort the entire operation")
            state = request(client, "status", queued.pop())["state"]
            if state != "TASK_STATE_CANCELED" or independent([7])[0] != 14:
                raise RuntimeError(f"incorrect cancellation scope: {state}")


def run(build, device):
    check_broken_pipe()
    with local_pool(build, [device], 2) as (client, address, _):
        options = dict(controller=address, executable=client[0], renew_seconds=15, weight=50)
        check_group_failure(client, device, options)
        for invalid in (-1, 301, 1.5, True):
            expect(ValueError, lambda: Linear(device, [1], inputs=1, outputs=1,
                                              queue_seconds=invalid, **options))
        expect(ValueError, lambda: Linear(device, [1], inputs=1, outputs=1,
                                          queue_seconds=20, try_now=True, **options))
        notices = []
        expect(ValueError, lambda: Linear(device, [1], inputs=1, outputs=1, on_task=True, **options))
        with Linear(device, [2], inputs=1, outputs=1, queue_seconds=30, on_task=notices.append, **options) as queued:
            if queued([3])[0] != 6 or queued.status()["spec"]["compute_queue_seconds"] != 30:
                raise RuntimeError("queue limit not acknowledged")
            if queued([4])[0] != 8 or notices != [queued.task_id]:
                raise RuntimeError("expected a single announcement for a reused session")
        results = list(answer(["where is free compute", "adjust weight", "xyzzy", "cancel task"], device, **options))
        expected = ["drex nodes", "drex share TASK_ID WEIGHT", None, "drex cancel TASK_ID"]
        if [r[0] if r else None for r in results] != expected:
            raise RuntimeError(f"FAQ ranking mismatch: {results}")
        print(results)
        cjk = [("\u53d6\u6d88\u4efb\u52a1", "cancel"), ("\u67e5\u770b\u8282\u70b9", "nodes")]
        if [r[0] for r in answer(["\u4efb\u52a1\u53d6\u6d88"], device, cjk, **options)] != ["cancel"]:
            raise RuntimeError("unspaced CJK queries must match by character pairs")

        def status(task):
            return json.loads(subprocess.check_output([*client, "status", task, "--output=json"], timeout=5))

        expect(ValueError, lambda: Linear(device, [1], inputs=2, outputs=1, **options))
        expect(ValueError, lambda: VectorIndex(device, array("d", [1, 2]), dimensions=2, **options))
        expect(ValueError, lambda: VectorIndex(device, [1, 2, 3], dimensions=2, **options))
        expect(ValueError, lambda: VectorIndex(device, [1], dimensions=1, metric="unknown", **options))
        with VectorIndex(device, [0, 3e38], dimensions=1, metric="dot", **options) as raw:
            if raw([0]) != [{"index": 0, "score": 0}] or raw([1])[0]["index"] != 1:
                raise RuntimeError("dot metric lost zero or unnormalized scores")
            expect(ComputeError, lambda: raw([2]))
        expect(ValueError, lambda: Linear(device, [1], inputs=1, outputs=1, priority=10, **options))
        expect(ValueError, lambda: Linear(device, [1], inputs=1, outputs=1, prepare=1, **options))
        expect(ValueError, lambda: Linear(device, [1], inputs=1, outputs=1, try_now=1, **options))
        notices.clear()
        with VectorIndex("asic", [1, 2], dimensions=2, try_now=True, on_task=notices.append, **options) as busy:
            expect(NoCapacity, lambda: busy([1, 1]))
        if notices:
            raise RuntimeError("announced a refused immediate reservation")
        with Linear(device, [2, 3], inputs=2, outputs=1, prepare=True, on_task=notices.append, **options) as empty:
            if notices != [empty.task_id]:
                raise RuntimeError("missing preparation announcement")
            state = empty.status()
            progress = state["compute_progress"]
            if (state["state"] != "TASK_STATE_RUNNING" or int(progress["input_bytes"]) != 8
                    or int(progress.get("completed_batches", 0)) or empty.compute_ns is not None):
                raise RuntimeError(f"prepared worker charged a phantom batch: {progress}")
        if empty.status()["state"] != "TASK_STATE_SUCCEEDED":
            raise RuntimeError("prepared worker did not release")
        with Linear(device, [2, 3], inputs=2, outputs=1, prepare=True, **options) as prepared:
            if prepared([1, 2])[0] != 8 or int(prepared.status()["compute_progress"]["input_bytes"]) != 16:
                raise RuntimeError("first batch repeated or lost the prepared weights")
        expect(ValueError, lambda: Linear(device, [1, 2], inputs=1, outputs=2, steps=2, **options))
        for invalid in (0, 129, 1.5, True):
            expect(ValueError, lambda: Linear(device, [1], inputs=1, outputs=1, steps=invalid, **options))
        with Linear(device, [0.9, 0.1, 0.25, 0.75], inputs=2, outputs=2, steps=2, **options) as transition:
            result = transition([1, 0])
            if abs(result[0] - 0.835) > 1e-6 or abs(result[1] - 0.165) > 1e-6:
                raise RuntimeError(f"incorrect two-state transition: {result}")
        for batch in (0, 33, True):
            expect(ValueError, lambda: VectorIndex(device, [1], dimensions=1, query_batch=batch, **options))
        with VectorIndex(device, [1, 0, 0, 1], dimensions=2, prepare=True, **options) as warm:
            progress = warm.status()["compute_progress"]
            if (int(progress["input_bytes"]) != 16 or int(progress.get("completed_batches", 0))
                    or warm.compute_ns is not None):
                raise RuntimeError(f"unexpected charge for a prepared bank: {progress}")
            if warm([0, 2])[0]["index"] != 1 or int(warm.status()["compute_progress"]["input_bytes"]) != 24:
                raise RuntimeError("first query did not reuse prepared bank")
        # Exercise the maximum reply size (32 x 64 matches), including
        # JSON larger than a pipe buffer, before reusing the same session.
        with VectorIndex(device, [1, 2] * 64, dimensions=2, k=64, query_batch=32, **options) as index:
            if list(index.search_many([])) or index.task_id:
                raise RuntimeError("empty queries submitted work")
            source = ([1, 0] if i % 2 else [-1, 0] for i in range(35))
            groups = list(index.search_many(source))
            if len(groups) != 35 or any(len(hits) != 64 or hits[0]["index"] != 0 or
                                        (hits[0]["score"] > 0) != bool(i % 2)
                                        for i, hits in enumerate(groups)):
                raise RuntimeError("wrong full or tail query batch")
            if len(index([1, 2])) != 64:
                raise RuntimeError("failed to reuse batched index")
        with Linear(device, [2, 3], inputs=2, outputs=1, priority=8, **options) as model:
            expect(ComputeError, model.status)
            expect(ComputeError, lambda: model.set_weight(50))
            expect(ValueError, lambda: model([1]))
            if model([1, 4]) != array("f", [14]) or not model.compute_ns:
                raise RuntimeError("bad product or missing timing")
            first = model.task_id
            if status(first)["spec"]["compute_priority"] != 8:
                raise RuntimeError("controller did not retain priority")
            with VectorIndex(device, [1, 0, 0, 1, -1, 0], dimensions=2, k=2, **options) as index:
                if index([1, 0]) != [{"index": 0, "score": 1}, {"index": 1, "score": 0}]:
                    raise RuntimeError("bad rank")
                if index.task_id == first or index.timer != ("cuda-event" if device == "gpu" else "host"):
                    raise RuntimeError("unexpected identity or timing source")
                if index.search(array("f", [-1, 0]))[0]["index"] != 2 or model([3, 2])[0] != 12:
                    raise RuntimeError("cross-session interference")
                if status(first)["compute_progress"]["input_bytes"] != "24" or model.task_id != first:
                    raise RuntimeError("matrix not reused")
                expect(ComputeError, lambda: model.set_weight(51))
                expect(ValueError, lambda: model.set_weight(101))
                first_revision = model.set_weight(25)
                second_revision = index.set_weight(75)
                if not 0 < first_revision < second_revision:
                    raise RuntimeError("unexpected share revisions")
                expect(ComputeError, lambda: model.set_weight(20, expected_revision=second_revision))
                if model.status()["allocation"]["compute_resources"][0]["utilization_percent"] != 25:
                    raise RuntimeError("overwritten weight despite stale revision")
                model.set_weight(20, expected_revision=first_revision)
                if model([1, 4])[0] != 14 or index([1, 0])[0]["index"] != 0:
                    raise RuntimeError("resident data changed after weight update")
        expect(ComputeError, lambda: model([1, 4]))
        for stream in (model, index):
            if stream.status()["state"] != "TASK_STATE_SUCCEEDED":
                raise RuntimeError("context did not release the session")
            expect(ComputeError, lambda: stream.set_weight(25))

        with patch.dict(os.environ, DREX_CONTROLLER_ADDRESS=address):
            with Linear(device, [3], inputs=1, outputs=1, executable=client[0], weight=40) as fixed:
                os.environ["DREX_CONTROLLER_ADDRESS"] = "127.0.0.1:0"
                if fixed([7])[0] != 21 or not fixed.set_weight(35) or fixed.status()["state"] != "TASK_STATE_RUNNING":
                    raise RuntimeError("session followed an unrelated environment change")

        # Both frames are larger than a Linux pipe.
        with Linear(device, [1] * 512, inputs=1, outputs=512, rows=512, **options) as large:
            block = large(array("f", range(512)))
            if len(block) != 512 * 512 or block[-1] != 511 or block[512] != 1:
                raise RuntimeError("incomplete large output")
        with Linear(device, [1] * 512, inputs=512, outputs=1, rows=512, **options) as large:
            if large(array("f", [1]) * (512 * 512)) != array("f", [512]) * 512:
                raise RuntimeError("incomplete large input")
        with VectorIndex(device, [1, 2], dimensions=2, **options) as index:
            expect(ComputeError, lambda: index([0, 0]))
        with Linear(device, [1], inputs=1, outputs=1, **options):
            pass
        with Linear(device, [1], inputs=1, outputs=1, **options) as interrupted:
            interrupted([3])
            interrupted._timeout = 1e-10
            expect(TimeoutError, lambda: interrupted([4]))
        released = status(interrupted.task_id)
        if released["state"] != "TASK_STATE_CANCELED" or "allocation" in released:
            raise RuntimeError(f"local deadline retained an active reservation: {released}")
        with Linear(device, [1], inputs=1, outputs=1, **options) as active:
            active([3])
            subprocess.check_output([*client, "cancel", active.task_id], timeout=6)
            expect(ComputeError, lambda: active([4]))
        # An absent device cannot be acquired. A deadline expiring before
        # the normal five-second acquisition must reap only the local child.
        with Linear("asic", [1], inputs=1, outputs=1, timeout=0.2, **options) as missing:
            expect(TimeoutError, lambda: missing([3]))
            expect(ComputeError, lambda: missing([4]))
        print(f"Python streams on {device}: PASS")


if __name__ == "__main__":
    run(Path(sys.argv[1]), sys.argv[2])
