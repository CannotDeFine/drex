#!/usr/bin/env python3
"""One command surface; each experiment still owns execution and analysis."""

import argparse
import json
import os
from pathlib import Path
import pwd
import sys
import time

import experiment_output as output


EXPERIMENTS = {"cpu": "02-cpu-utilization", "gpu": "01-gpu-utilization", "gpu-switch": "03-gpu-runtime-share"}


def command_for(device, action, arguments, root, uid, gid):
    directory = root / EXPERIMENTS[device]
    if action == "build":
        return ["bash", str(directory / "build.sh"), *arguments]
    if action == "check":
        return ["bash", str(directory / "run.sh"), "--check", *arguments]
    if action == "analyze":
        if len([arg for arg in arguments if arg != "--strict"]) != 1:
            raise ValueError("analyze requires exactly one run directory")
        return [sys.executable, "-B", str(directory / "analyze.py"), *arguments]
    if action != "run":
        raise ValueError("unsupported experiment action")
    direct = device != "cpu" or any(arg in ("--help", "-h", "--check", "--cgroup-root") or
                                    arg.startswith("--cgroup-root=") for arg in arguments)
    if direct:
        return ["bash", str(directory / "run.sh"), *arguments]
    if uid <= 0:
        raise ValueError("start the CPU experiment as the ordinary checkout owner; sudo is requested only for its scope")
    return ["sudo", "--", "systemd-run", "--scope", "--quiet",
            f"--unit=drex-cpu-experiment-{time.time_ns()}-{os.getpid()}",
            "--property=Delegate=cpu cpuset memory pids", sys.executable, "-B", str(directory / "delegate.py"),
            f"--uid={uid}", f"--gid={gid}", "--", *arguments]


def show(device, directory, strict=False):
    result = json.loads((directory / "result.json").read_text())
    config = json.loads((directory / "config.json").read_text())
    if not isinstance(result, dict) or not isinstance(config, dict):
        raise ValueError("result and configuration must be JSON objects")
    identifiers = {EXPERIMENTS[device]}
    if device == "gpu":
        identifiers.add("01-gpu-weighted-share")  # Read historical records without rewriting evidence.
    if result.get("experiment") not in identifiers:
        raise ValueError("the run directory belongs to a different experiment")
    if device == "cpu":
        scope = result.get("validation_scope", "drex-exclusive-cores")
        if scope == "cgroup-v2-backend":
            scope += " (not DReX end-to-end)"
        control = "cgroup v2 cpu.max (CPU-time ceilings)"
        controls_path = directory / "cpu-controls.json"
        controls = json.loads(controls_path.read_text()) if controls_path.exists() else {}
        devices = {name: "CPU " + ",".join(map(str, controls.get(name, {}).get("cpu_ids", [])))
                   if controls.get(name, {}).get("cpu_ids") else "CPU unavailable" for name in ("low", "high")}
    else:
        scope = result.get("validation_scope", "drex-end-to-end")
        control = f"XSched UP weights (not utilization caps); timeslice={config['timeslice_us']}us"
        devices = "GPU shared"
    output.header("cpu" if device == "cpu" else "gpu", scope, control, config, directory)
    output.outcome(result, config, devices, directory)
    if result.get("status") in ("passed", "failed"):
        return 1 if strict and result["status"] == "failed" else 0
    return 2


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     epilog="Pass runner options after 'run', CMake options after 'build'. CPU run requests sudo only for a temporary scope.")
    parser.add_argument("device", choices=EXPERIMENTS)
    parser.add_argument("action", choices=("build", "check", "run", "show", "analyze"))
    parser.add_argument("arguments", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    try:
        if args.action == "show":
            paths = [arg for arg in args.arguments if arg != "--strict"]
            if len(paths) != 1:
                raise ValueError("show requires exactly one run directory")
            return show(args.device, Path(paths[0]).resolve(), strict="--strict" in args.arguments)
        uid = os.getuid()
        argv = command_for(args.device, args.action, args.arguments, Path(__file__).resolve().parent,
                           uid, pwd.getpwuid(uid).pw_gid)
        os.execvp(argv[0], argv)
    except (OSError, ValueError, KeyError, TypeError) as error:
        parser.exit(2, f"experiment command failed: {error}\n")


if __name__ == "__main__":
    raise SystemExit(main())
