"""Short renewable leases: keep active work, reclaim abandoned sessions."""

import contextlib
import json
from pathlib import Path
import subprocess
import sys
import time

from compute_sharing_test import Stream
from scripts.compute_demo import endpoint_pair, service


def run(build, device):
    address, agent_address = endpoint_pair()
    target = f"--controller_address={address}"
    client = [build / "client/drex", target]
    controller = [build / "controller/drex-controller", f"--listen_address={address}"]
    agent = [build / "compute/drex-compute-agent", target, f"--device={device}",
             "--node_id=refresh", f"--listen_address={agent_address}", "--max_sessions=2"]

    def status(stream):
        return json.loads(subprocess.check_output(
            [*client, "status", stream.task, "--output=json"], timeout=5))

    with contextlib.ExitStack() as stack:
        stack.enter_context(service(controller, b"server.started"))
        stack.enter_context(service(agent, b"compute.ready"))

        def start(weight):
            stream = Stream(client, device, weight, "refresh", "--renew_seconds=3")
            stack.callback(stream.close)
            stream.send("2 3 1 4")
            stream.check(14)
            return stream

        active = start(50)
        idle = start(50)
        original = status(active)["allocation"]
        deadline = time.monotonic() + 4.5
        i = 0
        while time.monotonic() < deadline:
            time.sleep(0.45)
            i += 1
            active.send(f"2 {i}")
            active.check(4 + 3 * i)
            status(idle)  # Observation must not extend the idle session.
        current = status(active)["allocation"]
        if (original["allocation_id"] != current["allocation_id"]
                or original["lease"]["generation"] != current["lease"]["generation"]
                or int(current["lease"]["expires_at_unix_ms"]) <= int(original["lease"]["expires_at_unix_ms"])):
            raise RuntimeError("refresh must preserve ownership and advance the deadline")

        cutoff = time.monotonic() + 3
        while status(idle)["state"] != "TASK_STATE_EXPIRED":
            if time.monotonic() >= cutoff:
                raise RuntimeError("an idle client retained its slot")
            time.sleep(0.1)
        idle.send("2 2")
        idle.finish(success=False)
        if int(status(idle)["compute_progress"]["completed_batches"]) != 1:
            raise RuntimeError("expired session accepted new work")
        fresh = start(50)
        fresh.finish()
        active.finish()
        for stream in (fresh, active):
            if status(stream)["state"] != "TASK_STATE_SUCCEEDED":
                raise RuntimeError("failed to close a refreshed session")
        for value in ("1", "61"):
            invalid = subprocess.run([*client, "compute", device, f"--renew_seconds={value}"],
                                     capture_output=True, timeout=5)
            if invalid.returncode != 2:
                raise RuntimeError(f"bad renewal interval not rejected as a usage error: {invalid}")


if __name__ == "__main__":
    run(Path(sys.argv[1]), sys.argv[2])
