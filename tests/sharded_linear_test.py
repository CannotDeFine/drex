"""Collaborative FP32 transforms; no incomplete or silently repeated result."""

from array import array
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(root / "python"), str(root / "scripts")]
from compute_pool import local_pool
from compute_scenario import request
from drex import ComputeError, NoCapacity, ShardedLinear
from python_compute_test import expect


def verify(devices, options, inputs, outputs, grid, shapes=None):
    # Endpoints and interior features exercise every reduction boundary.
    matrix = array("f", [0]) * (inputs * outputs)
    for j in range(outputs):
        matrix[j] = 1
        matrix[(inputs - 1) * outputs + j] = -2
        matrix[(1 + (j * 37) % (inputs - 2)) * outputs + j] = 3
    rows = [array("f", (i - (k * 47 % 101) for k in range(inputs))) for i in range(11)]
    with ShardedLinear(devices, matrix, inputs=inputs, outputs=outputs, rows=5, **options) as layer:
        if shapes is not None and layer.shard_shapes != shapes:
            raise RuntimeError(f"incorrect model partitions: {layer.shard_shapes}")
        if layer.grid != grid or list(layer.map_rows([])) or any(s.task_id for s in layer.shards):
            raise RuntimeError("wrong grid or eager allocation")
        matrix[0] = -100
        expect(ValueError, lambda: layer([0]))
        result = list(layer.map_rows(rows))
        if len(result) != len(rows):
            raise RuntimeError("partial final block missing or exposed")
        for row, scores in zip(rows, result):
            expected = array("f", (row[0] - 2 * row[-1] + 3 * row[1 + (j * 37) % (inputs - 2)]
                                   for j in range(outputs)))
            if scores != expected:
                raise RuntimeError("incorrect output or reduction order")
    for (k, n), shard in zip(layer.shard_shapes, layer.shards):
        task = shard.status()
        counters = task["compute_progress"]
        if (task["state"] != "TASK_STATE_SUCCEEDED" or "allocation" in task
                or int(counters["macs"]) != k * n * 15
                or int(counters["completed_batches"]) != 3 or int(counters["input_bytes"]) != 4 * k * (n + 15)
                or counters["timer"] != ("cuda-event" if shard.device == "gpu" else "host")):
            raise RuntimeError(f"bad accounting: {shard.device}, {counters}")
    expect(ComputeError, lambda: layer(rows[0]))
    print(f"{inputs}x{outputs}, {layer.shard_shapes}: ordered results, traffic and release OK", flush=True)


def run(build, devices):
    pair = devices[:2]
    for inputs, outputs in [(513, 513), (1, 1), (0, 2), (1025, 1)]:
        expect(ValueError, lambda: ShardedLinear(pair, [], inputs=inputs, outputs=outputs))
    expect(ValueError, lambda: ShardedLinear(pair, [1, 2, 3, 4], inputs=2, outputs=2, steps=2))
    with local_pool(build, devices, 2) as (client, addr, _):
        options = dict(executable=client[0], controller=addr, try_now=True, weight=50)
        verify(pair, options, 769, 17, (2, 1))
        verify(pair, options, 33, 1021, (1, 2))
        verify(pair, dict(options, shard_weights=(1, 3)), 768, 17, (2, 1), ((256, 17), (512, 17)))
        verify(pair, dict(options, shard_weights=(3, 1)), 33, 640, (1, 2), ((33, 480), (33, 160)))
        verify(devices[:4], dict(options, shard_weights=(1, 3, 3, 1)), 640, 640, (2, 2),
               ((160, 320), (480, 320), (480, 320), (160, 320)))
        verify(devices[:4], options, 513, 515, (2, 2))
        six = devices if len(devices) == 6 else [*devices, devices[0]]
        verify(six, options, 1025, 901, (3, 2))

        # Finite inputs may overflow within a tile, when two finite parts
        # are rounded back to FP32, or with opposing infinite partials.
        for inputs, outputs, weights, rows in (
                (1, 2, [3e38, 1], [[1], [2]]),
                (2, 1, [2e38, 2e38], [[0, 1], [1, 1]]),
                (2, 1, [3e38, -3e38], [[0, 1], [2, 2]])):
            with ShardedLinear(pair, weights, inputs=inputs, outputs=outputs, rows=2, **options) as layer:
                expect(ComputeError, lambda: next(layer.map_rows(rows)))
                expect(ComputeError, lambda: next(layer.map_rows(rows)))

        def model(names):
            return ShardedLinear(names, [1, 2, 3, 4], inputs=2, outputs=2, **options)

        with model([pair[0], "asic"]) as blocked:
            expect(NoCapacity, lambda: blocked([1, 2]))
            expect(ComputeError, lambda: blocked([1, 2]))
        with model(pair) as layer:
            if layer([1, 2]) != array("f", [7, 10]):
                raise RuntimeError("wrong product before peer failure")
            subprocess.check_output([*client, "cancel", layer.shards[1].task_id], timeout=6)
            expect(ComputeError, lambda: layer([3, 4]))
            expect(ComputeError, lambda: layer([3, 4]))
        if any(g.get("reserved_slots") or g.get("pending_sessions") for g in request(client, "capacity")["groups"]):
            raise RuntimeError("failed model did not close its peers")


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve(), sys.argv[2:])
