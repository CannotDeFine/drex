#!/usr/bin/env python3
"""Own device setup, local sampling and evidence transfer for one experiment."""

from __future__ import annotations

import argparse
from contextlib import redirect_stdout
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import traceback

from role_transport import Channel, DeviceSession
from topology import EXPERIMENTS, command, source_hashes


def prepare_device(plan):
    # IPC, PID and mount namespaces are private in both modes. SSH uses the
    # host network so the Agent can reach the separately hosted Controller.
    if os.getpid() != 1:
        raise ValueError("device worker must own its private PID namespace")
    if len(Path("/proc/sysvipc/msg").read_text().splitlines()) != 1:
        raise ValueError("device IPC namespace is not empty")
    if plan["transport"] == "local-veth" or plan["device"] == "cpu":
        command("ip", "link", "set", "lo", "up")
    command("mount", "-t", "tmpfs", "-o", "mode=1777", "tmpfs", "/dev/shm")
    if plan["transport"] == "local-veth":
        # Simulate independent disks, not a shared control-side result folder.
        command("mount", "-t", "tmpfs", "-o", "mode=0700", "tmpfs", plan["control_results"])


def run_device(channel, plan):
    root = Path(plan["device_root"]).resolve()
    if plan["source_sha256"] != source_hashes(root, plan["device"]):
        raise ValueError("control and device experiment sources differ; synchronize source checkouts first")
    experiment_path = root / "experiments" / EXPERIMENTS[plan["device"]]
    # No other numbered experiment is imported. The shared layer owns only
    # topology, command transport and evidence copying, never measurements.
    sys.path.insert(0, str(experiment_path))
    import experiment
    config = experiment.validate_config(plan["config"])
    session = DeviceSession(channel, plan)
    session.results.mkdir(parents=True, exist_ok=False)
    prepare_device(plan)
    channel.send({"kind": "device-info", "value": {
        "host": os.uname().nodename, "pid": os.getpid(),
        "network_namespace": os.readlink("/proc/self/ns/net"),
        "clock_domain": "device-monotonic", "source_hashes_verified": True}})
    if plan["device"] == "cpu":
        workload = experiment_path / "build/cpu-utilization-workload"
        if config.get("cpu_layout") != "shared-core":
            raise ValueError("new CPU measurements require the shared-core configuration")
        if not workload.is_file() or not os.access(workload, os.X_OK):
            raise ValueError(f"device-side CPU workload unavailable: {workload}")
        return experiment.run_experiment(config, experiment_path, root, workload,
                                         Path(plan["cgroup_root"]).resolve(), plan["strict"], session=session), session
    build = Path(plan["device_build"])
    if plan["device"] == "cpu-e2e":
        workload = experiment_path / "build/cpu-end-to-end-workload"
        experiment.check_files(root, build, workload)
        return experiment.run_experiment(config, experiment_path, root, build, workload,
                                         plan["strict"], session=session), session
    workload = experiment_path / ("build/gpu-utilization-workload" if plan["device"] == "gpu"
                                  else "build/runtime-share-workload")
    if config.get("workload_mode") != "event-pipeline-v2":
        raise ValueError("new GPU measurements require event-pipeline-v2")
    experiment.check_files(root, build, workload)
    return experiment.run_experiment(config, experiment_path, root, build, workload,
                                     plan["strict"], session=session), session


def bootstrap(plan):
    argv = ["unshare", "--user", "--map-root-user", "--ipc", "--pid", "--fork", "--kill-child", "--mount-proc"]
    if plan["device"] == "cpu":
        argv.append("--net")
    argv += [sys.executable, "-u", "-B", str(Path(__file__).resolve()), "--worker"]
    os.execvp(argv[0], argv)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bootstrap", type=json.loads)
    parser.add_argument("--worker", action="store_true")
    args = parser.parse_args()
    if args.bootstrap:
        bootstrap(args.bootstrap)
    if not args.worker:
        parser.error("this is an internal device role; use experiments/run.sh")
    channel = Channel(sys.stdin.buffer, sys.stdout.buffer)
    # Stdout is reserved for framed auxiliary messages. All human output uses
    # stderr, which SSH relays independently from the evidence stream.
    with redirect_stdout(sys.stderr):
        try:
            channel.send({"kind": "ready"})
            plan = channel.receive()
            if plan.get("kind") != "plan" or plan.get("device") not in EXPERIMENTS:
                raise ValueError("invalid experiment device plan")
            code, session = run_device(channel, plan)
            session.publish()
            channel.send({"kind": "done", "exit_code": code})
            if channel.receive().get("kind") != "evidence-received":
                raise ValueError("control did not acknowledge evidence receipt")
            return 0
        except (OSError, ValueError, RuntimeError, KeyError, TypeError, AttributeError, subprocess.SubprocessError) as error:
            traceback.print_exc(file=sys.stderr)
            try:
                channel.send({"kind": "error", "error": str(error)})
            except (OSError, ValueError):
                pass
            return 2


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt()))
    raise SystemExit(main())
