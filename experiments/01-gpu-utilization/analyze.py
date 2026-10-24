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
        "duration_seconds", "window_seconds", "vector_size", "kernels_per_iteration",
        "warmup_iterations", "low_share", "high_share", "timeslice_us",
    }
    required = integer_fields | {"relative_tolerance"}
    if not isinstance(config, dict) or set(config) not in (required, required | {"workload_mode", "in_flight_iterations"}):
        raise ValueError("configuration fields do not match this experiment's schema")
    if "workload_mode" in config and (config["workload_mode"] != "event-pipeline-v2" or
                                      type(config["in_flight_iterations"]) is not int or
                                      not 2 <= config["in_flight_iterations"] <= 64):
        raise ValueError("event-pipeline-v2 requires 2 through 64 in-flight iterations")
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
    if not 100 <= config["timeslice_us"] <= 100000:
        raise ValueError("XSched timeslice must be between 100 and 100000 microseconds")
    tolerance = config["relative_tolerance"]
    if type(tolerance) not in (int, float) or not math.isfinite(tolerance) or not 0 < tolerance <= .05:
        raise ValueError("relative_tolerance must be positive and no greater than 0.05")
    return config


def load_config(path: Path) -> dict:
    return validate_config(json.loads(path.read_text(), object_pairs_hook=unique_object))


def read_windows(path: Path, expected: int) -> list[dict]:
    with path.open(newline="") as stream:
        reader = csv.DictReader(stream)
        fields = ["window", "start_ns", "end_ns", "iterations"]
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
            if (value["window"] != index or value["iterations"] <= 0 or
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
        })
    ratio = (summaries[1]["throughput_iterations_per_second"] /
             summaries[0]["throughput_iterations_per_second"])
    expected = config["high_share"] / config["low_share"]
    tolerance = config["relative_tolerance"]
    lower, upper = expected * (1 - tolerance), expected * (1 + tolerance)
    return {
        "schema_version": 1,
        "workload_mode": config.get("workload_mode", "synchronized-v1"),
        "shares": [config["low_share"], config["high_share"]],
        "timeslice_us": config["timeslice_us"],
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
    placements = []
    for name, share in (("low", config["low_share"]), ("high", config["high_share"])):
        record = json.loads((directory / (name + "-latest.json")).read_text())
        if not isinstance(record, dict):
            raise ValueError("task evidence must contain a task record")
        spec = record.get("spec", {})
        placement = record.get("allocation", record.get("placement", {}))
        if not isinstance(spec, dict) or not isinstance(placement, dict):
            raise ValueError("task evidence is missing its specification or placement")
        assigned = placement.get("compute_resources", [])
        requested = spec.get("resources", {}).get("compute_resources", [])
        if (record.get("state") != "TASK_STATE_SUCCEEDED" or spec.get("task_id") != name or
                not placement.get("allocation_id") or not placement.get("node_id") or
                len(assigned) != 1 or len(requested) != 1 or
                assigned[0].get("kind") != "COMPUTE_KIND_GPU" or not assigned[0].get("resource_id") or
                assigned[0].get("utilization_percent") != share or
                requested[0].get("kind") != "COMPUTE_KIND_GPU" or requested[0].get("count") != 1 or
                requested[0].get("utilization_percent") != share):
            raise ValueError("both original GPU tasks must succeed with their requested shares")
        placements.append(placement)
    if (placements[0]["allocation_id"] == placements[1]["allocation_id"] or
            placements[0]["node_id"] != placements[1]["node_id"] or
            placements[0]["compute_resources"][0]["resource_id"] != placements[1]["compute_resources"][0]["resource_id"]):
        raise ValueError("two independent task allocations must share one GPU on the same node")
    count = config["duration_seconds"] // config["window_seconds"]
    result = analyze(read_windows(directory / "workspace/low.csv", count),
                     read_windows(directory / "workspace/high.csv", count), config)
    result.update(validation_scope="drex-end-to-end", drex_end_to_end=True)
    return result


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
