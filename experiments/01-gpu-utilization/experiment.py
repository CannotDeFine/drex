#!/usr/bin/env python3
"""Run experiment 01 with private services and a fresh directory for every run."""

from __future__ import annotations

from contextlib import ExitStack
import csv
import fcntl
import hashlib
import http.client
import json
import os
from pathlib import Path
import platform
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import traceback

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import experiment_output as output

from analyze import analyze_directory, validate_config


def write_json(path: Path, value: dict) -> None:
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n")


def command(*args: str) -> str:
    result = subprocess.run(args, text=True, capture_output=True, timeout=15)
    if result.returncode:
        raise RuntimeError(result.stderr.strip() or result.stdout.strip() or f"failed: {args[0]}")
    return result.stdout


def client(build: Path, action: str, *args: str, table: bool = False, session=None):
    if session is None:
        raise ValueError("GPU execution requires a separate control-side Client session")
    return session.client(action, args, table)


def until(description: str, predicate, timeout: float):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        try:
            last = predicate()
            if last:
                return last
        except (OSError, subprocess.TimeoutExpired) as error:
            last = str(error)
        time.sleep(.2)
    raise RuntimeError(f"{description} timed out: {last}")


def stop(process: subprocess.Popen) -> None:
    if process.poll() is None:
        process.send_signal(signal.SIGTERM)
        process.wait(timeout=30)


def start(stack: ExitStack, args: list[str], path: Path) -> subprocess.Popen:
    output = stack.enter_context(path.open("w"))
    process = subprocess.Popen(args, stdout=output, stderr=subprocess.STDOUT,
                               start_new_session=True)
    stack.callback(stop, process)
    return process


def require_alive(process: subprocess.Popen, name: str) -> None:
    if process.poll() is not None:
        raise RuntimeError(f"{name} exited with code {process.returncode}; inspect its log")


def sha256(path: Path) -> str:
    result = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            result.update(block)
    return result.hexdigest()


def check_files(root: Path, build: Path, workload: Path) -> None:
    for tool in ("unshare", "ip", "mount", "nvidia-smi"):
        if shutil.which(tool) is None:
            raise ValueError(f"required tool is unavailable: {tool}")
    paths = [build / "agent/drex-agent", workload, root / "scripts/run_node.sh"]
    for path in paths:
        if not path.is_file() or not os.access(path, os.X_OK):
            raise ValueError(f"required executable is unavailable: {path}")


def gpu_inventory() -> dict:
    output = command("nvidia-smi", "--query-gpu=uuid,name,driver_version,compute_cap",
                     "--format=csv,noheader")
    values = list(csv.reader(output.splitlines(), skipinitialspace=True))
    if len(values) != 1 or len(values[0]) != 4:
        raise ValueError("this experiment currently requires exactly one visible NVIDIA GPU")
    return dict(zip(("uuid", "name", "driver_version", "compute_capability"), values[0]))


def lock_gpu(stack: ExitStack, root: Path, gpu: dict) -> None:
    identifier = hashlib.sha256(gpu["uuid"].encode()).hexdigest()
    directory = root / ".cache/experiments"
    directory.mkdir(parents=True, exist_ok=True)
    lock = stack.enter_context((directory / (identifier + ".lock")).open("a"))
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError as error:
        raise ValueError("another experiment in this checkout already owns this GPU") from error
    applications = command("nvidia-smi", "--query-compute-apps=pid,process_name",
                           "--format=csv,noheader").strip()
    if applications:
        raise ValueError(f"GPU compute processes already exist:\n{applications}")


def node_config(run: Path, build: Path, workload: Path, config: dict, session=None) -> dict:
    result = {
        "agent_binary": str(build / "agent/drex-agent"),
        "agent": {
            "controller_address": "127.0.0.1:18070", "node_id": "gpu-utilization-01",
            "listen_address": "127.0.0.1:18063", "advertise_address": "127.0.0.1:18063",
            "heartbeat_interval_ms": 250, "retry_interval_ms": 250,
            "command_poll_timeout_ms": 200, "xsched_up_timeslice_us": config["timeslice_us"],
            "enable_task_execution": True, "workspace_root": str(run / "workspace"),
            "executable_root": str(workload.parent), "state_directory": str(run / "state")},
        "xsched": {"mode": "managed", "port": 50000, "startup_timeout_seconds": 20,
                   "allow_remote_listener": True},
    }
    if session is not None:
        result["agent"].update(
            controller_address=session.plan["controller_address"],
            listen_address=session.plan["device_address"] + ":18063",
            advertise_address=session.plan["device_address"] + ":18063")
    return result


