"""Exercise the CSV example on a private Controller with real CLI workers."""

import csv
import io
import os
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(root / "scripts"), str(root / "python"), str(root / "examples")]
from batch_predict import predict
from compute_pool import local_pool
from compute_scenario import request
from drex import Linear


def check_classifier(client, address, devices):
    width, classes = 31, 1025
    model = dict(features=[f"f{i}" for i in range(width)], outputs=[f"label,{i}" for i in range(classes)],
                 weights=[[(i * 77 + j * 37 + i * j * 3) % 31 - 15 for j in range(classes)] for i in range(width)],
                 bias=[j % 59 - 29 for j in range(classes)])
    source = io.StringIO()
    writer = csv.writer(source)
    writer.writerow(model["features"])
    expected = []
    for i in range(19):
        row = [(i * 13 + j * 7 + i * j * 11) % 29 - 14 if i % 11 else 0 for j in range(width)]
        writer.writerow(row)
        scores = [model["bias"][j] + sum(a * w[j] for a, w in zip(row, model["weights"])) for j in range(classes)]
        for rank, j in enumerate(sorted(range(classes), key=lambda j: (-scores[j], j))[:7], 1):
            expected.append((i + 1, rank, model["outputs"][j], scores[j]))
    source.seek(0)
    output = io.StringIO()
    weights = list(range(1, len(devices) + 1))
    ids = predict(model, source, output, devices, top=7, batch=17, split=weights,
                  controller=address, executable=client[0], try_now=True)
    actual = [(int(r["row"]), int(r["rank"]), r["output"], float(r["score"]))
              for r in csv.DictReader(io.StringIO(output.getvalue()))]
    if actual != expected or len(set(ids)) != len(devices):
        raise RuntimeError("wrong global ranking, output names or padding")
    start = 0
    for i, task in enumerate(ids):
        end = sum(weights[:i + 1]) * classes // sum(weights)
        record = request(client, "status", task)
        stats = record["compute_progress"]
        if ("allocation" in record or record["state"] != "TASK_STATE_SUCCEEDED"
                or int(stats["completed_batches"]) != 2
                or int(stats["macs"]) != (width + 1) * (end - start) * 34
                or int(stats["input_bytes"]) != 4 * (width + 1) * (end - start + 34)):
            raise RuntimeError(f"wrong classifier shard traffic or release: {stats}")
        start = end
    print(f"{classes} outputs across {len(ids)} devices: top-7, ties, bias, tail and release verified")


