"""Verify full-sized transform requests and replies, including optional older Agents."""

import argparse
from array import array
import json
from pathlib import Path
import re
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(root), str(root / "python")]
from drex import Linear
from scripts.compute_demo import endpoint_pair, service


def check_reweight(client, address, device):
    # Same allocation and matrix throughout. A full-weight CUDA stream
    # needs one event pair per step; fractional streams use 32-row slices
    # immediately, even before another session has joined.
    options = dict(controller=address, executable=client, rows=65, inputs=2, outputs=2,
                   steps=3, try_now=True)
    weights = [0, 1, 1, 0]
    full = 3 if device == "gpu" else 9

    def check(stream, base, batches, slices):
        values = array("f", range(base, base + 130))
        expected = array("f", (values[i ^ 1] for i in range(len(values))))
        if stream(values) != expected:
            raise RuntimeError("incorrect row after reweight")
        stats = stream.status()["compute_progress"]
        if (int(stats["slices"]) != slices or int(stats["completed_batches"]) != batches
                or int(stats["input_bytes"]) != 16 + 520 * batches or int(stats["contended_ns"]) != 0):
            raise RuntimeError(f"incorrect accounting after reweight: {stats}")

    with Linear(device, weights, **options) as stream:
        check(stream, 0, 1, full)
        stream.set_weight(50)
        check(stream, 100, 2, full + 9)
        with Linear(device, weights, weight=50, **options) as peer:
            check(peer, 200, 1, 9)
            check(stream, 300, 3, full + 18)
        stream.set_weight(100)
        check(stream, 400, 4, 2 * full + 18)
    print(f"{device} 100 -> 50 + 50 -> 100: products, slices and input bytes OK")


def run(build, device, legacy_agent):
    address, agent_address = endpoint_pair()
    target = f"--controller_address={address}"
    client = [build / "client/drex", target]
    controller = [build / "controller/drex-controller", f"--listen_address={address}"]
    agent = [legacy_agent or build / "compute/drex-compute-agent", target, f"--device={device}",
             "--node_id=worker\nbatch=999\x1b",
             f"--listen_address={agent_address}", "--max_sessions=2"]
    with service(controller, b"server.started"), service(agent, b"compute.ready"):
        for k, n in ((1, 512), (512, 1), (512, 512)):
            # Distinct input rows and a changing sign detect slice offset bugs.
            rows = 512
            weights = "1 " * (k * n)
            inputs = "".join(f"{i % 11} " * k for i in range(rows))
            inputs += "".join(f"{-i % 13 - 12} " * k for i in range(rows))
            command = [*client, "apply", device, str(rows), str(k), str(n), "--weight=50", "--timings"]
            result = subprocess.run(command, input=weights + inputs, capture_output=True, text=True, timeout=25)
            lines = result.stdout.splitlines()
            calls = 4 if legacy_agent else 1
            if r"node=worker\nbatch=999\x1B " not in result.stderr or "\x1b" in result.stderr:
                raise RuntimeError(f"unescaped node in CLI diagnostics: {result.stderr!r}")
            if (result.returncode or f"calls_per_batch={calls}\n" not in result.stderr
                    or len(lines) != 2 * rows or result.stderr.count("slices=16 ") != 2):
                raise RuntimeError(f"transform {k}x{n}: {result.stderr}")
            for i, line in enumerate(lines):
                value = (i % 11 if i < rows else (rows - i) % 13 - 12) * k
                if list(map(float, line.split())) != [value] * n:
                    raise RuntimeError(f"incorrect row {i}")
            task = re.search(r"task=(\S+) ", result.stderr)[1]
            status = json.loads(subprocess.check_output([*client, "status", task, "--output=json"], timeout=6))
            stats = status["compute_progress"]
            if (status["state"] != "TASK_STATE_SUCCEEDED" or "allocation" in status
                    or int(stats["completed_batches"]) != 2 or int(stats["slices"]) != 32
                    or int(stats["input_bytes"]) != 4 * k * (n + 2 * rows)):
                raise RuntimeError(f"bad transform progress: {stats}")
            print(f"{device} {rows}x{k}x{n} calls_per_batch={calls} OK")
        for steps, width in ((0, 2), (129, 2), (2, 3)):
            invalid = subprocess.run([*client, "apply", device, "1", "2", str(width), f"--steps={steps}"],
                                     input="", capture_output=True, text=True, timeout=5)
            if invalid.returncode != 2 or "--steps" not in invalid.stderr or invalid.stdout:
                raise RuntimeError(f"invalid transition accepted: {invalid}")
        # A cyclic transition checks both final buffers and wraps at 128 steps.
        for steps in (2, 3, 128):
            command = [*client, "apply", device, "1", "3", "3", f"--steps={steps}", "--weight=50", "--timings"]
            result = subprocess.run(command, input="0 1 0 0 0 1 1 0 0  1 2 3  4 5 6",
                                    capture_output=True, text=True, timeout=15)
            if legacy_agent:
                if (result.returncode != 1 or result.stdout or "batch=1 " in result.stderr
                        or "drex.compute.iterate" not in result.stderr):
                    raise RuntimeError(f"legacy agent silently dropped iterations: {result}")
                print("legacy agent rejected iteration:", result.stderr.strip())
                break
            expected = []
            for row in ([1, 2, 3], [4, 5, 6]):
                offset = steps % len(row)
                expected.extend(row[-offset:] + row[:-offset])
            if result.returncode or list(map(float, result.stdout.split())) != expected:
                raise RuntimeError(f"incorrect transition: {result}")
            task = re.search(r"task=(\S+) ", result.stderr)[1]
            stats = json.loads(subprocess.check_output([*client, "status", task, "--output=json"],
                                                       timeout=6))["compute_progress"]
            if (int(stats["completed_batches"]) != 2 or int(stats["input_bytes"]) != 60
                    or int(stats["slices"]) != steps * 2 or int(stats["contended_ns"]) != 0):
                raise RuntimeError(f"bad transition progress: {stats}")
            print(f"{device} steps={steps}: 2 batches, 60 input bytes, no contention OK")
        if not legacy_agent:
            check_reweight(client[0], address, device)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("device", choices=["cpu", "gpu"])
    parser.add_argument("--legacy-agent", type=Path)
    args = parser.parse_args()
    run(args.build, args.device, args.legacy_agent)
