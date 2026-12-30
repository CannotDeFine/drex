#!/usr/bin/env python3
"""Run an isolated multi-Agent DReX scheduling demo on loopback."""

import argparse
from contextlib import ExitStack
from dataclasses import dataclass
import json
import os
from pathlib import Path
import subprocess
import sys
import time

from compute_demo import endpoint, install_stop_handler, service
import pool_display


def default_build():
    root = Path(__file__).resolve().parents[1]
    if (root / "drex-client").is_file():
        return root if (root / "drex-controller").is_file() else root.parent
    return root / "build/standard"


class Counters:
    """Read completed batches and synchronous service time from one Agent."""

    def __init__(self, child):
        self.child = child
        self.pending = b""
        self.latest = (0, {})
        os.set_blocking(child.stdout.fileno(), False)

    def sample(self):
        if self.child.poll() is not None:
            raise RuntimeError("benchmark Agent exited")
        data = self.child.stdout.read()
        if data:
            *lines, self.pending = (self.pending + data).split(b"\n")
            if lines:
                stamp, *fields = lines[-1].decode().split()
                jobs = {}
                for field in fields:
                    name, weight, revision, count, service_ns = field.split(":")
                    jobs[name] = (int(weight), int(revision), int(count), int(service_ns))
                self.latest = (int(stamp), jobs)
        return self.latest


def wait_for(read, description):
    deadline = time.monotonic() + 6
    while time.monotonic() < deadline:
        result = read()
        if result:
            return result
        time.sleep(0.05)
    raise RuntimeError(f"timeout: {description}")


class Pool:
    def __init__(self, build, address):
        self.target = f"--controller_address={address}"
        installed = (build / "drex-controller").is_file()
        self.client = [build / ("drex-client" if installed else "client/drex-client"), self.target, "--output=json"]
        self.agent = build / ("drex-demo-agent" if installed else "application/pool_demo/drex-demo-agent")
        self.counters = {}
        self.tasks = {}
        self.pending = 0

    def cli(self, *args):
        reply = subprocess.run([*self.client, *args], capture_output=True, text=True, timeout=7)
        if reply.returncode:
            raise RuntimeError(reply.stderr.strip() or f"{args[0]} failed")
        return json.loads(reply.stdout)

    def register(self, stack, profile):
        command = [self.agent, self.target, f"--profile={profile}", f"--listen_address={endpoint()}"]
        child = stack.enter_context(service(command, b"demo.ready", stdout=subprocess.PIPE))
        self.counters[profile] = Counters(child)

    def launch(self, name, profile, weight, double_batch=False):
        flags = [f"--dpu={weight}"] if profile == "dpu" else [
            f"--gpu={weight}", f"--gpu_profile=demo-{profile}"]
        batch = ["--double-batch"] if double_batch else []
        self.cli("run", f"--task_id={name}", f"--dir={self.agent.parent}", "--mem=16M",
                 "--lease_duration_ms=120000", *flags, "--", str(self.agent), *batch)
        self.tasks[name] = (profile, weight, 0)

    def change(self, name, weight):
        profile, _, _ = self.tasks[name]
        reply = self.cli("share", name, str(weight))
        revision = int(reply["compute_share_update"]["revision"])
        self.tasks[name] = (profile, weight, revision)
        self.ready()
        return revision

    def ready(self):
        def check():
            records = {t["spec"]["task_id"]: t for t in self.cli("tasks")["tasks"]}
            self.pending = sum(t["state"] == "TASK_STATE_PENDING" for t in records.values())
            for name, (profile, weight, revision) in self.tasks.items():
                task = records[name]
                if task["state"] in ("TASK_STATE_ALLOCATED", "TASK_STATE_PENDING"):
                    return False
                if task["state"] != "TASK_STATE_RUNNING":
                    raise RuntimeError(f"{name}: {task.get('status_message', task['state'])}")
                a = task["allocation"]
                if a["node_id"] != f"demo-{profile}":
                    raise RuntimeError(f"{name} landed on the wrong node")
                if revision:
                    update = task["compute_share_update"]
                    if update["state"] == "TASK_COMPUTE_SHARE_UPDATE_STATE_PENDING":
                        return False
                    if (update["state"] != "TASK_COMPUTE_SHARE_UPDATE_STATE_APPLIED" or
                            int(update["revision"]) != revision):
                        raise RuntimeError(f"weight change was not applied: {update}")
                if a["compute_resources"][0]["utilization_percent"] != weight:
                    raise RuntimeError("inconsistent Controller accounting")
            return True

        wait_for(check, "Controller placement and weight acknowledgement")

    def samples(self):
        result = {}
        snapshots = {key: reader.sample() for key, reader in self.counters.items()}
        for name, (profile, weight, revision) in self.tasks.items():
            stamp, jobs = snapshots[profile]
            if name not in jobs or jobs[name][:2] != (weight, revision):
                return None
            result[name] = (stamp, *jobs[name][2:])
        return result

    def stop(self):
        for name in self.tasks:
            self.cli("cancel", name)

        def released():
            tasks = self.cli("tasks")["tasks"]
            return len(tasks) == len(self.tasks) and all(
                t["state"] == "TASK_STATE_CANCELED" and "allocation" not in t for t in tasks)

        wait_for(released, "release all allocations")