def run(build, devices):
    example = root / "examples"
    cmd = [sys.executable, "-B", "-W", "error::ResourceWarning", example / "batch_predict.py",
           example / "rotate_points.json", "--id", "point", "--batch=33"]
    fixed = cmd + [f"--device={device}" for device in devices]
    header = "point,north,local_note,east\n"
    data = header + "".join(f'"id,{i}",{-i},unused,{i * 2}\n' for i in range(1061))
    with local_pool(build, devices, 2) as (client, address, _):
        check_classifier(client, address, devices)
        env = dict(os.environ, DREX_CONTROLLER_ADDRESS=address, PYTHONPATH=str(root / "python"),
                   PATH=str(client[0].parent) + os.pathsep + os.environ["PATH"])

        def invoke(text, command=fixed, reserved=0):
            result = subprocess.run(command, input=text, capture_output=True, text=True, env=env, timeout=35)
            groups = request(client, "capacity")["groups"]
            if (len(groups) != len(devices) or sum(int(g.get("reserved_slots", 0)) for g in groups) != reserved
                    or any(g.get("pending_sessions") for g in groups)):
                raise RuntimeError(f"leaked reservation after prediction: {groups}")
            return result

        result = invoke(data)
        if result.returncode or "tasks: " not in result.stderr:
            raise RuntimeError(result.stderr)
        rows = list(csv.reader(io.StringIO(result.stdout)))
        if len(rows) != 1062 or rows[0] != ["point", "x", "y"]:
            raise RuntimeError("incorrect CSV shape")
        for i, (name, x, y) in enumerate(rows[1:]):
            if name != f"id,{i}" or float(x) != 10 - i or float(y) != 20 - i * 2:
                raise RuntimeError(f"wrong prediction at {i}")
        ids = result.stderr.split("tasks: ")[-1].split()
        if len(set(ids)) != len(devices):
            raise RuntimeError(f"expected work on each requested device: {ids}")
        batches = 0
        for task in ids:
            status = request(client, "status", task)
            stats = status["compute_progress"]
            count = int(stats["completed_batches"])
            if count <= 0 or int(stats["input_bytes"]) != 16 + 33 * 8 * count:
                raise RuntimeError("unexpected bytes: only weights and two FP32 features should be sent")
            batches += count
        if batches != 33:
            raise RuntimeError("unexpected batch count")
        extra = devices[1]
        ranked = invoke(data, cmd + ["--top=2", "--batch=16", "--device=cpu", f"--device={extra}", "--split=1:1"])
        hits = list(csv.DictReader(io.StringIO(ranked.stdout)))
        if ranked.returncode or len(hits) != 2 * 1061:
            raise RuntimeError(f"incomplete ranked output: {ranked.stderr}")
        for i, (name, x, y) in enumerate(rows[1:]):
            expected = sorted([("x", float(x)), ("y", float(y))], key=lambda item: -item[1])
            for j, (label, value) in enumerate(expected):
                hit = hits[2 * i + j]
                if (hit["point"] != name or int(hit["rank"]) != j + 1 or hit["output"] != label
                        or float(hit["score"]) != value):
                    raise RuntimeError(f"incorrect label, tie, bias or score at {i}: {hit}")
        partition = cmd + ["--shard", "--device=cpu", f"--device={extra}", "--progress"]
        split = invoke(data, partition)
        if (split.returncode or split.stdout != result.stdout or "total rows: 1061" not in split.stderr
                or split.stderr.count("drex watch ") != 2):
            raise RuntimeError(f"sharded prediction changed output or progress: {split.stderr}")
        workers = split.stderr.split("tasks: ")[-1].split()
        if len(set(workers)) != 2:
            raise RuntimeError(f"incomplete model: {workers}")
        for task in workers:
            stats = request(client, "status", task)["compute_progress"]
            if int(stats["input_bytes"]) != 8 + 8 * 33 * 33 or int(stats["completed_batches"]) != 33:
                raise RuntimeError(f"expected a 2x1 weight tile and all input rows: {stats}")
        for args in (cmd + ["--shard"], partition + ["--burst=auto"], cmd + ["--split=2:1"],
                     cmd + ["--top=1"], cmd + ["--top=3", "--batch=1"], cmd + ["--top=0", "--batch=1"],
                     cmd + ["--top=1", "--batch=1", "--burst=auto"],
                     partition + ["--split=0:1"], partition + ["--split=1:2:3"], partition + ["--split=2:x"]):
            invalid = invoke(data, args)
            if not invalid.returncode or invalid.stdout or "Traceback" in invalid.stderr:
                raise RuntimeError(f"accepted incompatible shard controls: {invalid.stderr}")
        for target, occupied in ((extra, False), (extra, True), ("auto", False), ("auto", True)):
            burst = cmd + [f"--burst={target}", "--scale-after=0", "--priority=2"]
            if occupied:
                with Linear(extra, [1], inputs=1, outputs=1, prepare=True,
                            controller=address, executable=client[0]) as holder:
                    elastic = invoke(data, burst, reserved=1)
                    if holder([7])[0] != 7:
                        raise RuntimeError("prediction interrupted an occupied device")
            else:
                elastic = invoke(data, burst)
            if elastic.returncode or elastic.stdout != result.stdout:
                raise RuntimeError(f"burst changed prediction output: {elastic.stderr}")
            temporary = elastic.stderr.split("tasks: ")[-1].split()
            records = [request(client, "status", task) for task in temporary]
            placement = {record["placement"]["node_id"] for record in records}
            eligible = not occupied and (target != "auto" or not extra.startswith("sim-"))
            expected = {"local-cpu", f"local-{extra}"} if eligible else {"local-cpu"}
            if (placement != expected or len(records) != len(expected)
                    or any(record["spec"]["compute_priority"] != 2 for record in records)
                    or sum(int(r["compute_progress"]["completed_batches"]) for r in records) != 33):
                raise RuntimeError(f"missing task attribution or wrong burst placement: {temporary}, {placement}")
            print(f"optional {target}, occupied={occupied}: {sorted(placement)}, all 1061 predictions unchanged")
        invalid_burst = invoke(data, cmd + ["--burst=auto", "--burst=cpu"])
        if not invalid_burst.returncode or "cannot be combined" not in invalid_burst.stderr:
            raise RuntimeError("ambiguous burst options accepted")
        for invalid, reason in [(data + "broken,NaN,ignored,1\n", "line 1063"),
                                ("point,north,north,east\n", "unique"),
                                ("point,north\n", "missing")]:
            bad = invoke(invalid)
            if bad.returncode == 0 or reason not in bad.stderr or "Traceback" in bad.stderr:
                raise RuntimeError(f"expected clean rejection: {bad.stderr}")
        print(f"1061 predictions, {batches} batches on {devices}, checked order, byte counts and release")


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve(), sys.argv[2:])
