"""A long active measurement must stop at a batch boundary, not at phase end."""

from pathlib import Path
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from compute_pool import local_pool
from compute_scenario import request


def active(client, process):
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline and process.poll() is None:
        tasks = request(client, "sessions").get("tasks", [])
        if len(tasks) == 2 and all(int(t.get("compute_progress", {}).get("completed_batches", 0)) >= 2 for t in tasks):
            return next(t["spec"]["task_id"] for t in tasks
                        if t["allocation"]["compute_resources"][0]["utilization_percent"] == 25)
        time.sleep(0.025)
    raise RuntimeError("measurement did not start")


def stop(client, interrupt):
    with subprocess.Popen([client[0], "probe", "local-cpu", client[1], "--fairness",
                           "--seconds=30", "--steps=1", "--output=json"],
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, start_new_session=True) as process:
        try:
            background = active(client, process)
            if interrupt:
                process.terminate()
            else:
                request(client, "cancel", background)
            output, error = process.communicate(timeout=10)
            if output or process.returncode != (130 if interrupt else 1):
                raise RuntimeError(f"incorrect exit or partial report: {process.returncode} {error}")
            if request(client, "sessions").get("tasks"):
                raise RuntimeError("measurement left a live session")
        finally:
            if process.poll() is None:
                process.terminate()


if __name__ == "__main__":
    with local_pool(Path(sys.argv[1]), ["cpu"], 2) as (cli, _, _):
        stop(cli, True)
        stop(cli, False)
