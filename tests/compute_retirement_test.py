"""An orderly compute Agent exit closes reservations and allows immediate restart."""

import contextlib
import json
from pathlib import Path
import signal
import subprocess
import sys

from compute_sharing_test import Stream
from scripts.compute_demo import endpoint_pair, service


def run(build, device):
    address, agent_address = endpoint_pair()
    target = f"--controller_address={address}"
    client = [build / "client/drex", target]
    controller = [build / "controller/drex-controller", f"--listen_address={address}"]
    agent = [build / "compute/drex-compute-agent", target, f"--device={device}",
             "--node_id=retiring", f"--listen_address={agent_address}", "--max_sessions=2"]

    def query(*args):
        return json.loads(subprocess.check_output([*client, *args, "--output=json"], timeout=5))

    def start(stack):
        stream = Stream(client, device, 50, "retiring", "--try_now")
        stack.callback(stream.close)
        stream.send("2 3 1 4")
        stream.check(14)
        return stream

    with service(controller, b"server.started"):
        with service(agent, b"compute.ready"):
            original = query("nodes")["nodes"][0]["agent_instance_id"]
        summary, = query("capacity")["groups"]
        if int(summary.get("ready_medium", 0)) or summary.get("max_available_weight"):
            raise RuntimeError(f"retired Agent advertises free capacity: {summary}")
        result = subprocess.run([*client, "compute", device, "--try_now"],
                                capture_output=True, timeout=8)
        if result.returncode != 6:
            raise RuntimeError(f"retired Agent must reject new sessions: {result.stderr}")

        with contextlib.ExitStack() as streams:
            with service(agent, b"compute.ready") as current:
                first = start(streams)
                second = start(streams)
                instance = query("nodes")["nodes"][0]["agent_instance_id"]
                if original == instance:
                    raise RuntimeError("restarted Agent must have a fresh identity")
                current.send_signal(signal.SIGTERM)
                if current.wait(timeout=5) != 0:
                    raise RuntimeError("SIGTERM should stop the Agent cleanly")
            for stream in (first, second):
                task = query("status", stream.task)
                if (task["state"] != "TASK_STATE_FAILED" or "allocation" in task
                        or int(task["compute_progress"]["completed_batches"]) != 1):
                    raise RuntimeError(f"interrupted work must fail without losing progress: {task}")
            with service(agent, b"compute.ready"):
                replacement = start(streams)
                for stream in (first, second):
                    stream.send("2 3")
                    stream.finish(success=False)
                replacement.send("2 3")
                replacement.check(13)
                replacement.finish()
                summary, = query("capacity")["groups"]
                if (summary["max_available_weight"] != 100 or int(summary.get("reserved_slots", 0))
                        or int(summary["completed_batches_total"]) != 4):
                    raise RuntimeError(f"leaked slots, weight or incorrect progress: {summary}")


if __name__ == "__main__":
    run(Path(sys.argv[1]), sys.argv[2])
