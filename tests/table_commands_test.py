"""Check packaged CSV subcommands outside the source tree without SDK setup."""

import csv
import io
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / "scripts"))
from compute_pool import local_pool
from compute_scenario import request
from compute_sharing_test import Stream, read_line


def exchange(cli, work, env, args, expected):
    command = [cli[0], *args, "--batch=1", "--progress", "--queue_seconds=10"]
    with subprocess.Popen(command, cwd=work, env=env, bufsize=0, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as child:
        try:
            # Neither EOF nor another row should be necessary to consume
            # the first full block from a single fixed worker.
            subprocess.check_output([*cli, "drain", "local-cpu"], timeout=5)
            try:
                child.stdin.write(b"id,north,east\nP,1,0\n")
                hint = read_line(child.stderr).decode()
                if "drex watch " not in hint:
                    raise RuntimeError(f"missing watch hint: {hint}")
                task = hint.split()[-1]
                if request(cli, "status", task)["state"] != "TASK_STATE_PENDING":
                    raise RuntimeError("expected a task ID before placement")
            finally:
                subprocess.check_output([*cli, "resume", "local-cpu"], timeout=5)
            read_line(child.stdout)
            values = read_line(child.stdout).split(b",")
            if (values[:-1] != expected[:-1] or float(values[-1]) != expected[-1] or
                    request(cli, "status", task)["state"] != "TASK_STATE_RUNNING"):
                raise RuntimeError("first answer did not come from a live session")
            rest, log = child.communicate(b"Q,0,1\n", timeout=10)
            if child.returncode or not rest.startswith(b"Q,") or b"total rows: 2" not in log:
                raise RuntimeError("incomplete interactive session")
            if b"drex watch" in log or b"cpu  |  batches: 2  |  service:" not in log:
                raise RuntimeError(f"duplicate announcement or incorrect service total: {log}")
            if request(cli, "status", task)["state"] != "TASK_STATE_SUCCEEDED":
                raise RuntimeError("closing stdin did not release the session")
        finally:
            if child.poll() is None:
                child.kill()


def stop_queued(cli, env, args, sig):
    # A supervisor may signal only the outer command, not its CLI workers.
    with subprocess.Popen([cli[0], *args, "--batch=1", "--progress", "--queue_seconds=30"],
                          env=env, bufsize=0, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, start_new_session=True) as child:
        try:
            child.stdin.write(b"id,north,east\nP,1,0\n")
            task = read_line(child.stderr).decode().split()[-1]
            if request(cli, "status", task)["state"] != "TASK_STATE_PENDING":
                raise RuntimeError("expected a blocked worker")
            child.send_signal(sig)
            answer, error = child.communicate(timeout=5)
            if child.returncode != 130 or len(answer.splitlines()) > 1 or b"Traceback" in error:
                raise RuntimeError(f"interrupted command returned data or crashed: {answer!r}, {error!r}")
            if request(cli, "status", task)["state"] != "TASK_STATE_CANCELED":
                raise RuntimeError("signaling only the wrapper left a pending task")
        finally:
            if child.poll() is None:
                child.terminate()


def classifier(call, work, env):
    training = [sys.executable, "-B", "-S", root / "examples/centroid_model.py",
                "--label", "zone", "--features", "east", "north"]
    data = 'zone,north,east\nE,-1,2\nN,4,0\n"\u8fd1,\u90ca",0,0\nE,1,4\nN,2,0\n'

    def fit(rows):
        return subprocess.run(training, input=rows, text=True, env=env, cwd=work,
                              capture_output=True, timeout=5)

    for rows in ("zone,north,east\nX,1,1\n", data + "Y,nan,0\n", data + "Y,1e30,1e30\n",
                 data + ",0,0\n", data + "bad,0\n"):
        result = fit(rows)
        if result.returncode != 1 or result.stdout or "Traceback" in result.stderr:
            raise RuntimeError(f"incorrect training input handling: {result}")
    result = fit(data)
    if result.returncode:
        raise RuntimeError(result.stderr)
    path = Path(work, "centroids.json")
    path.write_text(result.stdout, encoding="utf-8")
    output = call("predict", path, "--id=id", "--top=2", "--batch=3",
                  "--device=cpu", "--device=sim-npu", "--try_now", "--idle_only")
    scores = list(csv.DictReader(io.StringIO(output.stdout)))
    if [(r["id"], r["output"], float(r["score"])) for r in scores] != [
            ("x,1", "\u8fd1,\u90ca", 0), ("x,1", "N", -3), ("y", "E", 9), ("y", "\u8fd1,\u90ca", 0)]:
        raise RuntimeError("nearest centers, bias or class labels changed")


def run(build):
    bank = root / "examples/headings.csv"
    model = root / "examples/rotate_points.json"
    data = 'id,north,east\n"x,1",1,0\ny,0,3\n'
    with tempfile.TemporaryDirectory() as work, local_pool(build, ["cpu", "sim-npu"], 2) as (cli, addr, _):
        env = dict(os.environ, DREX_CONTROLLER_ADDRESS=addr, PATH=work)
        env.pop("PYTHONPATH", None)
        # The only program reachable through PATH is Python, not drex.
        Path(work, "python3").symlink_to(sys.executable)

        def call(*args, expected=0):
            result = subprocess.run([cli[0].with_name("drex"), *args], cwd=work, input=data, env=env,
                                    capture_output=True, text=True, timeout=15)
            if result.returncode != expected or "Traceback" in result.stderr:
                raise RuntimeError(f"unexpected exit {result.returncode}: {result.stderr}")
            return result

        classifier(call, work, env)
        for command in ("predict", "nearest"):
            if f"drex {command}" not in call(command, "--help").stdout:
                raise RuntimeError("command help should use the public name")

        # An idle-only job must skip an occupied device even when a
        # fractional session would otherwise fit alongside the owner.
        owner = Stream(cli, "cpu", 50, "local-cpu")
        try:
            owner.send("2 3 4 5")
            owner.check(23)
            for job in (("predict", model), ("nearest", bank, "--features", "east", "north")):
                call(*job, "--device=auto", "--weight=50", "--idle_only", expected=6)
                call(*job, "--device=cpu", "--weight=50", "--try_now", "--idle_only", expected=6)
                call(*job, "--device=cpu", "--weight=50", "--try_now")
            owner.send("1 2")
            owner.check(8)
            owner.finish()
        finally:
            owner.close()

        exchange(cli, work, env, ["predict", model, "--id=id"], [b"P", b"11.0", 20.0])
        exchange(cli, work, env, ["nearest", bank, "--features", "east", "north"], [b"P", b"1", b"N", 1.0])
        subprocess.check_output([*cli, "drain", "local-cpu"], timeout=5)
        try:
            stop_queued(cli, env, ["predict", model], signal.SIGTERM)
            stop_queued(cli, env, ["nearest", bank, "--features", "east", "north"], signal.SIGHUP)
        finally:
            subprocess.check_output([*cli, "resume", "local-cpu"], timeout=5)
        plain = call("predict", model, "--id=id", "--batch=1", "--device=auto", "--burst=auto", "--scale-after=0", "--progress",
                     "--priority=3", "--min_tier=medium", "--idle_only")
        if list(csv.reader(io.StringIO(plain.stdout))) != [["id", "x", "y"], ["x,1", "11.0", "20.0"],
                                                           ["y", "10.0", "17.0"]]:
            raise RuntimeError(f"unexpected predictions: {plain.stdout}")
        task, = plain.stderr.split("tasks: ")[-1].split()
        if plain.stderr.count("drex watch " + task) != 1 or "total rows: 2" not in plain.stderr:
            raise RuntimeError("expected a single watch hint and the completed row count")
        record = request(cli, "status", task)
        if (record["placement"]["node_id"] != "local-cpu" or record["spec"]["compute_priority"] != 3
                or not record["spec"].get("compute_idle_only")):
            raise RuntimeError("unexpected auto placement or priority")

        pinned = call("predict", model, "--id=id", "--batch=2", "--shard", "--split=1:3", "--device=cpu@local-cpu",
                      "--device=sim-npu@local-sim-npu", "--try_now")
        nodes = [request(cli, "status", task)["placement"]["node_id"]
                 for task in pinned.stderr.split("tasks: ")[-1].split()]
        if pinned.stdout != plain.stdout or nodes != ["local-cpu", "local-sim-npu"]:
            raise RuntimeError("model split did not preserve placements, predictions and order")
        call("predict", model, "--device=cpu@local-sim-npu", "--try_now", expected=6)

        top = call("predict", model, "--id=id", "--device=cpu", "--device=sim-npu", "--top=1", "--progress")
        scores = csv.DictReader(io.StringIO(top.stdout))
        if [(r["id"], r["rank"], r["output"], float(r["score"])) for r in scores] != [
                ("x,1", "1", "y", 20), ("y", "1", "y", 17)]:
            raise RuntimeError(f"bias must participate in ranking before cross-shard reduction: {top.stdout}")
        top_tasks = top.stderr.split("tasks: ")[-1].split()
        if len(set(top_tasks)) != 2 or "total rows: 2" not in top.stderr:
            raise RuntimeError("incomplete ranked session tracking")
        for task in top_tasks:
            stats = request(cli, "status", task)["compute_progress"]
            if int(stats["input_bytes"]) != 4 * 3 * 33 or int(stats["completed_batches"]) != 1:
                raise RuntimeError(f"expected one resident column and a padded input batch: {stats}")

        refused = call("predict", model, "--device=asic", "--try_now", expected=6)
        if "no immediate capacity" not in refused.stderr or len(refused.stdout.splitlines()) > 1:
            raise RuntimeError("missing required hardware should not produce a result")
        env["DREX_CONTROLLER_ADDRESS"] = "127.0.0.1:0"
        optional = call("nearest", bank, "--features", "east", "north", "--device=cpu@local-cpu", "--device=sim-npu",
                        "--batch=2", "--queue_seconds=5", "--controller_address", addr, "--progress")
        if optional.stderr.count(f"--controller_address={addr}") != 2 or "total rows: 2" not in optional.stderr:
            raise RuntimeError("both shard hints must include the selected Controller")
        rows = list(csv.DictReader(io.StringIO(optional.stdout)))
        if [(r["query_id"], r["candidate_id"]) for r in rows] != [("x,1", "N"), ("y", "E")]:
            raise RuntimeError("incorrect nearest rows")
        if "sim-npu: CPU reference" not in optional.stderr or len(optional.stderr.split("tasks: ")[-1].split()) != 2:
            raise RuntimeError("reference placement must be explicit")
        if any(g.get("reserved_slots") or g.get("pending_sessions") for g in request(cli, "capacity")["groups"]):
            raise RuntimeError("table commands left reservations")
        print("packaged predict and nearest passed in a clean directory without drex or SDK on PATH")


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve())