def snapshot(root: Path, experiment: Path, build: Path, workload: Path, gpu: dict, session=None) -> dict:
    sources = ["workload.cu", "completion_pipeline.h", "experiment.py", "analyze.py", "CMakeLists.txt", "build.sh", "run.sh"]
    binaries = [build / "agent/drex-agent", workload]
    cache = workload.parent / "CMakeCache.txt"
    metadata = {
        "gpu": gpu, "platform": platform.platform(), "python": sys.version,
        "validation_scope": "drex-end-to-end", "drex_end_to_end": True,
        "presentation_sha256": sha256(experiment.parent / "experiment_output.py"),
        "drex_revision": command("git", "-C", str(root), "rev-parse", "HEAD").strip(),
        "worktree_status": command("git", "-C", str(root), "status", "--short"),
        "source_sha256": {name: sha256(experiment / name) for name in sources},
        "binary_sha256": {str(path): sha256(path) for path in binaries},
        "xsched_lock": json.loads((root / "cmake/xsched.lock.json").read_text()),
    }
    if cache.is_file():
        metadata["cuda_build_settings"] = [
            line for line in cache.read_text().splitlines()
            if line.startswith(("CMAKE_CUDA_", "CMAKE_BUILD_TYPE:"))]
    return metadata


def capture_queues(run: Path) -> None:
    connection = http.client.HTTPConnection("127.0.0.1", 50000, timeout=2)
    try:
        connection.request("GET", "/xqueues")
        response = connection.getresponse()
        if response.status != 200:
            raise RuntimeError("XSched queue inspection failed")
        write_json(run / "xsched-queues.json", json.loads(response.read()))
    finally:
        connection.close()


def task_records(build: Path, run: Path, session=None) -> list[dict]:
    records = [client(build, "get", name, session=session) for name in ("low", "high")]
    for name, record in zip(("low", "high"), records):
        write_json(run / (name + "-latest.json"), record)
        if record.get("state") in ("TASK_STATE_FAILED", "TASK_STATE_EXPIRED", "TASK_STATE_CANCELED"):
            raise RuntimeError(f"{name} task ended unexpectedly: {record.get('status_message', record)}")
    return records


def live_window(path: Path) -> tuple[int, float] | None:
    try:
        with path.open() as stream:
            samples = list(csv.DictReader(stream))
        if samples:
            row = samples[-1]
            seconds = (int(row["end_ns"]) - int(row["start_ns"])) / 1e9
            return int(row["window"]), int(row["iterations"]) / seconds
    except (OSError, ValueError, TypeError, KeyError, ZeroDivisionError):
        pass
    return None


