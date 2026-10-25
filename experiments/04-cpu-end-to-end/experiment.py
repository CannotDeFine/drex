#!/usr/bin/env python3
"""Device-side CPU acceptance through a separately hosted public DReX Client."""

from contextlib import ExitStack
import csv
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
from analyze import analyze_directory, validate_config


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n")


def parse_cpus(text):
    """Parse bounded Linux CPU lists for dedicated subtree validation."""
    result = set()
    for item in text.strip().split(","):
        ends = item.split("-")
        if not 1 <= len(ends) <= 2:
            raise ValueError("invalid CPU set")
        first, last = int(ends[0]), int(ends[-1])
        if not 0 <= first <= last < 1_048_576:
            raise ValueError("invalid CPU range")
        result.update(range(first, last + 1))
    if not result:
        raise ValueError("CPU set must not be empty")
    return sorted(result)


def check_cgroup(root):
    """Refuse existing task groups; the Agent alone configures quota enforcement."""
    mount = Path("/sys/fs/cgroup")
    if (root == mount or not root.is_relative_to(mount) or root.stat().st_uid != os.geteuid() or
            not os.access(root / "cgroup.subtree_control", os.W_OK)):
        raise ValueError("CPU acceptance requires an owned writable dedicated cgroup subtree")
    if (root / "cgroup.procs").read_text().strip() or any(path.is_dir() for path in root.iterdir()):
        raise ValueError("CPU acceptance requires an empty cgroup root; never use a live Agent root")
    if not {"cpu", "cpuset", "memory", "pids"} <= set((root / "cgroup.controllers").read_text().split()):
        raise ValueError("delegate cpu, cpuset, memory, and pids")
    cpus = parse_cpus((root / "cpuset.cpus.effective").read_text())
    if len(cpus) != 2:
        raise ValueError("dedicate exactly two logical CPUs to CPU end-to-end acceptance")
    return cpus


def check_files(root, build, workload):
    for path in (build / "agent/drex-agent", workload):
        if not path.is_file() or not os.access(path, os.X_OK):
            raise ValueError(f"device executable is unavailable: {path}")


def until(description, predicate, timeout=30):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = predicate()
        if value:
            return value
        time.sleep(.2)
    raise RuntimeError(f"{description} timed out")


def stop_agent(process):
    """Allow the owned Agent to clean up all task cgroups before ending its role."""
    if process.poll() is None:
        process.send_signal(signal.SIGTERM)
        process.wait(timeout=30)
        if process.returncode != 0:
            raise RuntimeError(f"Agent shutdown failed: {process.returncode}")


def capture_control(root, run, name):
    """Bind namespace-local process membership to the Agent-created kernel group."""
    pid = int((run / "workspace" / (name + ".ready")).read_text())
    if pid <= 0:
        raise ValueError("invalid workload PID")
    membership = (Path("/proc") / str(pid) / "cgroup").read_text()
    lines = [line.split(":", 2) for line in membership.splitlines()]
    unified = [line[2] for line in lines if len(line) == 3 and line[:2] == ["0", ""]]
    if len(unified) != 1:
        raise ValueError("workload must belong to one cgroup v2 hierarchy")
    group = (Path("/sys/fs/cgroup") / unified[0].lstrip("/")).resolve()
    if group.parent != root or not group.name.startswith("drex-task-"):
        raise ValueError("workload must be attached beneath the exclusive Agent task root")
    result = {key: (group / key).read_text().strip()
              for key in ("cpu.max", "cpuset.cpus", "cpuset.cpus.effective", "cpu.stat",
                          "memory.max", "pids.max", "cgroup.procs")}
    result.update(pid=pid, cgroup=str(group), proc_cgroup=membership,
                  cpu_ids=parse_cpus(result["cpuset.cpus.effective"]))
    return result


def wait_clean(root, pids):
    """Read back absence of task groups and original processes; never delete them."""
    def snapshot():
        value = {"groups": sorted(path.name for path in root.iterdir() if path.is_dir()),
                 "processes": [pid for pid in pids if (Path("/proc") / str(pid)).exists()]}
        return value if value == {"groups": [], "processes": []} else None
    return until("Agent process and cgroup cleanup", snapshot)