@dataclass(frozen=True)
class Measurement:
    batches: int
    elapsed_us: int
    service_ns: int

    @property
    def rate(self):
        return self.batches * 1e6 / self.elapsed_us

    @property
    def mean_us(self):
        return self.service_ns / (1000 * self.batches)


def rates(before, after):
    result = {}
    for name, (ts, count, service_ns) in after.items():
        start, previous, base_ns = before[name]
        if ts <= start or count <= previous or service_ns <= base_ns:
            return None
        result[name] = Measurement(count - previous, ts - start, service_ns - base_ns)
    return result


def display(label, fg, bg):
    portion = round(20 * fg.service_ns / (fg.service_ns + bg.service_ns))
    bar = "=" * portion + "-" * (20 - portion)
    return (f"{label}  {bar}  time {fg.service_ns / bg.service_ns:.2f}:1"
            f"   FG {fg.rate:8,.0f}  BG {bg.rate:8,.0f} /s")


def gpu_summary(fg, bg, target, equal_work):
    time_ratio = fg.service_ns / bg.service_ns
    rate_ratio = fg.rate / bg.rate
    rate_error = f" ({rate_ratio / target - 1:+.2%})" if equal_work else " (unequal batches)"
    return (f"  FG/BG time {fg.service_ns / 1e6:.2f}/{bg.service_ns / 1e6:.2f} ms"
            f"   mean {fg.mean_us:.2f}/{bg.mean_us:.2f} us/batch\n"
            f"  target {target}:1   time {time_ratio:.4f}:1 ({time_ratio / target - 1:+.3%})"
            f"   rate {rate_ratio:.4f}:1{rate_error}")


def measure(pool, seconds, dashboard, phase, ratio=None, *, equal_work=True):
    start = wait_for(pool.samples, "Agent counters for current revision")
    deadline = time.monotonic() + seconds
    last = None
    while True:
        time.sleep(0.25)
        sample = pool.samples()
        if sample is None:
            raise RuntimeError("unexpected weight or task change while measuring")
        speed = rates(start, sample)
        remaining = max(0, deadline - time.monotonic())
        if speed and dashboard:
            dashboard.update(pool, speed, phase, remaining)
        if speed and not dashboard and not remaining:
            if ratio is None:
                label = pool.tasks["gpu-fg"][0].upper()
                rows = [f"{label}  50/100  {speed['gpu-fg'].rate:>9,.0f} batches/s"]
            else:
                rows = [display("GPU", speed["gpu-fg"], speed["gpu-bg"])]
            rows.append(f"A100 100/100  {speed['gpu-full'].rate:>9,.0f} batches/s  (CPU simulation)")
            rows.append(display("DPU", speed["dpu-fg"], speed["dpu-bg"]))
            print("\n".join(rows), flush=True)
        if not remaining:
            last = speed
            break
    if last is None:
        raise RuntimeError("no completed work in sample window")
    expected = {"dpu": 2}
    if ratio:
        if not dashboard:
            print(gpu_summary(last["gpu-fg"], last["gpu-bg"], ratio, equal_work), flush=True)
        expected["gpu"] = ratio
    for kind, target in expected.items():
        actual = last[f"{kind}-fg"].service_ns / last[f"{kind}-bg"].service_ns
        if abs(actual - target) > 0.15:
            raise RuntimeError(f"{kind}: measured {actual:.2f}:1, expected {target}:1")
    return last