def measure(stack: ExitStack, root: Path, build: Path, workload: Path,
            run: Path, config: dict, session=None) -> dict:
    def controller_ready():
        try:
            return client(build, "nodes", session=session) is not None
        except RuntimeError:
            return False

    until("Controller startup", controller_ready, 20)
    node = start(stack, [str(root / "scripts/run_node.sh"), "--config=" + str(run / "node.json")],
                 run / "node.log")

    def agent_ready():
        require_alive(node, "Node launcher")
        nodes = client(build, "nodes", session=session).get("nodes", [])
        return nodes[0] if nodes and nodes[0].get("node", {}).get("accepts_tasks") else None

    inventory = until("GPU Agent startup", agent_ready, 40)
    write_json(run / "node-ready.json", inventory)
    descriptor = inventory["node"]
    if (descriptor.get("execution_model_version") != 1 or
            int(descriptor.get("cpu_core_count", 0)) or int(descriptor.get("memory_bytes", 0))):
        raise RuntimeError("GPU-only admission must not reserve host CPU or memory")
    for name, share in (("low", config["low_share"]), ("high", config["high_share"])):
        record = client(
            build, "submit", "--task_id=" + name,
            "--working_directory=" + str(run / "workspace"),
            "--gpu_count=1", "--gpu_profile=nvidia-gpu", f"--gpu_share={share}",
            f"--lease_duration_ms={(config['duration_seconds'] + 90) * 1000}", "--", str(workload),
            name + ".csv", str(config["duration_seconds"]), str(config["window_seconds"]),
            str(config["vector_size"]), str(config["kernels_per_iteration"]),
            str(config["warmup_iterations"]), "start.ns", name + ".ready", str(config["in_flight_iterations"]), session=session)
        write_json(run / (name + "-submitted.json"), record)
        resources = record["spec"]["resources"]
        if int(resources.get("cpu_core_count", 0)) or int(resources.get("memory_bytes", 0)):
            raise RuntimeError("GPU task unexpectedly requested host resources")

    def warmed_up():
        require_alive(node, "Node launcher")
        records = task_records(build, run, session=session)
        return (all(record.get("state") == "TASK_STATE_RUNNING" for record in records) and
                all((run / "workspace" / (name + ".ready")).is_file() for name in ("low", "high")))

    until("both workloads warming up", warmed_up, 45)
    capture_queues(run)
    marker = run / "workspace/start.tmp"
    marker.write_text(str(time.monotonic_ns() + 1_000_000_000) + "\n")
    marker.replace(run / "workspace/start.ns")
    output.workloads(config, "GPU shared")
    print("\nBoth workloads warmed up; synchronized measurement started.", flush=True)
    deadline = time.monotonic() + config["duration_seconds"] + 20
    displayed = 0
    while time.monotonic() < deadline:
        require_alive(node, "Node launcher")
        records = task_records(build, run, session=session)
        latest = [live_window(run / "workspace" / (name + ".csv")) for name in ("low", "high")]
        if all(latest) and latest[0][0] == latest[1][0] and latest[0][0] > displayed:
            displayed = latest[0][0]
            output.window(displayed, config["duration_seconds"] // config["window_seconds"], latest[0][1], latest[1][1])
        if all(record.get("state") == "TASK_STATE_SUCCEEDED" for record in records):
            (run / "tasks-final.txt").write_text(client(build, "tasks", table=True, session=session))
            return analyze_directory(run)
        time.sleep(.5)
    raise RuntimeError("workloads did not finish within the measurement time limit")


def run_experiment(config: dict, experiment: Path, root: Path,
                   build: Path, workload: Path, strict=False, session=None) -> int:
    results = session.results if session is not None else experiment / "results"
    results.mkdir(exist_ok=True)
    run = Path(tempfile.mkdtemp(prefix=time.strftime("%Y%m%d-%H%M%S-"), dir=results))
    if session is not None:
        session.record_run(run)
    (run / "workspace").mkdir()
    (run / "state").mkdir()
    write_json(run / "config.json", config)
    write_json(run / "node.json", node_config(run, build, workload, config, session=session))
    result = {"schema_version": 1, "experiment": "01-gpu-utilization",
              "workload_mode": config["workload_mode"],
              "validation_scope": "drex-end-to-end", "drex_end_to_end": True,
              "status": "error", "passed": False, "started": time.strftime("%FT%T%z")}
    output.header("GPU", "drex-end-to-end", f"XSched UP weights (not utilization caps); timeslice={config['timeslice_us']}us",
                  config, run)
    exit_code = 2
    try:
        with ExitStack() as stack:
            gpu = gpu_inventory()
            lock_gpu(stack, root, gpu)
            write_json(run / "metadata.json", snapshot(root, experiment, build, workload, gpu, session=session))
            (run / "preflight.log").write_text(command(
                str(root / "scripts/run_node.sh"), "--config=" + str(run / "node.json"), "--check"))
            measurement = measure(stack, root, build, workload, run, config, session=session)
        result.update(measurement)
        result["status"] = "passed" if measurement["passed"] else "failed"
        exit_code = 1 if strict and not result["passed"] else 0
    except KeyboardInterrupt:
        result.update(status="interrupted", error="operator interrupted the experiment")
        exit_code = 130
        print("Interrupted; test process cleanup completed.", file=sys.stderr)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        result["error"] = str(error)
        (run / "error.txt").write_text(traceback.format_exc())
        print(f"ERROR: {error}", file=sys.stderr)
    finally:
        if session is not None:
            result["execution_topology"] = {"roles_separated": True, "transport": session.plan["transport"],
                                            "measurement_clock": "device-monotonic"}
        result["execution_status"] = "completed" if result["status"] in ("passed", "failed") else result["status"]
        result["finished"] = time.strftime("%FT%T%z")
        write_json(run / "result.json", result)
        output.outcome(result, config, "GPU shared", run)
    return exit_code


def main() -> int:
    from topology import main as run_topology
    return run_topology(["gpu", *sys.argv[1:]])


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt()))
    raise SystemExit(main())
