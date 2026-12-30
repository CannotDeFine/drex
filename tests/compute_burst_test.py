"""Synchronized bursts on a private pool; never connect to an existing Controller."""

import argparse
from array import array
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import math
import os
from pathlib import Path
import sys
import time

root = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(root / "python"), str(root / "scripts")]
from compute_demo import install_stop_handler
from compute_pool import local_pool
from compute_scenario import request
from drex import Linear


def cpu_seconds(controller):
    # Sample only this test's child and exclude client and Agent CPU time.
    try:
        fields = Path(f"/proc/{controller.pid}/stat").read_text().rsplit(") ", 1)[1].split()
        return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")
    except (OSError, ValueError, IndexError):
        return None


def check_pool(client, devices, slots, used):
    groups = request(client, "capacity")["groups"]
    if len(groups) != len(devices):
        raise RuntimeError("device group count changed")
    for group in groups:
        if (int(group["slots"]) != slots or int(group.get("reserved_slots", 0)) != used
                or int(group.get("reserved_weight", 0)) != used * (100 // slots)
                or int(group.get("pending_sessions", 0)) or
                group.get("max_available_weight", 0) != (0 if used else 100)):
            raise RuntimeError(f"incorrect capacity: {group}")


def burst(build, devices, slots, rounds, dense_steps=0):
    started = time.monotonic()

    def progress(message):
        print(f"{time.monotonic() - started:.2f}s: {message}", flush=True)

    def verify(job, iteration):
        stream, number, device = job
        if dense_steps:
            # Each product rotates a row one position to the right.
            row = array("f", (number + x + iteration * 512 for x in range(512)))
            samples = row * 512
            expected = (row[-dense_steps:] + row[:-dense_steps]) * 512
        else:
            # Distinct matrices, inputs, multiple slices and a partial final slice.
            samples = array("f", (x for row in range(65) for x in (row + iteration, number)))
            expected = array("f", (number * (row + iteration) - number for row in range(65)))
        if stream(samples) != expected or stream.timer != ("cuda-event" if device == "gpu" else "host"):
            raise RuntimeError(f"unexpected result or timer from {device} stream {number}")

    with local_pool(build, devices, slots) as (client, address, processes):
        count = slots * len(devices)
        with ExitStack() as stack:
            if dense_steps:
                weights = array("f", [0]) * (512 * 512)
                for i in range(512):
                    weights[i * 512 + (i + 1) % 512] = 1
                progress(f"dense 512 x 512 x 512, {dense_steps} steps per batch")
            jobs = []
            for number in range(1, count + 1):
                device = devices[(number - 1) % len(devices)]
                shape = (dict(weights=weights, inputs=512, outputs=512, rows=512, steps=dense_steps)
                         if dense_steps else dict(weights=[number, -1], inputs=2, outputs=1, rows=65))
                stream = stack.enter_context(Linear(
                    device, **shape, weight=100 // slots,
                    controller=address, executable=client[0], renew_seconds=30))
                jobs.append((stream, number, device))
            progress(f"{count} clients started; requesting sessions")
            durations = []
            with ThreadPoolExecutor(max_workers=count) as workers:
                for i in range(rounds + 1):
                    start = time.monotonic()
                    calls = [workers.submit(verify, job, i) for job in jobs]
                    for call in calls:
                        call.result()
                    if i:
                        durations.append(1000 * (time.monotonic() - start))
                    else:
                        if len({s.task_id for s, _, _ in jobs}) != count:
                            raise RuntimeError("client task ID collision")
                        check_pool(client, devices, slots, slots)
                        progress("all sessions active; running synchronized requests")
                        cpu_start = cpu_seconds(processes[0])
                cpu_end = cpu_seconds(processes[0])
            check_pool(client, devices, slots, slots)
            if dense_steps:
                for stream, number, device in jobs:
                    stats = stream.status()["compute_progress"]
                    slices = (16 + dense_steps - 1) // dense_steps if device == "gpu" else 16
                    if (int(stats["completed_batches"]) != rounds + 1 or
                            int(stats["slices"]) != slices * dense_steps * (rounds + 1) or
                            int(stats["macs"]) != 512 ** 3 * dense_steps * (rounds + 1) or
                            int(stats["input_bytes"]) != 4 * 512 * 512 * (rounds + 2) or
                            not 0 <= int(stats["contended_ns"]) <= int(stats["compute_ns"])):
                        raise RuntimeError(f"inconsistent dense counters on {device} stream {number}: {stats}")
            progress("all results verified; releasing sessions")
        check_pool(client, devices, slots, 0)
        progress("capacity returned")
    durations.sort()
    if cpu_start is not None and cpu_end is not None:
        print(f"Controller CPU {cpu_end - cpu_start:.2f}s (timed rounds only)")
    print(f"{devices} x {slots} clients; {count * rounds} verified transforms after warmup; "
          f"whole burst p50={durations[(rounds - 1) // 2]:.2f}ms "
          f"p95={durations[math.ceil(0.95 * rounds) - 1]:.2f}ms; released")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--cuda", action="store_true")
    parser.add_argument("--reference", action="store_true")
    parser.add_argument("--sessions", type=int, choices=range(2, 9), default=2)
    parser.add_argument("--rounds", type=int, default=20)
    parser.add_argument("--dense-steps", type=int, default=0,
                        help="1..128 full 512-square rotations per batch; default: small transforms")
    args = parser.parse_args()
    if not 1 <= args.rounds <= 1000:
        parser.error("--rounds must be 1..1000")
    if not 0 <= args.dense_steps <= 128:
        parser.error("--dense-steps must be 0..128")
    targets = ["cpu"]
    if args.cuda:
        targets.append("gpu")
    if args.reference:
        targets.extend(("sim-fpga", "sim-npu", "sim-dpu", "sim-asic"))
    install_stop_handler()
    burst(args.build, targets, args.sessions, args.rounds, args.dense_steps)
