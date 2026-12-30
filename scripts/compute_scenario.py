"""A private pool exercise using ordinary resident search clients."""

from contextlib import ExitStack
import json
import math
import re
import select
import subprocess

from share_demo import wait_for


DIM = 32
BANK = " ".join(str(int(i == j)) for i in range(DIM) for j in range(DIM)) + "\n"


def vector(row):
    # A normalized query has projections 0.8 and 0.6 onto two basis vectors.
    values = [0] * DIM
    values[row], values[(row + 1) % DIM] = 4, 3
    return (" ".join(map(str, values)) + "\n").encode()


def check_answer(data, row):
    matches = json.loads(data)
    if (len(matches) != 1 or matches[0]["index"] != row
            or not math.isclose(matches[0]["score"], 0.8, abs_tol=1e-5)):
        raise RuntimeError(f"wrong top match for {row}: {matches}")


def command(client, device, weight):
    return [*client, "search", device, str(DIM), str(DIM), "1", f"--weight={weight}"]


def request(client, *args):
    result = subprocess.run([*client, *args, "--output=json"], capture_output=True,
                            text=True, timeout=6)
    if result.returncode:
        raise RuntimeError(result.stderr.strip() or f"{args[0]} failed")
    return json.loads(result.stdout)


class Search:
    """One live CLI identified by its own acknowledged submission."""

    def __init__(self, stack, client, device, weight, row, *, renew_seconds=0):
        self.client = client
        self.device = device
        self.weight = weight
        self.count = 0
        argv = [*command(client, device, weight), "--print_task_id"]
        if renew_seconds:
            argv.append(f"--renew_seconds={renew_seconds}")
        self.process = subprocess.Popen(argv, stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        stack.callback(self.close)
        self.process.stdin.write(BANK.encode() + vector(row))
        self.process.stdin.flush()

        if not select.select([self.process.stderr], [], [], 8)[0]:
            raise RuntimeError("timeout waiting for search submission")
        notice = self.process.stderr.readline(1024)
        match = re.fullmatch(rb"submitted=(compute-[0-9a-f]+)\n", notice)
        if not match:
            raise RuntimeError(f"expected search task ID: {notice!r}")
        self.task = match[1].decode("ascii")

    def status(self):
        return request(self.client, "status", self.task)

    def receive(self, row):
        if not select.select([self.process.stdout], [], [], 8)[0]:
            raise RuntimeError("timed out waiting for query")
        data = self.process.stdout.readline()
        if not data:
            raise RuntimeError("search exited without a match")
        check_answer(data, row)
        self.count += 1
        task = self.status()
        allocation = task["allocation"]
        stats = task["compute_progress"]
        timer = "cuda-event" if self.device == "gpu" else "host"
        if (task["state"] != "TASK_STATE_RUNNING" or allocation["node_id"] != f"local-{self.device}"
                or allocation["compute_resources"][0]["utilization_percent"] != self.weight
                or stats["timer"] != timer or int(stats["compute_ns"]) <= 0
                or int(stats["completed_batches"]) != self.count
                or int(stats["input_bytes"]) != (DIM + self.count) * DIM * 4):
            raise RuntimeError(f"inconsistent placement or progress for {self.task}")
        return stats

    def query(self, row):
        self.process.stdin.write(vector(row))
        self.process.stdin.flush()
        return self.receive(row)

    def share(self, weight):
        task = request(self.client, "share", self.task, str(weight), "--follow", "--wait_timeout_ms=4000")
        if (task["compute_share_update"]["state"] != "TASK_COMPUTE_SHARE_UPDATE_STATE_APPLIED"
                or task["allocation"]["compute_resources"][0]["utilization_percent"] != weight):
            raise RuntimeError("weight change was not confirmed")
        self.weight = weight

    def finish(self, cancel=False):
        if cancel:
            request(self.client, "cancel", self.task)
            wait_for(lambda: self.status()["state"] == "TASK_STATE_CANCELED", "cancellation")
        out, err = self.process.communicate(timeout=8)
        task = self.status()
        expected = "TASK_STATE_CANCELED" if cancel else "TASK_STATE_SUCCEEDED"
        if (out or (self.process.returncode and not cancel) or "allocation" in task
                or task["state"] != expected or int(task["compute_progress"]["completed_batches"]) != self.count):
            raise RuntimeError(f"incorrect final search state: {err.decode(errors='replace')}")

    def close(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=2)
            except subprocess.TimeoutExpired:
                self.process.kill()
        self.process.wait(timeout=5)
        for pipe in (self.process.stdin, self.process.stdout, self.process.stderr):
            pipe.close()


def demonstrate(client, devices, *, share_device=None):
    print("DReX  |  Resident vector search  |  private loopback", flush=True)
    nodes = {t["node"]["node_id"]: t for t in request(client, "nodes")["nodes"]}
    for device in devices:
        resource = nodes[f"local-{device}"]["node"]["compute_resources"][0]
        simulated = resource["labels"]["simulated"] == "true"
        if simulated != device.startswith("sim-"):
            raise RuntimeError("incorrect simulation label")
        reply = subprocess.run(command(client, device, 100), input=BANK.encode() + vector(7),
                               timeout=12, capture_output=True, check=True)
        check_answer(reply.stdout, 7)
        mode = "CPU reference" if simulated else "hardware"
        print(f"  {device:<10} {mode:<15}  match #7   cosine 0.800", flush=True)
    device = share_device or ("gpu" if "gpu" in devices else "cpu")
    print(f"\nSharing local-{device}  |  reservation weights, not measured throughput", flush=True)
    with ExitStack() as stack:
        a = Search(stack, client, device, 60, 1)
        a.receive(1)
        b = Search(stack, client, device, 40, 2)
        b.receive(2)
        print("  1  Running     A 60  B 40    one bank per session", flush=True)
        a.share(25)
        b.share(75)
        a.query(8)
        b.query(9)
        print("  2  Applied     A 25  B 75    both resumed on original sessions", flush=True)
        c = Search(stack, client, device, 25, 31)
        if c.status()["state"] != "TASK_STATE_PENDING":
            raise RuntimeError("expected C to queue at full reservation")
        pool = request(client, "capacity")["groups"]
        resource = nodes[f"local-{device}"]["node"]["compute_resources"][0]
        row = next(r for r in pool if r["kind"] == resource["kind"]
                   and bool(r.get("reference")) == device.startswith("sim-"))
        if (int(row["pending_sessions"]) != 1 or int(row["pending_weight"]) != 25
                or row.get("max_available_weight", 0) != 0 or int(row["reserved_weight"]) != 100):
            raise RuntimeError(f"incorrect queued demand: {row}")
        print("  3  Full        A 25  B 75    C waiting for 25", flush=True)
        a.finish(cancel=True)
        c.receive(31)
        stats = b.query(11)
        print("  4  Reused      C 25  B 75    A canceled, C matched #31", flush=True)
        print(f"     B: {b.count} queries, {DIM * DIM * 4} B bank once, {DIM * 4} B/query, "
              f"{int(stats['compute_ns']) / 1e6:.3f} ms {stats['timer']}", flush=True)
        b.finish()
        c.finish()
    for record in request(client, "nodes")["nodes"]:
        if any(r.get("reserved", {}).get("compute_units") for r in record["compute_reservations"]):
            raise RuntimeError("unreleased compute capacity")
    print(f"\nPASS  |  {len(devices)} targets  |  0 active sessions", flush=True)
