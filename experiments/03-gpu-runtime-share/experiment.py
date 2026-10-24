#!/usr/bin/env python3
"""Run experiment 03 with private services and a fresh directory for every run."""

from __future__ import annotations

import argparse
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

from analyze import analyze_directory, check_running, identity, load_config, queue_identity, validate_config


def write_json(path: Path, value: dict) -> None:
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n")


def command(*args: str) -> str:
    result = subprocess.run(args, text=True, capture_output=True, timeout=15)
    if result.returncode:
        raise RuntimeError(result.stderr.strip() or result.stdout.strip() or f"failed: {args[0]}")
    return result.stdout


def client(build: Path, action: str, *args: str, table: bool = False):
    output = command(str(build / "client/drex"), action,
                     "--controller_address=127.0.0.1:18070", "--rpc_timeout_ms=5000",
                     "--output=table" if table else "--output=json", *args)
    return output if table else json.loads(output)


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
    for path in (build / "controller/drex-controller", build / "client/drex",
                 build / "agent/drex-agent", workload, root / "scripts/run_node.sh"):
        if not path.is_file() or not os.access(path, os.X_OK):
            raise ValueError(f"required executable is unavailable: {path}")


def prepare_namespace() -> None:
    if os.getpid() != 1:
        raise ValueError("experiment must be PID 1 in the supplied private namespace")
    links = json.loads(command("ip", "-json", "link"))
    if [link["ifname"] for link in links] != ["lo"]:
        raise ValueError("experiment network must contain only loopback")
    if len(Path("/proc/sysvipc/msg").read_text().splitlines()) != 1:
        raise ValueError("experiment IPC namespace must be empty")
    command("ip", "link", "set", "lo", "up")
    command("mount", "-t", "tmpfs", "-o", "mode=1777", "tmpfs", "/dev/shm")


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


def node_config(run: Path, build: Path, workload: Path, config: dict) -> dict:
    return {
        "agent_binary": str(build / "agent/drex-agent"),
        "agent": {
            "controller_address": "127.0.0.1:18070", "node_id": "gpu-runtime-share-03",
            "listen_address": "127.0.0.1:18063", "advertise_address": "127.0.0.1:18063",
            "heartbeat_interval_ms": 250, "retry_interval_ms": 250,
            "command_poll_timeout_ms": 200, "xsched_up_timeslice_us": config["timeslice_us"],
            "enable_task_execution": True, "workspace_root": str(run / "workspace"),
            "executable_root": str(workload.parent), "state_directory": str(run / "state")},
        "xsched": {"mode": "managed", "port": 50000, "startup_timeout_seconds": 20,
                   "allow_remote_listener": True},
    }


def snapshot(root: Path, experiment: Path, build: Path, workload: Path, gpu: dict) -> dict:
    sources = ["workload.cu", "completion_pipeline.h", "experiment.py", "analyze.py", "CMakeLists.txt", "build.sh", "run.sh"]
    binaries = [build / "controller/drex-controller", build / "agent/drex-agent",
                build / "client/drex", workload]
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


def capture_queues(run: Path, name="xsched-queues.json") -> dict:
    connection = http.client.HTTPConnection("127.0.0.1", 50000, timeout=2)
    try:
        connection.request("GET", "/xqueues")
        response = connection.getresponse()
        if response.status != 200:
            raise RuntimeError("XSched queue inspection failed")
        value = json.loads(response.read())
        write_json(run / name, value)
        return value
    finally:
        connection.close()


def task_records(build: Path, run: Path) -> list[dict]:
    records = [client(build, "get", name) for name in ("low", "high")]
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


def process_snapshot(run):
    result = {}
    for name in ("low", "high"):
        pid = int((run / "workspace" / (name + ".ready")).read_text())
        if pid <= 1:
            raise ValueError("invalid workload PID")
        stat = Path(f"/proc/{pid}/stat").read_text()
        start_ticks = int(stat[stat.rfind(")") + 2:].split()[19])
        result[name] = {"pid": pid, "start_ticks": start_ticks}
    return result


