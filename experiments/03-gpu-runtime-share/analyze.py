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
        "switch_seconds", "settle_seconds", "update_timeout_seconds",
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
    switch, settle, timeout = (config[key] for key in ("switch_seconds", "settle_seconds", "update_timeout_seconds"))
    if (switch % window or settle < window or switch - settle < 4 * window or
            duration - switch - 2 * timeout - settle - window < 4 * window):
        raise ValueError("duration/switch must leave steady windows before and after both update timeouts and settling")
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


def identity(record):
    allocation = record.get("allocation", record.get("placement", {}))
    resources = allocation.get("compute_resources", [])
    if (len(resources) != 1 or resources[0].get("kind") != "COMPUTE_KIND_GPU" or
            not all(allocation.get(key) for key in ("allocation_id", "node_id")) or
            not resources[0].get("resource_id")):
        raise ValueError("one concrete GPU allocation is required")
    return {"task_id": record["spec"]["task_id"], "allocation_id": allocation["allocation_id"],
            "node_id": allocation["node_id"], "resource_id": resources[0]["resource_id"]}


def check_running(record, expected, share, revision=None):
    if record.get("state") != "TASK_STATE_RUNNING" or identity(record) != expected:
        raise ValueError("workload stopped or changed allocation during the switch")
    if record["allocation"]["compute_resources"][0].get("utilization_percent") != share:
        raise ValueError("active allocation does not have the expected share")
    if revision is not None:
        update = record.get("compute_share_update", {})
        if (update.get("state") != "TASK_COMPUTE_SHARE_UPDATE_STATE_APPLIED" or
                int(update.get("revision", 0)) != revision or
                update.get("allocation_id") != expected["allocation_id"] or
                update.get("resource_id") != expected["resource_id"] or
                update.get("target_utilization_percent") != share):
            raise ValueError("runtime share update was not acknowledged as applied")


def verify_transition(transition, config):
    start, begin, end = (transition[key] for key in ("measurement_start_ns", "switch_started_ns", "switch_completed_ns"))
    if any(type(value) is not int or value <= 0 for value in (start, begin, end)):
        raise ValueError("invalid runtime-switch timestamps")
    planned = start + config["switch_seconds"] * 1_000_000_000
    if not planned <= begin < planned + config["window_seconds"] * 1_000_000_000 or end <= begin:
        raise ValueError("invalid or late runtime-switch timestamps")
    initial, final = transition["initial_records"], transition["final_records"]
    identities = {name: identity(initial[name]) for name in ("low", "high")}
    if (identities["low"]["resource_id"] != identities["high"]["resource_id"] or
            identities["low"]["node_id"] != identities["high"]["node_id"] or
            identities["low"]["allocation_id"] == identities["high"]["allocation_id"]):
        raise ValueError("two independent allocations must share one GPU on the same node")
    for name, share in (("low", config["low_share"]), ("high", config["high_share"])):
        if identities[name]["task_id"] != name:
            raise ValueError("task identity does not match the workload")
        check_running(initial[name], identities[name], share)
        check_running(final[name], identities[name], 100 - share)
    processes = transition["processes_before"]
    if processes != transition["processes_after"]:
        raise ValueError("workload process identity changed during the switch")
    for name in ("low", "high"):
        if any(type(processes[name].get(key)) is not int or processes[name][key] <= 0 for key in ("pid", "start_ticks")):
            raise ValueError("missing live workload process identity")
    if processes["low"]["pid"] == processes["high"]["pid"]:
        raise ValueError("two distinct workload processes are required")
    if queue_identity(transition["queues_before"], processes) != queue_identity(transition["queues_after"], processes):
        raise ValueError("workload XQueue identity changed during the switch")
    updates = transition["updates"]
    if len(updates) != 2:
        raise ValueError("both runtime updates are required")
    previous = begin
    for event, name, old, target in ((updates[0], "high", config["high_share"], config["low_share"]),
                                     (updates[1], "low", config["low_share"], config["high_share"])):
        if (event["task"] != name or event["previous"] != old or event["target"] != target or
                not previous <= event["requested_ns"] < event["applied_observed_ns"] <= end or
                event["applied_observed_ns"] - event["requested_ns"] > config["update_timeout_seconds"] * 1_000_000_000):
            raise ValueError("updates must decrease first, then increase after application, within timeout")
        revision = int(event["revision"])
        if revision <= 0:
            raise ValueError("a positive update revision is required")
        check_running(event["applied_record"], identities[name], target, revision)
        if event["applied_record"]["compute_share_update"].get("previous_utilization_percent") != old:
            raise ValueError("runtime update previous share differs from the request")
        check_running(final[name], identities[name], target, revision)
        previous = event["applied_observed_ns"]
    return identities


