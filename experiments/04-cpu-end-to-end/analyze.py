#!/usr/bin/env python3
"""Recompute CPU quota acceptance from public task records and device evidence."""

import argparse
import csv
import json
import math
from pathlib import Path
import sys


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate field: {key}")
        result[key] = value
    return result


def validate_config(config):
    """Bound run costs and fix the physical CPU-time acceptance at at most 5%."""
    integers = {"duration_seconds", "window_seconds", "low_share", "high_share", "memory_bytes"}
    if not isinstance(config, dict) or set(config) != integers | {"relative_tolerance"}:
        raise ValueError("unexpected CPU end-to-end configuration fields")
    if any(type(config[key]) is not int or config[key] <= 0 for key in integers):
        raise ValueError("configuration integers must be positive")
    duration, window = config["duration_seconds"], config["window_seconds"]
    if not 30 <= duration <= 600 or duration % window or duration // window < 6:
        raise ValueError("duration must be 30..600 seconds with at least six complete windows")
    if not 0 < config["low_share"] < config["high_share"] < 100:
        raise ValueError("CPU shares must satisfy 0 < low < high < 100")
    if not 16 * 1024**2 <= config["memory_bytes"] <= 1024**3:
        raise ValueError("per-task memory must be 16 MiB..1 GiB")
    tolerance = config["relative_tolerance"]
    if type(tolerance) not in (int, float) or not math.isfinite(tolerance) or not 0 < tolerance <= .05:
        raise ValueError("CPU-time tolerance must be positive and no greater than 5%")
    return config


def read_json(path):
    return json.loads(path.read_text(), object_pairs_hook=unique_object)


def summarize(path, config):
    """Discard boundary windows and measure process CPU seconds / wall seconds."""
    fields = ["window", "start_ns", "end_ns", "iterations", "cpu_ns"]
    with path.open(newline="") as stream:
        reader = csv.DictReader(stream)
        if reader.fieldnames != fields:
            raise ValueError("unexpected CPU measurement CSV schema")
        rows = []
        for index, row in enumerate(reader, 1):
            if set(row) != set(fields):
                raise ValueError("incomplete CPU measurement window")
            value = {key: int(row[key]) for key in fields}
            wall = value["end_ns"] - value["start_ns"]
            expected_ns = config["window_seconds"] * 1_000_000_000
            if (value["window"] != index or value["start_ns"] <= 0 or
                    not 0 < value["cpu_ns"] <= wall or value["iterations"] <= 0 or
                    abs(wall / expected_ns - 1) > .1 or
                    (rows and not 0 <= value["start_ns"] - rows[-1]["end_ns"] <= 100_000_000)):
                raise ValueError("invalid CPU measurement window")
            rows.append(value)
    if len(rows) != config["duration_seconds"] // config["window_seconds"]:
        raise ValueError("missing or excessive CPU measurement windows")
    selected = rows[1:-1]
    # Include CSV flush/sampling gaps, so omitted elapsed time cannot inflate util.
    wall = selected[-1]["end_ns"] - selected[0]["start_ns"]
    return {"window_numbers": [row["window"] for row in selected],
            "observed_cpu_utilization_percent": 100 * sum(row["cpu_ns"] for row in selected) / wall,
            "throughput_iterations_per_second": 1e9 * sum(row["iterations"] for row in selected) / wall}


def task_evidence(directory, name, share, cores, memory, state, config, node_config):
    """Check that public request, active grant and retained placement agree."""
    active = read_json(directory / (name + "-running.json"))
    final = read_json(directory / (name + "-final.json"))
    submitted = read_json(directory / (name + "-submitted.json"))
    duration = config["duration_seconds"] if name in ("low", "high") else 1
    window = config["window_seconds"] if name in ("low", "high") else 1
    start = "start.ns" if name in ("low", "high") else name + "-start.ns"
    argv = [str(Path(node_config["executable_root"]) / "cpu-end-to-end-workload"),
            name, str(duration), str(window), start]
    for record in (submitted, active, final):
        resources = record["spec"]["resources"]
        process = record["spec"]["process"]
        if (record["spec"]["task_id"] != name or int(resources["cpu_core_count"]) != cores or
                int(resources["memory_bytes"]) != memory or
                int(resources["cpu_utilization_percent"]) != share or
                process["argv"] != argv or process["working_directory"] != node_config["workspace_root"] or
                process.get("environment") or record["spec"] != submitted["spec"]):
            raise ValueError(f"{name}: request differs from the experiment")
    allocation = active["allocation"]
    if (active["state"] != "TASK_STATE_RUNNING" or final["state"] != state or
            final.get("allocation") or allocation["node_id"] != "cpu-end-to-end-04" or
            allocation["task_id"] != name or not allocation["allocation_id"] or
            len(allocation["cpu_core_ids"]) != cores or len(set(allocation["cpu_core_ids"])) != cores or
            int(allocation["memory_bytes"]) != memory or int(allocation["cpu_utilization_percent"]) != share):
        raise ValueError(f"{name}: active grant or terminal release is invalid")
    placement = final["placement"]
    for key in ("allocation_id", "node_id", "cpu_core_ids", "memory_bytes", "cpu_utilization_percent"):
        if placement[key] != allocation[key]:
            raise ValueError(f"{name}: terminal placement differs from the running allocation")
    return allocation