def apply_update(build, run, transition, name, old, target, timeout, alive):
    record = client(build, "get", name)
    expected = identity(transition["initial_records"][name])
    check_running(record, expected, old)
    previous_revision = int(record.get("compute_share_update", {}).get("revision", 0))
    event = {"task": name, "previous": old, "target": target, "requested_ns": time.monotonic_ns()}
    transition["updates"].append(event)
    write_json(run / "switch.json", transition)
    print(f"\nSwitch: {name} {old}/100 -> {target}/100; waiting for Agent application", flush=True)
    response = client(build, "share", name, f"--compute_share={target}",
                      "--resource_id=" + expected["resource_id"], f"--expected_revision={previous_revision}")
    event["response"] = response
    revision = int(response.get("compute_share_update", {}).get("revision", 0))
    if revision <= previous_revision or identity(response) != expected:
        raise ValueError("share response did not identify a new update on the original allocation")
    event["revision"] = revision
    write_json(run / "switch.json", transition)
    deadline = event["requested_ns"] + timeout * 1_000_000_000
    while time.monotonic_ns() < deadline:
        alive()
        record = client(build, "get", name)
        update = record.get("compute_share_update", {})
        if record.get("state") != "TASK_STATE_RUNNING" or identity(record) != expected:
            raise ValueError("workload stopped or changed allocation during runtime update")
        if (int(update.get("revision", 0)) != revision or
                update.get("state") not in ("TASK_COMPUTE_SHARE_UPDATE_STATE_PENDING", "TASK_COMPUTE_SHARE_UPDATE_STATE_APPLIED")):
            raise ValueError(f"runtime share update rejected or superseded: {update}")
        if update["state"] == "TASK_COMPUTE_SHARE_UPDATE_STATE_APPLIED":
            check_running(record, expected, target, revision)
            if update.get("previous_utilization_percent") != old:
                raise ValueError("applied update previous share differs from the request")
            observed = time.monotonic_ns()
            if observed > deadline:
                break
            event.update(applied_observed_ns=observed, applied_record=record)
            write_json(run / "switch.json", transition)
            print(f"Applied: {name} revision={revision} share={target}/100", flush=True)
            return
        time.sleep(.2)
    raise RuntimeError(f"{name} runtime share update application timed out")


def switch_shares(build, run, config, transition, alive):
    transition["switch_started_ns"] = time.monotonic_ns()
    transition["updates"] = []
    write_json(run / "switch.json", transition)
    apply_update(build, run, transition, "high", config["high_share"], config["low_share"],
                 config["update_timeout_seconds"], alive)
    apply_update(build, run, transition, "low", config["low_share"], config["high_share"],
                 config["update_timeout_seconds"], alive)
    transition["switch_completed_ns"] = time.monotonic_ns()
    transition["final_records"] = dict(zip(("low", "high"), task_records(build, run)))
    transition["processes_after"] = process_snapshot(run)
    transition["queues_after"] = capture_queues(run, "xsched-queues-after.json")
    queue_identity(transition["queues_after"], transition["processes_after"])
    write_json(run / "switch.json", transition)
    swapped = dict(config, low_share=config["high_share"], high_share=config["low_share"])
    output.workloads(swapped, "GPU shared")
    print(f"Switch acknowledged; excluding {config['settle_seconds']}s of settling from acceptance.", flush=True)


