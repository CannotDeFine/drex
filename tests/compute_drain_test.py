"""Planned compute maintenance: hold new work, preserve existing sessions."""

import contextlib
import json
from pathlib import Path
import subprocess
import sys

from compute_sharing_test import Stream, read_line
from scripts.compute_demo import endpoint, service


def run(build, device):
    address = endpoint()
    target = f"--controller_address={address}"
    client = [build / "client/drex", target]
    controller = [build / "controller/drex-controller", f"--listen_address={address}"]

    def agent(node):
        return service([build / "compute/drex-compute-agent", target, f"--device={device}",
                        f"--node_id={node}", f"--listen_address={endpoint()}", "--max_sessions=2"],
                       b"compute.ready")

    def query(*args):
        return json.loads(subprocess.check_output([*client, *args, "--output=json"], timeout=6))

    def start(stack, node):
        stream = Stream(client, device, 50, node, "--try_now")
        stack.callback(stream.close)
        stream.send("2 3 1 4")
        stream.check(14)
        return stream

    @contextlib.contextmanager
    def follow():
        command = [*client, "drain", "first", "--follow", "--output=json",
                   "--poll_interval_ms=50", "--wait_timeout_ms=8000"]
        with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as waiting:
            try:
                if "draining first" not in read_line(waiting.stderr):
                    raise RuntimeError("drain must wait for a reserved session")
                yield waiting
            finally:
                if waiting.poll() is None:
                    waiting.kill()

    with service(controller, b"server.started"), agent("first"), contextlib.ExitStack() as stack:
        work = start(stack, "first")
        hold = query("drain", "first")
        if hold["idle"] or not hold["node"]["compute_drain_requested"] or hold["node"]["node"].get("accepts_tasks"):
            raise RuntimeError(f"drain did not preserve the live reservation: {hold}")
        timeout = subprocess.run([*client, "drain", "first", "--follow", "--wait_timeout_ms=100"],
                                 capture_output=True, timeout=5)
        if timeout.returncode != 4:
            raise RuntimeError(f"did not time out on a busy device: {timeout.stderr}")
        group, = query("capacity")["groups"]
        if (int(group["reserved_slots"]) != 1 or int(group["reserved_weight"]) != 50
                or int(group.get("ready_medium", 0)) or group.get("max_available_weight")):
            raise RuntimeError(f"drained capacity incorrectly counted: {group}")
        declined = subprocess.run([*client, "compute", device, "--try_now", "--weight=50"],
                                  capture_output=True, timeout=6)
        if declined.returncode != 6:
            raise RuntimeError("a timed-out drain must keep the admission hold")
        with follow() as waiting:
            if not query("resume", "first")["node"]["node"]["accepts_tasks"]:
                raise RuntimeError("resume failed")
            out, err = waiting.communicate(timeout=5)
            if waiting.returncode != 3 or out or "changed" not in err:
                raise RuntimeError("a stale waiter must not re-apply a drain")
        with follow() as waiting:
            query("share", work.task, "40", "--follow")
            work.send("1 1")
            work.check(5)
            if device == "cpu":
                with agent("second"):
                    peer = start(stack, "second")
                    peer.finish()
            work.finish()
            out, err = waiting.communicate(timeout=5)
            if waiting.returncode or not json.loads(out)["idle"]:
                raise RuntimeError(f"drain did not detect release: {err}")
        if not query("resume", "first")["idle"]:
            raise RuntimeError("released device should be idle")
        start(stack, "first").finish()
        print(f"{device}: drain, timeout, concurrent resume, active reweight, release and readmission verified")


if __name__ == "__main__":
    run(Path(sys.argv[1]), sys.argv[2])
