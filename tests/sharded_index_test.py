"""One exact search across independent Agents, with release and failure checks."""

from array import array
import json
import math
from pathlib import Path
import random
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(root / "python"), str(root / "scripts")]
from compute_pool import local_pool
from drex import ComputeError, NoCapacity, ShardedVectorIndex, VectorIndex, max_index_rows
from drex._sharded import _partition
from python_compute_test import expect
from vector_search_test import cosine


def check_partitions():
    for count in range(2, 7):
        for rows in range(count, 11 * count + 1):
            expected = tuple((i + 1) * rows // count - i * rows // count for i in range(count))
            if _partition(rows, 11, count, None) != expected:
                raise RuntimeError("default boundaries changed")
            weights = [1, 10000, 55, 1, 8, 900][:count]
            sizes = _partition(rows, 11, count, weights)
            if len(sizes) != count or sum(sizes) != rows or not 1 <= min(sizes) <= max(sizes) <= 11:
                raise RuntimeError(f"invalid partition: {rows}, {weights}, {sizes}")
    if (_partition(1280, 1360, 2, (1, 3)) != (320, 960)
            or _partition(25, 10, 3, (1, 2, 100)) != (5, 10, 10)
            or _partition(18, 10, 4, (1, 10000, 100, 300)) != (1, 10, 1, 6)):
        raise RuntimeError("weighted partition did not redistribute excess rows")
    for bad in (1, "12", [1], [1, 2, 3], [0, 1], [1, False], [1.5, 1], [1, 10001]):
        expect(ValueError, lambda: ShardedVectorIndex(["cpu", "gpu"], [1, 2], dimensions=1, shard_weights=bad))


def check_oracle(devices, options):
    rng = random.Random(68435)
    width = options["dimensions"]
    bank = [array("f", (rng.randint(-7, 7) for _ in range(width))) for _ in range(517)]
    data = array("f", (x for row in bank for x in row))
    with ShardedVectorIndex(devices, data, **options) as index:
        for _ in range(3):
            query = array("f", (rng.randint(-7, 7) for _ in range(width)))
            scores = [cosine(query, row) for row in bank]
            expected = sorted(range(len(scores)), key=lambda i: (-scores[i], i))[:options["k"]]
            result = index(query)
            if [match["index"] for match in result] != expected or any(
                    not math.isclose(match["score"], scores[match["index"]], abs_tol=2e-5) for match in result):
                raise RuntimeError(f"merged scores disagree with local oracle: {result}")
    print(f"3 random queries across {len(devices)} partitions agree with local cosine", flush=True)


def run(build, devices):
    check_partitions()
    width = 768
    rows = max_index_rows(width) + 1
    if rows != 1361:
        raise RuntimeError("incorrect session layout")
    a = array("f", [1, 0] + [0] * (width - 2))
    b = array("f", [0, 1] + [0] * (width - 2))
    bank = b * rows
    hits = [0, 619, 680, 999, 1360]
    for i in hits:
        bank[i * width:(i + 1) * width] = a
    expect(ValueError, lambda: VectorIndex("cpu", bank, dimensions=width))
    expect(ValueError, lambda: ShardedVectorIndex(devices, a, dimensions=width))
    expect(ValueError, lambda: ShardedVectorIndex("cpu", bank, dimensions=width))

    with local_pool(build, devices, 1) as (client, address, _):
        options = dict(controller=address, executable=client[0], dimensions=width, k=4)
        def status(task):
            return json.loads(subprocess.check_output([*client, "status", task, "--output=json"], timeout=6))

        # Two exclusive requests for a single physical slot. A failed
        # second preparation must also close the first prepared index.
        rejected = ShardedVectorIndex([devices[0]] * 2, a * 4, prepare=True, try_now=True, **options)
        expect(NoCapacity, rejected.__enter__)
        if rejected.shards[0].status()["state"] != "TASK_STATE_SUCCEEDED":
            raise RuntimeError("peer retained its lease after a rejected join")
        if any(shard._child.poll() is None for shard in rejected.shards):
            raise RuntimeError("left an open client after preparation failure")

        with ShardedVectorIndex(devices, bank, **options) as index:
            expect(ValueError, lambda: index([1]))
            if index(a) != [{"index": i, "score": 1} for i in hits[:4]]:
                raise RuntimeError("cross-shard scores or tie order incorrect")
            if index.search(b) != [{"index": i, "score": 1} for i in range(1, 5)]:
                raise RuntimeError("reused index returned stale data")
            ids = [s.task_id for s in index.shards]
            if len(set(ids)) != len(devices):
                raise RuntimeError("duplicate shard task")
            for device, shard in zip(devices, index.shards):
                timer = "cuda-event" if device == "gpu" else "host"
                if shard.timer != timer:
                    raise RuntimeError(f"{device}: unexpected timer")
        expect(ComputeError, lambda: index(a))
        tasks = list(map(status, ids))
        if any(t["state"] != "TASK_STATE_SUCCEEDED" or "allocation" in t for t in tasks):
            raise RuntimeError("shard not released")
        sent = sum(int(t["compute_progress"]["input_bytes"]) for t in tasks)
        if sent != (rows + 2 * len(devices)) * width * 4:
            raise RuntimeError("bank not uploaded exactly once")
        print(f"{devices}: {rows}x{width} bank; 2 queries; sent {sent} bytes; released", flush=True)
        check_oracle(devices, dict(options, shard_weights=list(range(1, len(devices) + 1))))

        # Every query is merged independently. The final partial batch
        # repeats its last vector on the wire, not in the result stream.
        weights = [1] * (len(devices) - 1) + [10000]
        with ShardedVectorIndex(devices, bank, query_batch=16, prepare=True, shard_weights=weights, **options) as index:
            if index.shard_rows[-1] != max_index_rows(width, query_batch=16) or sum(index.shard_rows) != rows:
                raise RuntimeError(f"unexpected capped split: {index.shard_rows}")
            if not all(shard.task_id and not shard.compute_ns for shard in index.shards):
                raise RuntimeError("initial group preparation did not establish all tasks")
            sequence = [a, b] * 9 + [a]
            groups = list(index.search_many(iter(sequence)))
            if len(groups) != len(sequence):
                raise RuntimeError("lost queries or returned padded matches")
            for i, group in enumerate(groups):
                expected = hits[:4] if i % 2 == 0 else [1, 2, 3, 4]
                if [m["index"] for m in group] != expected:
                    raise RuntimeError("batched order or cross-shard ties incorrect")
            stats = [shard.status()["compute_progress"] for shard in index.shards]
            if (any(int(s["completed_batches"]) != 2 for s in stats) or
                    any(int(s["input_bytes"]) != 4 * width * (size + 32)
                        for s, size in zip(stats, index.shard_rows))):
                raise RuntimeError("incorrect sharded query accounting")

        # Fewer rows than k on each shard. The second request must not be
        # answered from a subset after a remote session is canceled.
        with ShardedVectorIndex(devices, a * len(devices), dimensions=width, k=len(devices), query_batch=2,
                                controller=address, executable=client[0]) as split:
            if [m["index"] for m in split(a)] != list(range(len(devices))):
                raise RuntimeError("tiny shard result count")
            subprocess.check_output([*client, "cancel", split.shards[-1].task_id], timeout=6)
            expect(ComputeError, lambda: next(split.search_many([a, b])))
            expect(ComputeError, lambda: split(a))
        for shard in split.shards:
            if "allocation" in status(shard.task_id):
                raise RuntimeError("healthy shard still reserved after peer failure")
        print("cancel: no partial result, healthy shards released", flush=True)


if __name__ == "__main__":
    run(Path(sys.argv[1]), sys.argv[2:])