def measure(stack: ExitStack, root: Path, build: Path, workload: Path,
            run: Path, config: dict) -> dict:
    controller = start(stack, [str(build / "controller/drex-controller"),
                               "--listen_address=127.0.0.1:18070"], run / "controller.log")

    def controller_ready():
        require_alive(controller, "Controller")
        try:
            return client(build, "nodes") is not None
        except RuntimeError:
            return False

    until("Controller startup", controller_ready, 20)
    node = start(stack, [str(root / "scripts/run_node.sh"), "--config=" + str(run / "node.json")],
                 run / "node.log")

    def agent_ready():
        require_alive(node, "Node launcher")
        nodes = client(build, "nodes").get("nodes", [])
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
            str(config["warmup_iterations"]), "start.ns", name + ".ready", str(config["in_flight_iterations"]))
        write_json(run / (name + "-submitted.json"), record)
        resources = record["spec"]["resources"]
        if int(resources.get("cpu_core_count", 0)) or int(resources.get("memory_bytes", 0)):
            raise RuntimeError("GPU task unexpectedly requested host resources")

    def warmed_up():
        require_alive(node, "Node launcher")
        records = task_records(build, run)
        return (all(record.get("state") == "TASK_STATE_RUNNING" for record in records) and
                all((run / "workspace" / (name + ".ready")).is_file() for name in ("low", "high")))

    until("both workloads warming up", warmed_up, 45)
    initial = dict(zip(("low", "high"), task_records(build, run)))
    processes = process_snapshot(run)
    queues = capture_queues(run, "xsched-queues-before.json")
    queue_identity(queues, processes)
    transition = {"initial_records": initial, "processes_before": processes, "queues_before": queues}
    marker = run / "workspace/start.tmp"
    transition["measurement_start_ns"] = time.monotonic_ns() + 1_000_000_000
    marker.write_text(str(transition["measurement_start_ns"]) + "\n")
    marker.replace(run / "workspace/start.ns")
    output.workloads(config, "GPU shared")
    print("Task names low/high stay fixed when their shares reverse.", flush=True)
    print("\nBoth workloads warmed up; synchronized measurement started.", flush=True)
    deadline = time.monotonic() + config["duration_seconds"] + 20
    displayed = 0
    while time.monotonic() < deadline:
        require_alive(controller, "Controller")
        require_alive(node, "Node launcher")
        records = task_records(build, run)
        if ("switch_completed_ns" not in transition and
                time.monotonic_ns() >= transition["measurement_start_ns"] + config["switch_seconds"] * 1_000_000_000):
            def alive():
                require_alive(controller, "Controller")
                require_alive(node, "Node launcher")
            switch_shares(build, run, config, transition, alive)
        latest = [live_window(run / "workspace" / (name + ".csv")) for name in ("low", "high")]
        if all(latest) and latest[0][0] == latest[1][0] and latest[0][0] > displayed:
            displayed = latest[0][0]
            output.window(displayed, config["duration_seconds"] // config["window_seconds"], latest[0][1], latest[1][1])
        if all(record.get("state") == "TASK_STATE_SUCCEEDED" for record in records):
            (run / "tasks-final.txt").write_text(client(build, "tasks", table=True))
            return analyze_directory(run)
        time.sleep(.5)
    raise RuntimeError("workloads did not finish within the measurement time limit")


def run_experiment(config: dict, experiment: Path, root: Path,
                   build: Path, workload: Path, strict=False) -> int:
    results = experiment / "results"
    results.mkdir(exist_ok=True)
    run = Path(tempfile.mkdtemp(prefix=time.strftime("%Y%m%d-%H%M%S-"), dir=results))
    (run / "workspace").mkdir()
    (run / "state").mkdir()
    write_json(run / "config.json", config)
    write_json(run / "node.json", node_config(run, build, workload, config))
    result = {"schema_version": 1, "experiment": "03-gpu-runtime-share",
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
            write_json(run / "metadata.json", snapshot(root, experiment, build, workload, gpu))
            (run / "preflight.log").write_text(command(
                str(root / "scripts/run_node.sh"), "--config=" + str(run / "node.json"), "--check"))
            measurement = measure(stack, root, build, workload, run, config)
        result.update(measurement)
        result["status"] = "passed" if measurement["passed"] else "failed"
        exit_code = 1 if strict and not result["passed"] else 0
    except KeyboardInterrupt:
        result.update(status="interrupted", error="operator interrupted the experiment")
        exit_code = 130
        print("Interrupted; test process cleanup completed.", file=sys.stderr)
    except (OSError, ValueError, RuntimeError, KeyError, TypeError, IndexError, subprocess.SubprocessError) as error:
        result["error"] = str(error)
        (run / "error.txt").write_text(traceback.format_exc())
        print(f"ERROR: {error}", file=sys.stderr)
    finally:
        result["execution_status"] = "completed" if result["status"] in ("passed", "failed") else result["status"]
        result["finished"] = time.strftime("%FT%T%z")
        write_json(run / "result.json", result)
        output.outcome(result, config, "GPU shared", run)
    return exit_code


def main() -> int:
    experiment = Path(__file__).resolve().parent
    root = experiment.parent.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", type=Path, default=experiment / "config.json")
    parser.add_argument("--drex-build-dir", type=Path, default=root / "build/standard")
    parser.add_argument("--timeslice-us", type=int, help="override the recorded UP timeslice")
    parser.add_argument("--duration-seconds", type=int, help="override the recorded duration")
    parser.add_argument("--switch-seconds", type=int, help="override when the running workloads exchange shares")
    parser.add_argument("--in-flight-iterations", type=int, help="number of completion-tracked batches kept queued (2..64)")
    parser.add_argument("--check", action="store_true", help="validate files and settings without starting services")
    parser.add_argument("--strict", action="store_true", help="return exit code 1 when completed measurements fail acceptance")
    parser.add_argument("--inside-namespace", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    try:
        config = load_config(args.config.resolve())
        if args.timeslice_us is not None:
            config["timeslice_us"] = args.timeslice_us
        if args.duration_seconds is not None:
            config["duration_seconds"] = args.duration_seconds
            config["switch_seconds"] = args.duration_seconds // 2
        if args.switch_seconds is not None:
            config["switch_seconds"] = args.switch_seconds
        if args.in_flight_iterations is not None:
            config["in_flight_iterations"] = args.in_flight_iterations
        validate_config(config)
        if config.get("workload_mode") != "event-pipeline-v2":
            raise ValueError("new runs require event-pipeline-v2; historical synchronized records remain analyzable")
        build = args.drex_build_dir.resolve()
        workload = experiment / "build/runtime-share-workload"
        check_files(root, build, workload)
        if args.check:
            print("Experiment files/configuration passed; device and runtime readiness are checked on launch.")
            return 0
        if not args.inside_namespace:
            argv = ["unshare", "--user", "--map-root-user", "--net", "--ipc", "--pid", "--fork",
                    "--kill-child", "--mount-proc", sys.executable, "-B", str(Path(__file__).resolve()),
                    "--inside-namespace", *sys.argv[1:]]
            os.execvp(argv[0], argv)
        prepare_namespace()
        return run_experiment(config, experiment, root, build, workload, args.strict)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        parser.exit(2, f"experiment prerequisite failed: {error}\n")


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt()))
    raise SystemExit(main())
