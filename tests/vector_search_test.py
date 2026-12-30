"""Compare repeated device queries against an independent cosine scan."""

import json
import math
from pathlib import Path
import random
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from scripts.compute_demo import endpoint_pair, service


def cosine(a, b):
    return math.fsum(x * y for x, y in zip(a, b)) / (math.hypot(*a) * math.hypot(*b))


def check(client, device, bank, queries, count, batch=1, dot=False):
    rows = len(bank)
    dim = len(bank[0])
    data = "".join(" ".join(map(str, row)) + "\n" for row in bank + queries)
    cmd = [*client, "search", device, str(rows), str(dim), str(count), "--timings", "--weight=60"]
    if dot:
        cmd.append("--metric=dot")
    if batch > 1:
        cmd.append(f"--query_batch={batch}")
    reply = subprocess.run(cmd, input=data, text=True, capture_output=True, timeout=20)
    if reply.returncode:
        raise RuntimeError(f"search exited {reply.returncode}: {reply.stderr}")
    output = [json.loads(line) for line in reply.stdout.splitlines()]
    if batch > 1:
        if any(len(group) != batch for group in output):
            raise RuntimeError("incorrect top-k group size")
        output = [matches for group in output for matches in group]
    if len(output) != len(queries):
        raise RuntimeError("wrong number of results")
    for query, matches in zip(queries, output):
        scores = [sum(x * y for x, y in zip(query, row)) if dot else cosine(query, row) for row in bank]
        expected = sorted(range(rows), key=lambda i: (-scores[i], i))[:count]
        if [m["index"] for m in matches] != expected or any(
                abs(m["score"] - scores[m["index"]]) > 2e-5 for m in matches):
            raise RuntimeError(f"wrong result {matches}, expected indices {expected}")
    timer = "cuda-event" if device == "gpu" else "host"
    groups = len(queries) // batch
    if (reply.stderr.count(f"bank_bytes={rows * dim * 4} calls_per_query=1\n") != 1 or
            reply.stderr.count(f"timer={timer}") != groups or
            reply.stderr.count(f"query_bytes={dim * batch * 4} ") != groups):
        raise RuntimeError(f"missing search timings: {reply.stderr}")
    task = re.search(r"task=(\S+) ", reply.stderr)[1]
    progress = json.loads(subprocess.check_output(
        [*client, "status", task, "--output=json"], text=True, timeout=5))["compute_progress"]
    tiles = math.ceil(rows / 512) * math.ceil(dim / 512)
    if (int(progress["completed_batches"]) != groups or
            int(progress["macs"]) != len(queries) * rows * dim or
            int(progress["slices"]) != tiles * groups or
            int(progress["input_bytes"]) != 4 * (rows + len(queries)) * dim or
            int(progress["compute_ns"]) <= 0 or progress["timer"] != timer):
        raise RuntimeError(f"inconsistent search metrics: {progress}")
    print(reply.stderr, end="")


def run(build, device):
    address, agent_address = endpoint_pair()
    target = f"--controller_address={address}"
    client = [build / "client/drex", target]
    controller = [build / "controller/drex-controller", f"--listen_address={address}"]
    agent = [build / "compute/drex-compute-agent", target, f"--device={device}",
             f"--listen_address={agent_address}", "--max_sessions=2"]
    with service(controller, b"server.started"), service(agent, b"compute.ready"):
        check(client, device, [[1, 0], [2, 0], [0, -1]], [[1, 0], [0, 1]], 3)
        check(client, device, [[1, 0], [2, 0], [0, -1], [0, 0]],
              [[5, 0], [0, 1], [0, 0], [-3, 4]], 4, batch=2, dot=True)
        rng = random.Random(83)
        bank = [[rng.randint(-3, 3) for _ in range(768)] for _ in range(515)]
        check(client, device, bank, [bank[-1], bank[0], bank[511]], 5)
        check(client, device, bank, [bank[-1], bank[0], bank[511]], 5, batch=3, dot=True)
        check(client, device, bank, [bank[(i * 111) % 515] for i in range(32)], 5, batch=16)
        check(client, device, [[1, 0], [2, 0], [0, -1]], [[1, 0], [0, 1], [0, -1]], 3, batch=3)
        check(client, device, [[1] * 4096, [-1] * 4096], [[-2] * 4096], 1)
        check(client, device, [[1] * 4096, [-1] * 4096], [[v] * 4096 for v in (1, -1)], 1, batch=2)
        for layout, values in [("1 2 1", "0 0 1 1"), ("1 2 1", "1 1 0 0"),
                               ("1 2 1 --metric=invalid", "1 2 3 4"),
                               ("1 2 1", "1 2 3"), ("1 2 2", "1 2 3 4"), ("2048 768 2", ""),
                               ("1 2 1 --query_batch=2", "1 2 3 4 0 0"),
                               ("1 2 1 --query_batch=2", "1 2 3 4 5"),
                               ("1 2 1 --query_batch=33", "1 2 3 4"),
                               ("1 2 1 --query_batch=0", "1 2 3 4"),
                               ("1330 768 2 --query_batch=32", "")]:
            result = subprocess.run([*client, "search", device, *layout.split()], input=values,
                                    capture_output=True, timeout=8, text=True)
            if result.returncode != 2 or result.stdout:
                raise RuntimeError(f"accepted invalid query: {result}")


if __name__ == "__main__":
    run(Path(sys.argv[1]), sys.argv[2])