def run(args):
    address = endpoint()
    build = args.build.resolve()
    pool = Pool(build, address)
    primary = "cuda" if args.cuda else "v100"
    live = pool_display.enabled(args.plain)
    with ExitStack() as stack:
        controller = build / "drex-controller"
        if not controller.is_file():
            controller = build / "controller/drex-controller"
        stack.enter_context(service([controller, f"--listen_address={address}"],
                                    b"server.started"))
        if not live:
            print(f"DReX  /  {address}  /  private pool · native weighted service", flush=True)
        profiles = (primary, "a100", "dpu")
        for profile in profiles:
            pool.register(stack, profile)
        nodes = pool.cli("nodes")["nodes"]
        if len(nodes) != 3:
            raise RuntimeError("expected three registered nodes")
        devices = {}
        for record in nodes:
            node = record["node"]
            device = node["compute_resources"][0]
            if device["labels"].get("drex.control.backend") != "drex-native":
                raise RuntimeError("unexpected benchmark scheduler")
            timer = device["labels"].get("drex.control.timer")
            if timer != ("cuda-event" if node["node_id"] == "demo-cuda" else "host"):
                raise RuntimeError(f"unexpected service timer: {timer}")
            devices[node["node_id"]] = device
            if not live:
                clock = "CUDA Event" if timer == "cuda-event" else "host clock"
                print(f"  {node['node_id']:<13} {device['model']}  ·  {clock}")
        if set(devices) != {f"demo-{key}" for key in profiles}:
            raise RuntimeError("unexpected pool membership")
        dashboard = None
        if live:
            inventory = {key: devices[f"demo-{key}"] for key in profiles}
            dashboard = stack.enter_context(pool_display.Dashboard(inventory, args.uneven))
        else:
            print("  time = measured service ratio   ·   FG / BG = batches/s   ·   rate = FG / BG")
            side = pool_display.product_side(devices[f"demo-{primary}"])
            print(f"  GPU 01 work per batch: FG ×{2 if args.uneven else 1}   BG ×1   ({side}x{side} FP32 GEMM)")
            print("\n1  GPU reservations (50 and 100)  /  DPU 2:1", flush=True)
        pool.launch("gpu-fg", primary, 50, double_batch=args.uneven)
        pool.launch("gpu-full", "a100", 100)
        pool.launch("dpu-fg", "dpu", 2)
        pool.launch("dpu-bg", "dpu", 1)
        pool.ready()
        measure(pool, args.seconds, dashboard, 1)

        pool.change("gpu-fg", 2)
        pool.launch("gpu-bg", primary, 1)
        pool.ready()
        if not live:
            print("\n2  GPU 2:1  /  DPU 2:1", flush=True)
        shared = measure(pool, args.seconds, dashboard, 2, 2, equal_work=not args.uneven)
        revision = pool.change("gpu-fg", 3)
        if not live:
            print(f"\n3  drex share gpu-fg 3  ·  APPLIED r{revision}  /  GPU 3:1  /  DPU 2:1", flush=True)
        changed = measure(pool, args.seconds, dashboard, 3, 3, equal_work=not args.uneven)
        pool.stop()
    if live:
        print("DReX  ·  GPU 01  ·  " + ("CUDA Event" if args.cuda else "CPU simulation"))
        for weight, result in [(2, shared), (3, changed)]:
            print("  " + pool_display.comparison(result["gpu-fg"], result["gpu-bg"], weight, args.uneven))
    print(f"\nPASS  ·  {len(pool.tasks)} tasks stopped  ·  0 active allocations", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cuda", action="store_true", help="run the primary GPU queue on CUDA instead of CPU")
    parser.add_argument("--uneven", action="store_true",
                        help="double the work per foreground GPU batch without changing its weight")
    parser.add_argument("--seconds", type=int, choices=range(1, 21), default=3, metavar="1..20",
                        help="measurement time per stage")
    parser.add_argument("--plain", action="store_true", help="one summary per stage, no terminal controls")
    parser.add_argument("--build", type=Path, default=default_build(), help=argparse.SUPPRESS)
    try:
        install_stop_handler()
        run(parser.parse_args())
    except KeyboardInterrupt:
        print("DReX  ·  Demo interrupted", file=sys.stderr)
        sys.exit(130)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        sys.exit(f"share demo: {error}")
