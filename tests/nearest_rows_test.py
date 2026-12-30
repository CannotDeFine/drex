"""End-to-end CSV search with local IDs, ties, a partial batch and bad rows."""

import csv
import io
import math
import os
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(root / name) for name in ("scripts", "python", "examples")]
from compute_pool import local_pool
from compute_scenario import request
from nearest_rows import match


def run(build, devices):
    for text in ("id,x\na,1\na,2\n", "id,x\na,1e-50\n", "id,x\n,2\n"):
        try:
            match(io.StringIO(text), io.StringIO("id,x\n"), io.StringIO(), ["cpu"], ["x"],
                  executable="not-used")
        except ValueError as error:
            if "candidate" not in str(error):
                raise
        else:
            raise RuntimeError("invalid candidate accepted")
    examples = root / "examples"
    base = [sys.executable, "-B", examples / "nearest_rows.py", examples / "headings.csv",
            "--features", "east", "north", "-k", "3"]
    weights = [1] * (len(devices) - 1) + [3]
    split = ":".join(map(str, weights))
    group = base + [f"--device={device}" for device in devices] + ["--split", split, "--batch=3"]
    source = "note,north,id,east\n"
    directions = [(0, 2, "N NE NW"), (3, 0, "E NE SE"), (-4, 0, "W SW NW"), (0, -1, "S SE SW")]
    for i in range(7):
        east, north, _ = directions[i % 4]
        source += f'not-a-number,{north},"example,{i}",{east}\n'

    with local_pool(build, devices, 1) as (client, address, _):
        env = dict(os.environ, DREX_CONTROLLER_ADDRESS=address, PYTHONPATH=str(root / "python"),
                   PATH=str(client[0].parent) + os.pathsep + os.environ["PATH"])

        def call(command, data, error=None):
            result = subprocess.run(command, input=data, text=True, capture_output=True, env=env, timeout=25)
            if error:
                if not result.returncode or error not in result.stderr or "Traceback" in result.stderr:
                    raise RuntimeError(f"expected clean failure: {error}, got {result.stderr}")
            elif result.returncode or "tasks: " not in result.stderr:
                raise RuntimeError(result.stderr)
            if any(g.get("reserved_slots") or g.get("pending_sessions") for g in request(client, "capacity")["groups"]):
                raise RuntimeError("leaked capacity or queue demand")
            return result

        for command, count, batches, padded in [(base, 1, 7, 7), (group, len(devices), 3, 9)]:
            result = call(command, source)
            ids = result.stderr.split("tasks: ")[-1].split()
            if len(set(ids)) != count:
                raise RuntimeError(f"expected {count} shards: {ids}")
            stats = [request(client, "status", task)["compute_progress"] for task in ids]
            if (any(int(row["completed_batches"]) != batches for row in stats)
                    or sum(int(row["input_bytes"]) for row in stats) != 8 * (8 + count * padded)):
                raise RuntimeError("incorrect candidate/query byte counts")
            reader = csv.DictReader(io.StringIO(result.stdout))
            rows = list(reader)
            if len(rows) != 21:
                raise RuntimeError("expected seven results of three matches each")
            for i, row in enumerate(rows):
                query, rank = divmod(i, 3)
                expected = directions[query % 4][2].split()[rank]
                if (row["query_id"] != f"example,{query}" or int(row["rank"]) != rank + 1
                        or row["candidate_id"] != expected or
                        not math.isclose(float(row["cosine"]), 1 if rank == 0 else math.sqrt(0.5), abs_tol=1e-6)):
                    raise RuntimeError(f"incorrect match {row}")
        result = call(group + ["--metric=dot"], "id,east,north\nx,3,0\ny,0,0\n")
        dot = list(csv.DictReader(io.StringIO(result.stdout)))
        if [(r["candidate_id"], float(r["dot"])) for r in dot] != [
                ("NE", 3), ("E", 3), ("SE", 3), ("N", 0), ("NE", 0), ("E", 0)]:
            raise RuntimeError("wrong order or normalization in sharded dot ranking")
        empty = call(group, "id,east,north\n")
        if "tasks: none" not in empty.stderr or len(empty.stdout.splitlines()) != 1:
            raise RuntimeError("empty query set should require no task")
        for bad, reason in [("0", "nonzero"), ("nan", "finite"), ("unparsed", "non-numeric")]:
            call(group, source + f"unused,0,invalid,{bad}\n", reason)
        call(base + ["--split=1:2"], source, "multiple devices")
        print(f"{devices}: 21 ranked matches, original IDs, ties, tail, accounting and cleanup verified")


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve(), sys.argv[2:])
