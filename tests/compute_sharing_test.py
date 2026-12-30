"""Run concurrent streaming clients against one private native compute Agent."""

import contextlib
import json
from pathlib import Path
import re
import select
import signal
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from scripts.compute_demo import endpoint, endpoint_pair, service


def read_line(pipe):
    if not select.select([pipe], [], [], 12)[0]:
        raise RuntimeError("timed out waiting for the streaming client")
    line = pipe.readline()
    if not line:
        raise RuntimeError("compute client closed its output unexpectedly")
    return line.strip()


class Stream:
    def __init__(self, client, device, weight, node, *options):
        self.node = node
        self.process = subprocess.Popen(
            [*client, "apply", device, "1", "2", "1", f"--weight={weight}", "--timings", *options],
            text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.timer = "host" if device == "cpu" else "cuda-event"
        self.task = None
        self.index = 0
        self.elapsed_ns = 0

    def send(self, values):
        self.process.stdin.write(values + "\n")
        self.process.stdin.flush()

    def check(self, value):
        if read_line(self.process.stdout) != str(value):
            raise RuntimeError("wrong result or cross-session buffer alias")
        # First read only after the output was flushed, so the acquisition
        # message and metrics are both available even with buffered streams.
        if not self.task:
            line = self.process.stderr.readline()
            match = re.search(r"task=(\S+) node=(\S+) ", line)
            if not match or match[2] != self.node:
                raise RuntimeError(f"expected placement on {self.node}: {line}")
            self.task = match.group(1)
        self.index += 1
        timing = self.process.stderr.readline().strip()
        expected = rf"batch={self.index} timer={self.timer} slices=1 compute_ns=[1-9][0-9]*"
        if not re.fullmatch(expected, timing):
            raise RuntimeError(f"bad timing: {timing}")
        self.elapsed_ns += int(timing.rsplit("=", 1)[1])
        print(self.task, timing)

    def finish(self, success=True):
        out, err = self.process.communicate(timeout=8)
        if (self.process.returncode == 0) != success or out:
            raise RuntimeError(f"unexpected client exit: {out} {err}")

    def close(self):
        if self.process.poll() is None:
            self.process.kill()
        self.process.wait(timeout=5)
        for pipe in (self.process.stdin, self.process.stdout, self.process.stderr):
            pipe.close()


def run(build, device):
    address, agent_address = endpoint_pair()
    target = f"--controller_address={address}"
    client = [build / "client/drex", target]
    controller = [build / "controller/drex-controller", f"--listen_address={address}"]
    agent = [build / "compute/drex-compute-agent", target, f"--device={device}",
             "--node_id=shared", f"--listen_address={agent_address}", "--max_sessions=2"]

    def query(*args):
        return json.loads(subprocess.check_output(
            [*client, *args, "--output=json"], text=True, timeout=5))

    def await_state(task, state, weight=None):
        deadline = time.monotonic() + 6
        while time.monotonic() < deadline:
            result = query("status", task)
            if result["state"] == state:
                if weight is None:
                    return
                if result["allocation"]["compute_resources"][0]["utilization_percent"] == weight:
                    return
            time.sleep(0.05)
        raise RuntimeError(f"unexpected task state: {result}")

    def check_progress(stream, weight):
        progress = query("status", stream.task)["compute_progress"]
        contended = int(progress.pop("contended_ns"))
        if not 0 <= contended <= stream.elapsed_ns:
            raise RuntimeError("invalid contended service")
        expected = dict(completed_batches=str(stream.index), input_bytes=str(8 + 8 * stream.index),
                        slices=str(stream.index), compute_ns=str(stream.elapsed_ns), timer=stream.timer,
                        macs=str(2 * stream.index))
        if progress != expected:
            raise RuntimeError(f"progress mismatch: {progress} vs {expected}")
        table = subprocess.check_output([*client, "status", stream.task, "--output=table"], text=True, timeout=5)
        # The longer cuda-event label can wrap before its elapsed time.
        line = " ".join(table.split())
        if f"batches {stream.index} / input " not in line or f" / MACs {2 * stream.index} / {stream.timer} " not in line:
            raise RuntimeError(f"progress missing in status: {table}")
        if f" / weight {weight}" not in table or " cores / " in table:
            raise RuntimeError(f"session should show its latest assigned weight: {table}")

    def check_capacity(sessions, weight, available):
        group, = query("capacity")["groups"]
        if (int(group.get("reserved_slots", 0)) != sessions or int(group.get("reserved_weight", 0)) != weight
                or group.get("max_available_weight", 0) != available or int(group["slots"]) != 2):
            raise RuntimeError(f"incorrect session summary: {group}")
        record = query("nodes")["nodes"][0]
        reservation = record["compute_reservations"][0]
        usage = reservation.get("reserved", {})
        if (reservation["resource_id"] != record["node"]["compute_resources"][0]["resource_id"]
                or usage.get("compute_units", 0) != sessions
                or usage.get("utilization_percent", 0) != weight):
            raise RuntimeError(f"incorrect live reservation: {reservation}")
        nodes = subprocess.check_output([*client, "nodes", "--details", "--output=table"], text=True, timeout=5)
        if (f"available weight {available}" not in nodes or f"{sessions}/2 slots" not in nodes
                or " cores / " in nodes or "weighted service" not in nodes
                or record["node"]["compute_resources"][0]["model"] not in nodes):
            raise RuntimeError(f"unexpected free weight: {nodes}")

    with contextlib.ExitStack() as stack:
        stack.enter_context(service(controller, b"server.started"))
        stack.enter_context(service(agent, b"compute.ready"))

        def stream(weight, node="shared"):
            s = Stream(client, device, weight, node)
            stack.callback(s.close)
            return s

        a = stream(60)
        b = stream(40)
        a.send("2 3 1 4")
        b.send("-1 7 1 4")
        a.check(14)
        b.check(27)
        if a.task == b.task:
            raise RuntimeError("duplicate task ID")
        await_state(a.task, "TASK_STATE_RUNNING", 60)
        await_state(b.task, "TASK_STATE_RUNNING", 40)
        check_progress(b, 40)
        check_capacity(2, 100, 0)
        # Redirected follow mode should stream one complete JSON sample per
        # line. Sampling does not issue any work or change the two reservations.
        follow = [*client, "capacity", "--follow", "--poll_interval_ms=100", "--wait_timeout_ms=700"]
        with subprocess.Popen(follow, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as viewer:
            try:
                samples = [json.loads(read_line(viewer.stdout))]
                b.send("2 3")
                b.check(19)
                out, err = viewer.communicate(timeout=6)
                samples.extend(json.loads(line) for line in out.splitlines())
                if viewer.returncode or err or len(samples) < 2:
                    raise RuntimeError(f"bad capacity follow: {err}")
            finally:
                if viewer.poll() is None:
                    viewer.kill()
        elapsed = [int(sample["sample_elapsed_ms"]) for sample in samples]
        totals = [int(sample["groups"][0]["completed_batches_total"]) for sample in samples]
        if (elapsed != sorted(set(elapsed)) or totals != sorted(totals) or totals[0] != 2 or totals[-1] != 3
                or len({sample["controller_started_unix_ms"] for sample in samples}) != 1
                or any(int(sample["groups"][0]["reserved_slots"]) != 2 for sample in samples)):
            raise RuntimeError(f"bad group counters: {samples}")
        conflict = subprocess.run([*client, "share", b.task, "41"],
                                  timeout=5, capture_output=True)
        if not conflict.returncode:
            raise RuntimeError("share overcommit accepted")
        first = query("share", a.task, "25", "--follow")
        if (first["compute_share_update"]["state"] != "TASK_COMPUTE_SHARE_UPDATE_STATE_APPLIED"
                or first["allocation"]["compute_resources"][0]["utilization_percent"] != 25):
            raise RuntimeError("share --follow returned before confirmation")
        await_state(a.task, "TASK_STATE_RUNNING", 25)
        check_progress(a, 25)
        # Two occupied slots block new sessions despite unreserved weight.
        check_capacity(2, 65, 0)
        query("share", b.task, "75")
        await_state(b.task, "TASK_STATE_RUNNING", 75)
        a.send("3 2")
        b.send("3 2")
        b.check(11)
        a.check(12)
        query("cancel", a.task)
        await_state(a.task, "TASK_STATE_CANCELED")
        check_capacity(1, 75, 25)
        a.send("9 9")
        a.finish(success=False)
        b.send("4 2")
        b.check(10)
        c = stream(25)
        c.send("3 0 2 9")
        c.check(6)
        b.finish()
        c.finish()
        await_state(b.task, "TASK_STATE_SUCCEEDED")
        await_state(c.task, "TASK_STATE_SUCCEEDED")
        for stream_session, weight in ((a, 25), (b, 75), (c, 25)):
            check_progress(stream_session, weight)
        check_capacity(0, 0, 100)
        released = query("capacity")["groups"][0]
        total = int(released["completed_batches_total"])
        if total != a.index + b.index + c.index:
            raise RuntimeError("released sessions disappeared from the pool counter")
        service_totals = released["service"]
        shared_ns = sum(int(query("status", stream.task)["compute_progress"]["contended_ns"])
                        for stream in (a, b, c))
        if (int(service_totals["timed_batches"]) != total or int(service_totals["contention_samples"]) != total
                or int(service_totals["compute_ns"]) != a.elapsed_ns + b.elapsed_ns + c.elapsed_ns
                or int(service_totals.get("contended_ns", 0)) != shared_ns):
            raise RuntimeError(f"wrong measured service after release: {released}")

        # An interrupted read, a terminated producer and a downstream
        # consumer closing early must release just their own reservation.
        peer = stream(55)
        peer.send("2 1 1 3")
        peer.check(5)
        for reason in (signal.SIGINT, signal.SIGTERM, signal.SIGPIPE):
            victim = stream(45)
            victim.send("2 1 2 3")
            victim.check(7)
            if reason == signal.SIGPIPE:
                victim.process.stdout.close()
                victim.send("3 4")
                expected = 1
            else:
                victim.process.send_signal(reason)
                expected = 128 + reason
            if victim.process.wait(timeout=4) != expected:
                raise RuntimeError(f"bad exit on {reason}: {victim.process.returncode}")
            await_state(victim.task, "TASK_STATE_CANCELED")
            check_capacity(1, 55, 45)
            peer.send("2 4")
            peer.check(8)
        peer.finish()
        check_capacity(0, 0, 100)

        if device == "cpu":
            # Two logical Agents on one machine test placement, not physical
            # scaling. Both could fit the second and third request by weight.
            peer = [build / "compute/drex-compute-agent", target, "--device=cpu",
                    "--node_id=shared-b", f"--listen_address={endpoint()}", "--max_sessions=2"]
            stack.enter_context(service(peer, b"compute.ready"))
            first = stream(60)
            first.send("1 0 7 2")
            first.check(7)
            second = stream(10, "shared-b")
            second.send("1 0 8 2")
            second.check(8)
            group, = query("capacity")["groups"]
            if group["max_available_weight"] != 90 or int(group["ready_medium"]) != 2:
                raise RuntimeError(f"expected max(40, 90), not aggregate free weight: {group}")
            third = stream(20, "shared-b")
            third.send("1 0 9 2")
            third.check(9)
            fourth = stream(10)
            fourth.send("1 0 10 2")
            fourth.check(10)
            group, = query("capacity")["groups"]
            if group.get("max_available_weight", 0) != 0 or int(group["reserved_slots"]) != 4:
                raise RuntimeError(f"full devices should not report free weight: {group}")
            for session in (first, second, third, fourth):
                session.finish()
                await_state(session.task, "TASK_STATE_SUCCEEDED")


if __name__ == "__main__":
    run(Path(sys.argv[1]), sys.argv[2] if len(sys.argv) > 2 else "cpu")
