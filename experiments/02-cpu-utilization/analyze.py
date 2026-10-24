#!/usr/bin/env python3
"""Analyze complete windows inside the two workloads' shared steady interval."""

from __future__ import annotations

import argparse
import csv
import json
import math
from pathlib import Path


def unique_object(pairs: list) -> dict:
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate configuration field: {key}")
        result[key] = value
    return result


def validate_config(config: dict) -> dict:
    integer_fields = {
        "duration_seconds", "window_seconds", "operations_per_iteration", "memory_bytes",
        "warmup_iterations", "low_share", "high_share", "cpu_period_us",
    }
    required = integer_fields | {"relative_tolerance"}
    if not isinstance(config, dict) or not required <= set(config) <= required | {"cpu_layout"}:
        raise ValueError("configuration fields do not match this experiment's schema")
    if config.get("cpu_layout", "exclusive-cores") not in ("shared-core", "exclusive-cores"):
        raise ValueError("cpu_layout must be shared-core or exclusive-cores")
    if any(type(config[key]) is not int or not 0 < config[key] <= 2**31 - 1
           for key in integer_fields):
        raise ValueError("integer configuration values must be positive 32-bit integers")
    duration, window = config["duration_seconds"], config["window_seconds"]
    if duration % window or duration // window < 6:
        raise ValueError("duration must contain at least six complete windows")
    if not 0 < config["low_share"] < config["high_share"] < 100:
        raise ValueError("shares must satisfy 0 < low_share < high_share < 100")
    if config["low_share"] + config["high_share"] != 100:
        raise ValueError("the two shares must sum to 100")
    if config["cpu_period_us"] != 100000:
        raise ValueError("the DReX CPU quota period must be 100000 microseconds")
    tolerance = config["relative_tolerance"]
    if type(tolerance) not in (int, float) or not math.isfinite(tolerance) or not 0 < tolerance <= .05:
        raise ValueError("relative_tolerance must be positive and no greater than 0.05")
    return config


def load_config(path: Path) -> dict:
    return validate_config(json.loads(path.read_text(), object_pairs_hook=unique_object))


def read_windows(path: Path, expected: int) -> list[dict]:
    with path.open(newline="") as stream:
        reader = csv.DictReader(stream)
        fields = ["window", "start_ns", "end_ns", "iterations", "cpu_ns"]
        if reader.fieldnames != fields:
            raise ValueError(f"{path}: unexpected CSV schema")
        result = []
        for index, row in enumerate(reader, 1):
            if set(row) != set(fields):
                raise ValueError(f"{path}: incomplete or extra CSV columns")
            try:
                value = {key: int(row[key]) for key in fields}
            except (TypeError, ValueError) as error:
                raise ValueError(f"{path}: invalid integer in window {index}") from error
            if (value["window"] != index or value["iterations"] <= 0 or value["cpu_ns"] <= 0 or
                    not 0 < value["start_ns"] < value["end_ns"]):
                raise ValueError(f"{path}: invalid window {index}")
            if result and value["start_ns"] < result[-1]["end_ns"]:
                raise ValueError(f"{path}: windows overlap or timestamps go backwards")
            result.append(value)
    if len(result) != expected:
        raise ValueError(f"{path}: expected {expected} windows, got {len(result)}")
    return result


def analyze(low: list[dict], high: list[dict], config: dict) -> dict:
    validate_config(config)
    if min(len(low), len(high)) < 6:
        raise ValueError("at least six windows per workload are required")
    begin = max(low[0]["end_ns"], high[0]["end_ns"])
    end = min(low[-1]["start_ns"], high[-1]["start_ns"])
    if end <= begin:
        raise ValueError("workloads have no shared steady measurement interval")
    summaries = []
    for windows in (low, high):
        selected = [row for row in windows[1:-1]
                    if row["start_ns"] >= begin and row["end_ns"] <= end]
        if len(selected) < 3:
            raise ValueError("fewer than three complete windows in the shared steady interval")
        iterations = sum(row["iterations"] for row in selected)
        nanoseconds = sum(row["end_ns"] - row["start_ns"] for row in selected)
        summaries.append({
            "window_numbers": [row["window"] for row in selected],
            "iterations": iterations,
            "measured_seconds": nanoseconds / 1e9,
            "throughput_iterations_per_second": iterations * 1e9 / nanoseconds,
            "cpu_seconds": sum(row["cpu_ns"] for row in selected) / 1e9,
            "iterations_per_cpu_second": iterations * 1e9 / sum(row["cpu_ns"] for row in selected),
            "observed_cpu_utilization_percent": 100 * sum(row["cpu_ns"] for row in selected) / nanoseconds,
        })
    ratio = (summaries[1]["throughput_iterations_per_second"] /
             summaries[0]["throughput_iterations_per_second"])
    expected = config["high_share"] / config["low_share"]
    tolerance = config["relative_tolerance"]
    lower, upper = expected * (1 - tolerance), expected * (1 + tolerance)
    return {
        "schema_version": 2,
        "cpu_layout": config.get("cpu_layout", "exclusive-cores"),
        "validation_scope": "cgroup-v2-backend" if config.get("cpu_layout") == "shared-core" else "drex-exclusive-cores",
        "drex_end_to_end": config.get("cpu_layout") != "shared-core",
        "shares": [config["low_share"], config["high_share"]],
        "cpu_period_us": config["cpu_period_us"],
        "low": summaries[0], "high": summaries[1],
        "shared_steady_interval_ns": [begin, end],
        "expected_ratio": expected, "observed_ratio": ratio,
        "relative_error_percent": 100 * abs(ratio / expected - 1),
        "tolerance_percent": 100 * tolerance,
        "accepted_ratio_bounds": [lower, upper],
        "passed": lower <= ratio <= upper,
        "sampling": "All complete interior windows inside the shared steady interval.",
    }


