#!/usr/bin/env python3
"""Measure two capped CPU workloads sharing one core; not DReX end-to-end proof."""

from __future__ import annotations

import argparse
from contextlib import ExitStack
import csv
import fcntl
import hashlib
import json
import os
from pathlib import Path
import platform
import signal
import subprocess
import sys
import tempfile
import time
import traceback

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import experiment_output as output

from analyze import analyze_directory, load_config, validate_config


def write_json(path: Path, value: dict) -> None:
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n")


def command(*args: str) -> str:
    result = subprocess.run(args, text=True, capture_output=True, timeout=15)
    if result.returncode:
        raise RuntimeError(result.stderr.strip() or result.stdout.strip() or f"failed: {args[0]}")
    return result.stdout


def until(description, predicate, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(.2)
    raise RuntimeError(f"{description} timed out")


def parse_cpus(value: str) -> list[int]:
    result = set()
    for item in value.strip().split(","):
        endpoints = item.split("-")
        if not 1 <= len(endpoints) <= 2:
            raise ValueError("invalid CPU set")
        first, last = int(endpoints[0]), int(endpoints[-1])
        if not 0 <= first <= last <= 1048575:
            raise ValueError("invalid CPU range")
        result.update(range(first, last + 1))
    if not result:
        raise ValueError("CPU set is empty")
    return sorted(result)


def select_cpus(available: list[int]) -> list[int]:
    if not available:
        raise ValueError("one available logical CPU is required")
    return [max(available)]


def check_cgroup(root: Path) -> list[int]:
    mount = Path("/sys/fs/cgroup").resolve()
    if root == mount or not root.is_relative_to(mount) or root.stat().st_uid != os.geteuid():
        raise ValueError("cgroup root must be an owned, dedicated subtree below /sys/fs/cgroup")
    if (root / "cgroup.procs").read_text().strip() or any(path.is_dir() for path in root.iterdir()):
        raise ValueError("CPU experiment requires an empty dedicated cgroup root")
    controllers = set((root / "cgroup.controllers").read_text().split())
    if not {"cpu", "cpuset", "memory", "pids"} <= controllers:
        raise ValueError("delegate cpu, cpuset, memory, and pids to the experiment")
    if not os.access(root, os.W_OK) or not os.access(root / "cgroup.subtree_control", os.W_OK):
        raise ValueError("CPU experiment cgroup is not writable")
    available = parse_cpus((root / "cpuset.cpus.effective").read_text())
    if len(available) != 1:
        raise ValueError("dedicate exactly one logical CPU to the shared-core experiment root")
    return available


def remove_cgroup(group):
    if (group / "cgroup.kill").exists():
        (group / "cgroup.kill").write_text("1")
    until("CPU cgroup cleanup", lambda: "populated 0" in (group / "cgroup.events").read_text().splitlines(), 5)
    group.rmdir()


def prepare_cgroups(stack, root, cpu, config):
    (root / "cgroup.subtree_control").write_text("+cpu +cpuset +memory +pids")
    groups = {}
    for name, share in (("low", config["low_share"]), ("high", config["high_share"])):
        group = root / name
        group.mkdir()
        stack.callback(remove_cgroup, group)
        if not (group / "cgroup.kill").is_file():
            raise ValueError("the experiment requires cgroup.kill for scoped cleanup")
        for key, value in {
                "cpuset.mems": (root / "cpuset.mems.effective").read_text().strip(),
                "cpuset.cpus": str(cpu), "cpu.max": f"{share * 1000} 100000",
                "cpu.weight": "100", "memory.max": str(config["memory_bytes"]),
                "memory.swap.max": "0", "pids.max": "256"}.items():
            (group / key).write_text(value)
        groups[name] = group
    return groups


def start(stack, argv, path, cwd):
    output = stack.enter_context(path.open("w"))
    process = subprocess.Popen(argv, cwd=cwd, stdout=output, stderr=subprocess.STDOUT, start_new_session=True)

    def stop():
        if process.poll() is None:
            try:
                os.killpg(process.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(process.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                process.wait(timeout=5)

    stack.callback(stop)
    return process


def require_alive(process, name):
    if process.poll() is not None:
        raise RuntimeError(f"{name} workload exited with {process.returncode}; inspect its log")


def cpu_controls(groups, processes):
    result = {}
    for name, group in groups.items():
        result[name] = {key: (group / key).read_text().strip() for key in
                        ("cpu.max", "cpu.weight", "cpu.stat", "cpuset.cpus", "cpuset.cpus.effective",
                         "memory.max", "cgroup.procs")}
        result[name].update(cpu_ids=parse_cpus(result[name]["cpuset.cpus.effective"]),
                            pid=processes[name].pid, cgroup=str(group))
    return result


def verify_cpu_assignment(controls, cpu):
    for name in ("low", "high"):
        if (controls[name]["cpu_ids"] != [cpu] or
                parse_cpus(controls[name]["cpuset.cpus"]) != [cpu] or
                controls[name]["cgroup.procs"].split() != [str(controls[name]["pid"])]):
            raise RuntimeError(f"{name} workload must run in its own cgroup on shared CPU {cpu}")


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def measure(stack, experiment, workload, run, config, cgroup, cpu):
    groups = prepare_cgroups(stack, cgroup, cpu, config)
    processes = {}
    for name in ("low", "high"):
        processes[name] = start(stack, [sys.executable, "-B", str(experiment / "launch.py"), str(groups[name]),
                                      str(workload), name + ".csv", str(config["duration_seconds"]),
                                      str(config["window_seconds"]), str(config["operations_per_iteration"]),
                                      str(config["warmup_iterations"]), "start.ns", name + ".ready"],
                                run / (name + ".log"), run / "workspace")

    def warmed_up():
        for name, process in processes.items():
            require_alive(process, name)
        return all((run / "workspace" / (name + ".ready")).is_file() for name in processes)

    until("both CPU workloads warming up", warmed_up, 45)
    controls = cpu_controls(groups, processes)
    write_json(run / "cpu-controls.json", controls)
    verify_cpu_assignment(controls, cpu)
    for name, share in (("low", config["low_share"]), ("high", config["high_share"])):
        if controls[name]["cpu.max"].split() != [str(share * 1000), "100000"]:
            raise RuntimeError(f"{name} CPU quota was not applied")
    output.workloads(config, f"CPU {cpu}")
    marker = run / "workspace/start.tmp"
    marker.write_text(str(time.monotonic_ns() + 1_000_000_000) + "\n")
    marker.replace(run / "workspace/start.ns")
    print("\nBoth workloads warmed up; synchronized measurement started.", flush=True)
    deadline = time.monotonic() + config["duration_seconds"] + 20
    displayed = 0
    while time.monotonic() < deadline:
        states = {name: {"pid": process.pid, "exit_code": process.poll()} for name, process in processes.items()}
        write_json(run / "processes.json", states)
        for name, state in states.items():
            if state["exit_code"] not in (None, 0):
                raise RuntimeError(f"{name} workload exited with {state['exit_code']}; inspect its log")
        write_json(run / "cpu-stats-last.json", cpu_controls(groups, processes))
        samples = []
        for name in ("low", "high"):
            with (run / "workspace" / (name + ".csv")).open() as stream:
                samples.append(list(csv.DictReader(stream)))
        count = min(map(len, samples))
        if count > displayed:
            row = [sample[count - 1] for sample in samples]
            try:
                rates = [int(value["iterations"]) * 1e9 / (int(value["end_ns"]) - int(value["start_ns"]))
                         for value in row]
                output.window(count, config["duration_seconds"] // config["window_seconds"], *rates)
                displayed = count
            except (ValueError, TypeError, ZeroDivisionError):
                pass
        if all(state["exit_code"] == 0 for state in states.values()):
            return analyze_directory(run)
        time.sleep(.5)
    raise RuntimeError("CPU workloads did not finish within their time limit")


def run_experiment(config, experiment, root, workload, cgroup, strict=False):
    destination = experiment / "results"
    destination.mkdir(exist_ok=True)
    run = Path(tempfile.mkdtemp(prefix=time.strftime("%Y%m%d-%H%M%S-"), dir=destination))
    (run / "workspace").mkdir()
    write_json(run / "config.json", config)
    result = {"experiment": "02-cpu-utilization", "schema_version": 2, "passed": False, "status": "error",
              "started": time.strftime("%FT%T%z"), "cpu_layout": "shared-core",
              "validation_scope": "cgroup-v2-backend", "drex_end_to_end": False}
    output.header("CPU", "cgroup-v2-backend (not DReX end-to-end)",
                  "cgroup v2 cpu.max (CPU-time ceilings)", config, run)
    devices = "CPU unavailable"
    exit_code = 2
    try:
        with ExitStack() as stack:
            cpus = check_cgroup(cgroup)
            devices = f"CPU {cpus[0]}"
            locks = root / ".cache/experiments"
            locks.mkdir(parents=True, exist_ok=True)
            handle = stack.enter_context((locks / f"cpu-{cpus[0]}.lock").open("a"))
            fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
            write_json(run / "metadata.json", {
                "cpu_ids": cpus, "cpu_layout": "shared-core", "validation_scope": "cgroup-v2-backend",
                "drex_end_to_end": False, "platform": platform.platform(), "python": sys.version,
                "cpuinfo": Path("/proc/cpuinfo").read_text(), "cgroup_root": str(cgroup),
                "drex_revision": command("git", "-C", str(root), "rev-parse", "HEAD").strip(),
                "worktree_status": command("git", "-C", str(root), "status", "--short"),
                "binary_sha256": {str(workload): sha256(workload)},
                "presentation_sha256": sha256(experiment.parent / "experiment_output.py"),
                "source_sha256": {name: sha256(experiment / name) for name in
                                  ("workload.cc", "experiment.py", "analyze.py", "delegate.py", "launch.py", "CMakeLists.txt")},
            })
            measurement = measure(stack, experiment, workload, run, config, cgroup, cpus[0])
        if any(path.is_dir() for path in cgroup.iterdir()):
            raise RuntimeError("CPU task cgroups remain after workload shutdown")
        result.update(measurement)
        result["status"] = "passed" if result["passed"] else "failed"
        exit_code = 1 if strict and not result["passed"] else 0
    except KeyboardInterrupt:
        result.update(status="interrupted", error="operator interrupted the experiment")
        exit_code = 130
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        result["error"] = str(error)
        (run / "error.txt").write_text(traceback.format_exc())
        print(f"ERROR: {error}", file=sys.stderr)
    finally:
        result["execution_status"] = "completed" if result["status"] in ("passed", "failed") else result["status"]
        result["finished"] = time.strftime("%FT%T%z")
        write_json(run / "result.json", result)
        output.outcome(result, config, devices, run)
    return exit_code


def main():
    experiment = Path(__file__).resolve().parent
    root = experiment.parent.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", type=Path, default=experiment / "config.json")
    parser.add_argument("--cgroup-root", type=Path, help="empty, owned single-core cgroup with cpu/cpuset/memory/pids delegation")
    parser.add_argument("--duration-seconds", type=int)
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--strict", action="store_true", help="return exit code 1 when completed measurements fail acceptance")
    args = parser.parse_args()
    try:
        config = load_config(args.config.resolve())
        if args.duration_seconds is not None:
            config["duration_seconds"] = args.duration_seconds
        validate_config(config)
        if config.get("cpu_layout") != "shared-core":
            raise ValueError("new runs require cpu_layout=shared-core; old exclusive-core records remain analyzable")
        workload = experiment / "build/cpu-utilization-workload"
        if not workload.is_file() or not os.access(workload, os.X_OK):
            raise ValueError(f"required executable is unavailable: {workload}")
        if args.check:
            if args.cgroup_root is not None:
                check_cgroup(args.cgroup_root.resolve())
            print("Experiment files/configuration passed; device and runtime readiness are checked on launch.")
            return 0
        if args.cgroup_root is None:
            raise ValueError("--cgroup-root is required; use the temporary scope command in this experiment's README")
        return run_experiment(config, experiment, root, workload, args.cgroup_root.resolve(), args.strict)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        parser.exit(2, f"CPU experiment prerequisite failed: {error}\n")


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt()))
    raise SystemExit(main())
