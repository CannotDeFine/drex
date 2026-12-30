"""Exercise compute recovery with separate CLI, Controller and Agent processes."""

import contextlib
import json
from pathlib import Path
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from scripts.compute_demo import endpoint_pair, service


def wait_until(predicate, description, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(0.1)
    raise RuntimeError(f"timed out waiting for {description}")


def run(build):
    address, agent_address = endpoint_pair()
    target = f"--controller_address={address}"
    client = [build / "client/drex", target]
    controller = [build / "controller/drex-controller", f"--listen_address={address}"]
    agent = [build / "compute/drex-compute-agent", target, "--device=cpu",
             "--node_id=recovery", f"--listen_address={agent_address}"]

    def query(*args):
        return json.loads(subprocess.check_output(
            [*client, *args, "--output=json"], text=True, timeout=5))

    def compute():
        output = subprocess.check_output([*client, "compute", "cpu"], text=True, timeout=12)
        task = query("status", output.split()[0])
        if task["state"] != "TASK_STATE_SUCCEEDED" or "allocation" in task:
            raise RuntimeError(f"session was not released: {task}")
        return task["placement"]["allocation_id"]

    with contextlib.ExitStack() as agent_stack:
        with service(controller, b"server.started"):
            # No Agent yet. Kill only our own waiting client, before its
            # destructor can send CancelTask. The Controller must reap it.
            with subprocess.Popen([*client, "compute", "cpu"]) as waiting:
                try:
                    wait_until(lambda: query("tasks").get("tasks"), "submission", 4)
                    queued = query("tasks")["tasks"][0]
                    if queued["state"] != "TASK_STATE_PENDING":
                        raise RuntimeError("expected an unallocated compute session")
                finally:
                    waiting.kill()
                    waiting.wait(timeout=3)
            task_id = queued["spec"]["task_id"]
            # A second, live client is also waiting when the Agent joins.
            # Its matching retry must win even inside the abandoned client's
            # five-second acquisition window.
            with subprocess.Popen([*client, "compute", "cpu"], stdout=subprocess.PIPE, text=True) as active:
                try:
                    wait_until(lambda: len(query("tasks").get("tasks", [])) == 2, "second submission", 3)
                    agent_stack.enter_context(service(agent, b"compute.ready"))
                    output, _ = active.communicate(timeout=10)
                    if active.returncode != 0:
                        raise RuntimeError("live client could not acquire the available slot")
                    original = query("status", output.split()[0])["placement"]["allocation_id"]
                finally:
                    if active.poll() is None:
                        active.kill()
            wait_until(lambda: query("status", task_id)["state"] == "TASK_STATE_EXPIRED",
                       "abandoned acquisition to expire", 10)
            if "placement" in query("status", task_id):
                raise RuntimeError("abandoned task received a compute slot")

        # Keep the exact same Agent and its last allocation tombstone.
        with service(controller, b"server.started"):
            wait_until(lambda: query("nodes").get("nodes"), "Agent re-registration", 15)
            fresh = compute()
            if original == fresh:
                raise RuntimeError("Controller reused a pre-restart allocation ID")


if __name__ == "__main__":
    run(Path(sys.argv[1]))