def analyze_directory(directory: Path) -> dict:
    config = load_config(directory / "config.json")
    controls = json.loads((directory / "cpu-controls.json").read_text())
    if not isinstance(controls, dict) or any(not isinstance(controls.get(name), dict) for name in ("low", "high")):
        raise ValueError("missing workload kernel-control evidence")
    for name, share in (("low", config["low_share"]), ("high", config["high_share"])):
        maximum = controls[name].get("cpu.max")
        if not isinstance(maximum, str) or maximum.split() != [str(share * 1000), "100000"]:
            raise ValueError(f"{name} task does not have the requested CPU quota")
        ids = controls[name].get("cpu_ids")
        if not isinstance(ids, list) or len(ids) != 1 or type(ids[0]) is not int or ids[0] < 0:
            raise ValueError(f"{name} task must have exactly one allocated CPU")
    if config.get("cpu_layout") == "shared-core":
        if controls["low"]["cpu_ids"] != controls["high"]["cpu_ids"]:
            raise ValueError("both workloads must share exactly the same logical CPU")
        if controls["low"].get("cgroup") == controls["high"].get("cgroup"):
            raise ValueError("each workload must have its own cgroup")
        for name in ("low", "high"):
            control = controls[name]
            cpu = control["cpu_ids"][0]
            if type(cpu) is not int or cpu < 0:
                raise ValueError("invalid shared CPU ID")
            if any(control.get(key) != str(cpu) for key in ("cpuset.cpus", "cpuset.cpus.effective")):
                raise ValueError("kernel CPU sets must match the shared CPU")
            if control.get("memory.max") != str(config["memory_bytes"]) or control.get("cpu.weight") != "100":
                raise ValueError("workload memory limit or CPU weight differs from the experiment")
            if (type(control.get("pid")) is not int or control["pid"] <= 0 or
                    not isinstance(control.get("cgroup.procs"), str) or
                    control["cgroup.procs"].split() != [str(control["pid"])] or
                    not isinstance(control.get("cgroup"), str) or not Path(control["cgroup"]).is_absolute()):
                raise ValueError("missing workload cgroup membership evidence")
        if controls["low"]["pid"] == controls["high"]["pid"]:
            raise ValueError("two distinct workload processes are required")
        processes = json.loads((directory / "processes.json").read_text())
        for name in ("low", "high"):
            process = processes.get(name, {}) if isinstance(processes, dict) else {}
            if (not isinstance(process, dict) or process.get("pid") != controls[name]["pid"] or
                    type(process.get("exit_code")) is not int or process["exit_code"] != 0):
                raise ValueError("both workload processes must complete successfully")
    elif controls["low"]["cpu_ids"] == controls["high"]["cpu_ids"]:
        raise ValueError("the two legacy DReX allocations must reserve distinct CPU cores")
    count = config["duration_seconds"] // config["window_seconds"]
    return analyze(read_windows(directory / "workspace/low.csv", count),
                   read_windows(directory / "workspace/high.csv", count), config)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run_directory", type=Path)
    parser.add_argument("--strict", action="store_true", help="return exit code 1 when measurements fail acceptance")
    args = parser.parse_args()
    try:
        import sys
        sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
        from role_transport import validate_collected
        validate_collected(args.run_directory)
        result = analyze_directory(args.run_directory)
    except (OSError, ValueError, TypeError, KeyError, IndexError, AttributeError) as error:
        parser.exit(2, f"analysis failed: {error}\n")
    print(json.dumps(result, indent=2, allow_nan=False))
    return 1 if args.strict and not result["passed"] else 0


if __name__ == "__main__":
    raise SystemExit(main())