def parse_cpu_ids(text):
    """Read one/two-core kernel lists, including the normalized range spelling."""
    cpus = set()
    for item in text.split(","):
        ends = item.split("-")
        if len(ends) not in (1, 2):
            raise ValueError("invalid kernel CPU list")
        first, last = int(ends[0]), int(ends[-1])
        if not 0 <= first <= last < 1_048_576 or last - first > 1:
            raise ValueError("invalid one/two-core kernel CPU list")
        cpus.update(range(first, last + 1))
    return cpus


def kernel_evidence(directory, name, control, grant, node_config):
    """Link a public allocation to its encoded group and namespace-local PID."""
    cores = set(grant["cpu_core_ids"])
    group = Path(node_config["cgroup_root"]) / ("drex-task-" + grant["allocation_id"].encode().hex())
    mount = Path("/sys/fs/cgroup")
    if group.parent == mount or not group.is_relative_to(mount):
        raise ValueError("invalid delegated cgroup root in node configuration")
    if (control["cgroup"] != str(group) or
            control["cpu.max"].split() != [str(int(grant["cpu_utilization_percent"]) * 1000 * len(cores)), "100000"] or
            parse_cpu_ids(control["cpuset.cpus"]) != cores or
            parse_cpu_ids(control["cpuset.cpus.effective"]) != cores or
            control["memory.max"] != str(grant["memory_bytes"]) or control["pids.max"] != "256" or
            type(control["pid"]) is not int or control["pid"] <= 0 or
            int((directory / "workspace" / (name + ".ready")).read_text()) != control["pid"] or
            control["cgroup.procs"].split() != [str(control["pid"])] or
            control["proc_cgroup"].strip() != "0::/" + group.relative_to(mount).as_posix()):
        raise ValueError(f"{name}: kernel readback does not match the Controller grant")


def analyze_directory(directory):
    """Fail closed on absent lifecycle evidence; a completed quota miss is FAIL."""
    config = validate_config(read_json(directory / "config.json"))
    controls = read_json(directory / "cpu-controls.json")
    cleanup = read_json(directory / "cleanup.json")
    node_config = read_json(directory / "node.json")
    node = read_json(directory / "node-ready.json")["node"]
    node_cpus = node["cpu_core_ids"]
    if (node["node_id"] != "cpu-end-to-end-04" or len(node_cpus) != 2 or len(set(node_cpus)) != 2 or
            int(node["memory_bytes"]) != 2 * config["memory_bytes"]):
        raise ValueError("Agent must advertise exactly two delegated CPUs and the complete two-task memory budget")
    summaries, grants = {}, {}
    for name in ("low", "high"):
        share = config[name + "_share"]
        grant = task_evidence(directory, name, share, 1, config["memory_bytes"], "TASK_STATE_SUCCEEDED", config, node_config)
        grants[name] = grant
        control = controls[name]
        kernel_evidence(directory, name, control, grant, node_config)
        summary = summarize(directory / "workspace" / (name + ".csv"), config)
        summary["relative_error_percent"] = abs(summary["observed_cpu_utilization_percent"] / share - 1) * 100
        summaries[name] = summary
    if (grants["low"]["cpu_core_ids"] == grants["high"]["cpu_core_ids"] or
            set(grants["low"]["cpu_core_ids"] + grants["high"]["cpu_core_ids"]) != set(node_cpus) or
            controls["low"]["pid"] == controls["high"]["pid"] or
            controls["low"]["cgroup"] == controls["high"]["cgroup"]):
        raise ValueError("DReX CPU tasks must use distinct processes, groups and exclusive cores")
    for name, state in (("cancel", "TASK_STATE_CANCELED"), ("recovery", "TASK_STATE_SUCCEEDED")):
        grant = task_evidence(directory, name, 100, 2, 2 * config["memory_bytes"], state, config, node_config)
        grants[name] = grant
        kernel_evidence(directory, name, read_json(directory / (name + "-control.json")), grant, node_config)
        if set(grant["cpu_core_ids"]) != set(node_cpus):
            raise ValueError("full-pool capacity was not reusable")
    if len({grant["allocation_id"] for grant in grants.values()}) != 4:
        raise ValueError("distinct tasks must have distinct allocation identities")
    for phase in ("after_completion", "after_cancel", "after_recovery"):
        if cleanup[phase] != {"groups": [], "processes": []}:
            raise ValueError(f"task processes or cgroups remained {phase}")
    checks = {"request_allocation_placement": True, "kernel_quota_readback": True,
              "cpu_time": all(value["relative_error_percent"] <= 100 * config["relative_tolerance"] or
                              math.isclose(value["relative_error_percent"], 100 * config["relative_tolerance"], rel_tol=0, abs_tol=1e-9)
                              for value in summaries.values()),
              "completion_cleanup": True, "cancellation_cleanup": True, "capacity_reuse": True}
    return {"validation_scope": "drex-end-to-end", "drex_end_to_end": True,
            "acceptance_metric": "process-cpu-time", "checks": checks,
            "passed": all(checks.values()), **summaries}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run_directory", type=Path)
    parser.add_argument("--strict", action="store_true")
    args = parser.parse_args()
    try:
        sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
        from role_transport import validate_collected
        validate_collected(args.run_directory)
        result = analyze_directory(args.run_directory)
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.exit(2, f"CPU end-to-end analysis failed: {error}\n")
    print(json.dumps(result, indent=2, allow_nan=False))
    return 1 if args.strict and not result["passed"] else 0


if __name__ == "__main__":
    raise SystemExit(main())
