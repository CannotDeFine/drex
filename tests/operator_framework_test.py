"""Extend a running DReX build with new operators and a new device type."""

import argparse
from contextlib import ExitStack
import json
from pathlib import Path
import random
import signal
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from scripts.compute_demo import endpoint, service

HOTSPOT = "thermal.hotspot"


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def thermal_frame(width, height, seed):
    rng = random.Random(seed)
    frame = [rng.randrange(200, 400) for _ in range(width * height)]
    for _ in range(5):
        column, row = rng.randrange(width // 16), rng.randrange(height // 16)
        heat = rng.randrange(2000, 65536)
        for y in range(row * 16, row * 16 + 16):
            for x in range(column * 16, column * 16 + 16):
                frame[y * width + x] = heat
    return frame


def hotspots(frame, width, height, threshold, count):
    """An independent reference for the operator contract."""
    blocks = []
    for row in range(height // 16):
        for column in range(width // 16):
            total = sum(sum(frame[y * width + column * 16:y * width + column * 16 + 16])
                        for y in range(row * 16, row * 16 + 16))
            if total // 256 >= threshold:
                blocks.append((-total, row, column))
    blocks.sort()
    data = struct.pack("<I", min(len(blocks), count))
    for total, row, column in blocks[:count]:
        data += struct.pack("<III", column, row, -total // 256)
    return data


class Pool:
    def __init__(self, build, stack):
        self.build, self.stack = build, stack
        address = endpoint()
        self.target = f"--controller_address={address}"
        self.client = [build / "client/drex", self.target]
        stack.enter_context(service([build / "controller/drex-controller", f"--listen_address={address}"],
                                    b"server.started"))

    def agent(self, node, device, *options):
        return [self.build / "compute/drex-compute-agent", self.target, f"--node_id={node}", f"--device={device}",
                f"--listen_address={endpoint()}", *options]

    def add(self, *args):
        self.stack.enter_context(service(self.agent(*args), b"compute.ready"))

    def run(self, *args, data=b"", code=0):
        result = subprocess.run([*self.client, *args], input=data, capture_output=True, timeout=30)
        require(result.returncode == code, f"{args}: exit {result.returncode}: {result.stderr.decode()}")
        return result

    def json(self, *args):
        return json.loads(self.run(*args, "--output=json").stdout)

    def idle(self):
        groups = self.json("capacity")["groups"]
        return all(int(group.get("reserved_slots", 0)) == 0 for group in groups)


def check_portable(pool, work, devices):
    """One contract, several devices, identical bytes."""
    for width, height in ((640, 512), (48, 32), (1040, 496)):
        frames = [thermal_frame(width, height, seed) for seed in (width, width + 1)]
        config = work / "hotspot.cfg"
        config.write_bytes(struct.pack("<IIII", width, height, 1000, 8))
        data = b"".join(struct.pack(f"<{width * height}H", *frame) for frame in frames)
        expected = b"".join(hotspots(frame, width, height, 1000, 8) for frame in frames)
        require(len(expected) > 16, "the test image has no hotspots")
        for device in devices:
            result = pool.run("call", device, HOTSPOT, f"--config={config}", f"--frame={width * height * 2}",
                              "--weight=50", "--timings", data=data)
            require(result.stdout == expected, f"{device}: wrong hotspots for {width}x{height}")
            text = result.stderr.decode()
            require(text.count("timer=host steps=") == 2, f"{device}: missing timings: {text}")
            if device == "auto":
                # Chosen by capability and measured speed, never simulated.
                require("device=sim-" not in text, f"auto selected a simulation: {text}")
    print(f"portable: {HOTSPOT} returns identical bytes on {', '.join(devices)}")


def check_new_device(pool, work, build, compiler):
    """Compile an extension now and add its device to the running pool."""
    library = work / "xor_parity.so"
    subprocess.run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-shared", "-fPIC", f"-I{ROOT / 'compute'}",
                    "-o", library, ROOT / "examples/operators/xor_parity.c"], check=True, timeout=60)
    device = "sim-custom:storage-card"
    pool.add("card-1", device, f"--operators={library}", "--max_sessions=2")
    config = work / "parity.cfg"
    config.write_bytes(struct.pack("<I", 4))
    shards = [random.Random(seed).randbytes(200_000) for seed in range(4)]
    parity = pool.run("call", device, "storage.xor-parity", f"--config={config}", data=b"".join(shards)).stdout
    # Lose one shard and rebuild it from the parity with the same operator.
    rebuilt = pool.run("call", device, "storage.xor-parity@1", f"--config={config}",
                       data=b"".join([parity, *shards[1:]])).stdout
    require(rebuilt == shards[0], "the lost shard was not recovered")
    listed = [item for item in pool.json("operators") if item["operator"] == "storage.xor-parity"]
    require(len(listed) == 1 and listed[0]["device"] == device and listed[0]["implementation"] == "native" and
            listed[0]["ready"] and listed[0]["check_ns"] > 0, f"bad operator listing: {listed}")
    table = pool.run("capacity", "--output=table").stdout.decode()
    require(device in table, f"the new device type is missing from the pool view: {table}")
    # It never had to pretend to be a matrix device, or real hardware.
    failed = pool.run("matmul", device, "1", "1", "1", "--try_now", data=b"2 3", code=1)
    require(b"compute sessions require" in failed.stderr or b"no ready Agent" in failed.stderr, failed.stderr)
    failed = pool.run("call", "auto", "storage.xor-parity", f"--config={config}", data=b"12345678", code=6)
    require(b"no immediate native session" in failed.stderr, failed.stderr)
    print("extension: compiled one C file, added its device type and used it without rebuilding DReX")


def check_errors(pool, work):
    failed = pool.run("call", "cpu", "no.such-operator", "--try_now", data=b"x", code=6)
    require(b"drex.operator.no.such-operator=1" in failed.stderr, failed.stderr)
    failed = pool.run("call", "cpu", HOTSPOT + "@2", "--try_now", data=b"x", code=6)
    require(b"drex.operator.thermal.hotspot=2" in failed.stderr, failed.stderr)
    config = work / "bad.cfg"
    config.write_bytes(struct.pack("<IIII", 17, 32, 0, 1))
    failed = pool.run("call", "cpu", HOTSPOT, f"--config={config}", "--weight=50", data=b"x", code=1)
    require(b"rejected its configuration" in failed.stderr, failed.stderr)
    config.write_bytes(struct.pack("<IIII", 16, 16, 0, 1))
    failed = pool.run("call", "cpu", HOTSPOT, f"--config={config}", "--weight=50", data=b"x", code=1)
    require(b"operator thermal.hotspot failed" in failed.stderr, failed.stderr)
    pool.run("call", "cpu", HOTSPOT, f"--config={config}", "--frame=512", data=b"x" * 700, code=2)
    require(pool.idle(), "a failed call kept its device")
    print("errors: unknown operators, versions, configurations and short inputs are reported and release the device")


def check_sharing(pool, fixture):
    """Steps are the scheduling and cancellation points of any operator."""
    pool.add("slow-1", "sim-custom:fixture", f"--operators={fixture}", "--max_sessions=2")
    command = [*pool.client, "call", "sim-custom:fixture", "test.slow@3", "--weight=50", "--print_task_id"]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as slow:
        try:
            slow.stdin.write(bytes([250]))
            slow.stdin.close()
            task = slow.stderr.readline().decode().strip().partition("=")[2]
            deadline = time.monotonic() + 10
            while pool.json("status", task)["state"] != "TASK_STATE_RUNNING":
                require(time.monotonic() < deadline, "the slow session did not start")
                time.sleep(0.02)
            # A short call finishes while the 5 s one is still running.
            quick = pool.run("call", "sim-custom:fixture", "test.slow@3", "--weight=50", "--timings", data=bytes([2]))
            require(quick.stdout == b"done" and b"steps=3" in quick.stderr, quick.stderr)
            require(slow.poll() is None, "the long call did not share its device")
            pool.run("cancel", task)
            require(slow.wait(timeout=5) == 1, "cancellation did not stop the long call")
        finally:
            slow.kill()
    failed = pool.run("call", "sim-custom:fixture", "test.slow@3", data=bytes([255]), code=1)
    require(b"operator test.slow failed (-3)" in failed.stderr, failed.stderr)
    deadline = time.monotonic() + 5
    while not pool.idle():
        require(time.monotonic() < deadline, "a canceled operator kept its device")
        time.sleep(0.05)
    print("sharing: a short call overtakes a long one, and cancellation takes effect between steps")


def check_rejections(pool, fixture):
    """A faulty library never becomes part of the pool."""
    device = "sim-custom:fixture"
    library = f"--operators={fixture}"
    cases = [
        (device, "1", [library], "failed its startup check"),
        (device, "2", [library], "invalid operator name"),
        (device, "3", [library], "exceeded its step limit"),
        (device, "4", [library], "invalid output size"),
        (device, "5", [library], "needs device primitives"),
        (device, "6", [library], "offered more than once"),
        (device, "7", [library], "offers no operators"),
        (device, "8", [library], "invalid v1 description"),
        (device, "9", [library], "cannot serve device"),
        ("custom:fixture", "0", [library], "incompatible device or mode"),
        ("npu", "0", [], "no hardware backend for npu"),
        ("custom:Bad_Name", "0", [library], "expected cpu, gpu"),
        ("cpu", "0", ["--operators=relative.so"], "absolute path"),
    ]
    for index, (target, ordinal, options, message) in enumerate(cases):
        result = subprocess.run(pool.agent(f"bad-{index}", target, f"--ordinal={ordinal}", *options),
                                text=True, capture_output=True, timeout=30)
        require(result.returncode == 1 and message in result.stderr and "compute.ready" not in result.stderr,
                f"{target} {ordinal}: expected '{message}', got: {result.stderr}")
    require(not any(item["node"].startswith("bad-") for item in pool.json("operators")), "a faulty library registered")
    print(f"rejections: {len(cases)} faulty libraries or targets stopped before registration")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("--compiler", default="cc")
    parser.add_argument("--cuda", action="store_true", help="also run on the first visible GPU")
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    build = args.build.resolve()
    operators = f"--operators={build / 'compute/drex-operators.so'}"
    with tempfile.TemporaryDirectory(prefix="drex-operators-") as directory, ExitStack() as stack:
        work = Path(directory)
        pool = Pool(build, stack)
        pool.add("cpu-1", "cpu", operators, "--max_sessions=2")
        # The unchanged U55C matrix kernel, compiled for the CPU.
        pool.add("fpga-1", "sim-fpga", operators, "--max_sessions=2",
                 f"--provider={build / 'compute/drex-u55c-csim.so'}")
        # The fixture also probes the primitives of a matrix device.
        pool.add("npu-1", "sim-npu", f"--operators={args.fixture.resolve()}", "--max_sessions=2")
        devices = ["cpu", "sim-fpga", "auto"]
        if args.cuda:
            pool.add("gpu-1", "gpu", operators, "--max_sessions=2")
            devices.insert(1, "gpu")
        check_portable(pool, work, devices)
        listed = {item["node"]: item["implementation"] for item in pool.json("operators") if item["operator"] == HOTSPOT}
        require(listed.pop("cpu-1") == "native" and set(listed.values()) == {"portable"}, f"implementations: {listed}")
        check_errors(pool, work)
        if not args.cuda:
            check_new_device(pool, work, build, args.compiler)
            check_sharing(pool, args.fixture.resolve())
            check_rejections(pool, args.fixture.resolve())
            # Operators are additive: the matrix path still passes its own check.
            subprocess.run([build / "client/drex", "pool", "--operators", "--u55c-sim", "--check"],
                           check=True, stdout=subprocess.DEVNULL, timeout=40)
        require(pool.idle(), "sessions left behind")


if __name__ == "__main__":
    main()