def barrier(run, name):
    marker = run / "workspace" / (name + ".tmp")
    marker.write_text(str(time.monotonic_ns() + 1_000_000_000) + "\n")
    marker.replace(run / "workspace" / name)


def measure(stack, build, workload, run, config, session, cgroup):
    """Only public Client operations create, cancel and inspect allocations."""
    def client(action, *args, table=False):
        return session.client(action, args, table)

    def controller_ready():
        try:
            return client("nodes") is not None
        except RuntimeError:
            return False
    until("Controller startup", controller_ready)
    log = stack.enter_context((run / "agent.log").open("w"))
    agent_config = json.loads((run / "node.json").read_text())
    process = subprocess.Popen([str(build / "agent/drex-agent"),
                                *[f"--{key}={str(value).lower() if isinstance(value, bool) else value}"
                                  for key, value in agent_config.items()]],
                               stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
    stack.callback(stop_agent, process)

    def alive():
        if process.poll() is not None:
            raise RuntimeError(f"Agent exited with {process.returncode}; inspect agent.log")

    def ready():
        alive()
        nodes = client("nodes").get("nodes", [])
        return nodes[0] if len(nodes) == 1 and nodes[0].get("node", {}).get("accepts_tasks") else None
    write_json(run / "node-ready.json", until("CPU Agent startup", ready))

    def submit(name, share, cores=1, duration=None, start="start.ns"):
        record = client("submit", f"--task_id={name}", "--working_directory=" + str(run / "workspace"),
                        f"--cpu_core_count={cores}", f"--memory_bytes={config['memory_bytes'] * cores}",
                        f"--cpu_util={share}", f"--lease_duration_ms={(config['duration_seconds'] + 120) * 1000}",
                        "--", str(workload), name, str(duration or config["duration_seconds"]),
                        str(1 if duration else config["window_seconds"]), start)
        write_json(run / (name + "-submitted.json"), record)

    def running(name):
        alive()
        record = client("get", name)
        if record.get("state") in ("TASK_STATE_FAILED", "TASK_STATE_EXPIRED", "TASK_STATE_CANCELED", "TASK_STATE_SUCCEEDED"):
            raise RuntimeError(f"{name} ended before measurement: {record}")
        if record.get("state") == "TASK_STATE_RUNNING" and (run / "workspace" / (name + ".ready")).exists():
            write_json(run / (name + "-running.json"), record)
            return record
        return None

    def terminal(name, expected):
        alive()
        record = client("get", name)
        state = record.get("state")
        if state in ("TASK_STATE_SUCCEEDED", "TASK_STATE_FAILED", "TASK_STATE_CANCELED", "TASK_STATE_EXPIRED"):
            write_json(run / (name + "-final.json"), record)
            if state != expected:
                raise RuntimeError(f"{name} ended unexpectedly: {record}")
            return record
        return None

    for name in ("low", "high"):
        submit(name, config[name + "_share"])
    controls = {}
    for name in ("low", "high"):
        until(name + " warming up", lambda name=name: running(name), 45)
        controls[name] = capture_control(cgroup, run, name)
    write_json(run / "cpu-controls.json", controls)
    devices = {name: "CPU " + str(controls[name]["cpu_ids"][0]) for name in controls}
    output.workloads(config, devices)
    barrier(run, "start.ns")
    print("\nBoth DReX workloads warmed up; CPU-time measurement started.", flush=True)
    displayed = 0
    deadline = time.monotonic() + config["duration_seconds"] + 30
    while time.monotonic() < deadline:
        alive()
        session.heartbeat()
        samples = []
        for name in ("low", "high"):
            with (run / "workspace" / (name + ".csv")).open() as stream:
                # A writer may be between its header write and first flush.
                samples.append([row for row in csv.DictReader(stream) if None not in row.values()])
        count = min(map(len, samples))
        if count > displayed:
            rates = [int(rows[count - 1]["iterations"]) * 1e9 /
                     (int(rows[count - 1]["end_ns"]) - int(rows[count - 1]["start_ns"])) for rows in samples]
            output.window(count, config["duration_seconds"] // config["window_seconds"], *rates)
            displayed = count
        if all([terminal(name, "TASK_STATE_SUCCEEDED") for name in ("low", "high")]):
            break
        time.sleep(.5)
    else:
        raise RuntimeError("DReX CPU workloads did not finish in time")
    cleanup = {"after_completion": wait_clean(cgroup, [value["pid"] for value in controls.values()])}
    write_json(run / "cleanup.json", cleanup)

    # Reclaim the entire pool twice: completion -> cancellation -> normal completion.
    for name, expected in (("cancel", "TASK_STATE_CANCELED"), ("recovery", "TASK_STATE_SUCCEEDED")):
        submit(name, 100, cores=2, duration=1, start=name + "-start.ns")
        until(name + " full-pool allocation", lambda: running(name))
        control = capture_control(cgroup, run, name)
        write_json(run / (name + "-control.json"), control)
        if name == "cancel":
            client("cancel", name)
        else:
            barrier(run, name + "-start.ns")
        until(name + " terminal report", lambda: terminal(name, expected))
        cleanup["after_cancel" if name == "cancel" else "after_recovery"] = wait_clean(cgroup, [control["pid"]])
        write_json(run / "cleanup.json", cleanup)
    (run / "tasks-final.txt").write_text(client("tasks", table=True))
    return analyze_directory(run), devices


def run_experiment(config, experiment, root, build, workload, strict=False, session=None):
    if session is None:
        raise ValueError("CPU end-to-end acceptance requires separate control and device roles")
    run = Path(tempfile.mkdtemp(prefix=time.strftime("%Y%m%d-%H%M%S-"), dir=session.results))
    session.record_run(run)
    (run / "workspace").mkdir()
    write_json(run / "config.json", config)
    result = {"experiment": "04-cpu-end-to-end", "schema_version": 1, "status": "error", "passed": False,
              "validation_scope": "drex-end-to-end", "drex_end_to_end": True}
    devices = "CPU unavailable"
    output.header("CPU", "drex-end-to-end / exclusive cores", "cgroup v2 cpu.max; acceptance: CPU time", config, run)
    code = 2
    try:
        cgroup = Path(session.plan["cgroup_root"]).resolve()
        cpus = check_cgroup(cgroup)
        if (cgroup / "memory.max").read_text().strip() != str(2 * config["memory_bytes"]):
            raise ValueError("dedicated pool memory.max must equal twice the configured per-task memory budget")
        write_json(run / "node.json", {
            "controller_address": session.plan["controller_address"], "node_id": "cpu-end-to-end-04",
            "listen_address": session.plan["device_address"] + ":18063",
            "advertise_address": session.plan["device_address"] + ":18063",
            "enable_task_execution": True, "scheduling_backend": "none",
            "workspace_root": str(run / "workspace"), "executable_root": str(workload.parent),
            "state_directory": str(run / "state"), "cgroup_root": str(cgroup), "task_pids_limit": 256,
            "heartbeat_interval_ms": 250, "retry_interval_ms": 250, "command_poll_timeout_ms": 200})
        write_json(run / "metadata.json", {
            "platform": platform.platform(), "cpu_ids": cpus, "clock_domain": "device-monotonic",
            "validation_scope": "drex-end-to-end", "acceptance_metric": "process-cpu-time",
            "binary_sha256": {str(path): hashlib.sha256(path.read_bytes()).hexdigest()
                              for path in (workload, build / "agent/drex-agent")}})
        with ExitStack() as stack:
            measured, devices = measure(stack, build, workload, run, config, session, cgroup)
        result.update(measured, status="passed" if measured["passed"] else "failed")
        code = 1 if strict and not measured["passed"] else 0
    except KeyboardInterrupt:
        result.update(status="interrupted", error="operator interrupted CPU acceptance")
        code = 130
    except (OSError, ValueError, RuntimeError, KeyError, TypeError, subprocess.SubprocessError) as error:
        result["error"] = str(error)
        (run / "error.txt").write_text(traceback.format_exc())
        print(f"ERROR: {error}", file=sys.stderr)
    finally:
        result["execution_status"] = "completed" if result["status"] in ("passed", "failed") else result["status"]
        write_json(run / "result.json", result)
        output.outcome(result, config, devices, run)
    return code