def queue_identity(snapshot, processes):
    result = {}
    for name, process in processes.items():
        queues = [(str(queue["device"]), str(queue["handle"])) for queue in snapshot["xqueues"]
                  if queue.get("pid") == process["pid"]]
        if not queues or len(queues) != len(set(queues)):
            raise ValueError("each live workload must have stable XQueue evidence")
        result[name] = sorted(queues)
    return result


def phase(low, high, shares, begin, end, tolerance):
    summaries = []
    for windows in (low, high):
        selected = [row for row in windows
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
    expected = shares[1] / shares[0]
    lower, upper = expected * (1 - tolerance), expected * (1 + tolerance)
    return {
        "shares": shares,
        "low": summaries[0], "high": summaries[1],
        "shared_steady_interval_ns": [begin, end],
        "expected_ratio": expected, "observed_ratio": ratio,
        "relative_error_percent": 100 * abs(ratio / expected - 1),
        "tolerance_percent": 100 * tolerance,
        "accepted_ratio_bounds": [lower, upper],
        "passed": lower <= ratio <= upper,
    }


def analyze(low, high, config, transition):
    validate_config(config)
    verify_transition(transition, config)
    start = transition["measurement_start_ns"]
    settle = config["settle_seconds"] * 1_000_000_000
    before = phase(low, high, [config["low_share"], config["high_share"]],
                   max(start + settle, low[0]["end_ns"], high[0]["end_ns"]),
                   transition["switch_started_ns"], config["relative_tolerance"])
    after = phase(low, high, [config["high_share"], config["low_share"]],
                  transition["switch_completed_ns"] + settle,
                  min(low[-1]["start_ns"], high[-1]["start_ns"]), config["relative_tolerance"])
    before["name"], after["name"] = "before", "after"
    changes = {name: after[name]["throughput_iterations_per_second"] /
               before[name]["throughput_iterations_per_second"] for name in ("low", "high")}
    direction = changes["low"] > 1 and changes["high"] < 1
    return {"schema_version": 1, "validation_scope": "drex-end-to-end", "drex_end_to_end": True,
            "workload_mode": config.get("workload_mode", "synchronized-v1"),
            "phases": [before, after], "change_factors": changes, "direction_passed": direction,
            "passed": before["passed"] and after["passed"] and direction,
            "timeslice_us": config["timeslice_us"], "tolerance_percent": config["relative_tolerance"] * 100,
            "sampling": "All complete windows inside each phase's steady interval; transition and settling excluded."}


def analyze_directory(directory: Path) -> dict:
    config = load_config(directory / "config.json")
    count = config["duration_seconds"] // config["window_seconds"]
    transition = json.loads((directory / "switch.json").read_text())
    identities = verify_transition(transition, config)
    for name in ("low", "high"):
        record = json.loads((directory / (name + "-latest.json")).read_text())
        final_share = config["high_share"] if name == "low" else config["low_share"]
        allocation = record.get("allocation", record.get("placement", {}))
        if (record.get("state") != "TASK_STATE_SUCCEEDED" or identity(record) != identities[name] or
                allocation["compute_resources"][0].get("utilization_percent") != final_share):
            raise ValueError("both original workload allocations must complete successfully")
    return analyze(read_windows(directory / "workspace/low.csv", count),
                   read_windows(directory / "workspace/high.csv", count), config, transition)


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
    except (OSError, ValueError, KeyError, TypeError, IndexError, AttributeError) as error:
        parser.exit(2, f"analysis failed: {error}\n")
    print(json.dumps(result, indent=2, allow_nan=False))
    return 1 if args.strict and not result["passed"] else 0


if __name__ == "__main__":
    raise SystemExit(main())
