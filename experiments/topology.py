#!/usr/bin/env python3
"""Run experiments with separate control and device roles, locally or over SSH."""

from __future__ import annotations

import argparse
from contextlib import ExitStack
import hashlib
import importlib.util
import ipaddress
import json
import os
from pathlib import Path
import pwd
import signal
import subprocess
import sys
import tempfile
import time
import traceback

import experiment_output as output
from role_transport import Channel, EvidenceReceiver


EXPERIMENTS = {"cpu": "02-cpu-utilization", "gpu": "01-gpu-utilization",
               "gpu-switch": "03-gpu-runtime-share", "cpu-e2e": "04-cpu-end-to-end"}
CONTROL_IP, DEVICE_IP = "10.203.0.1", "10.203.0.2"
# OpenSSH runs a fixed remote command. Operator-provided paths travel as JSON
# on stdin, never as interpolated remote shell commands.
SSH_BOOTSTRAP = ("python3 -u -c 'import json,os,sys; "
                 "p=json.loads(sys.stdin.buffer.readline()); os.chdir(p[\"device_root\"]); "
                 "os.execv(sys.executable,[sys.executable,\"-u\",\"-B\","
                 "\"experiments/device_worker.py\",\"--bootstrap\",json.dumps(p)])'")


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, allow_nan=False) + "\n")


def command(*argv):
    return subprocess.run(argv, check=True, capture_output=True, text=True, timeout=20).stdout


def stop(process):
    if process.poll() is None:
        process.send_signal(signal.SIGTERM)
        try:
            process.wait(timeout=35)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=5)
            raise RuntimeError("owned experiment process required forced termination")


def wait_controller(process, log_path, timeout=20):
    """Require our Controller's bound-server event before any public Client call."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError("experiment Controller exited; inspect control/controller.log")
        if "server.started" in log_path.read_text():
            return
        time.sleep(.05)
    raise RuntimeError("experiment Controller did not confirm startup")


def validate_address(address):
    host, separator, port = address.rpartition(":")
    if not separator or not host or not port.isdecimal() or not 1 <= int(port) <= 65535:
        raise ValueError("Controller address must be an IPv4 address and port")
    parsed = ipaddress.IPv4Address(host)
    if parsed.is_unspecified or parsed.is_multicast:
        raise ValueError("Controller address must identify a reachable interface")
    return address


def source_hashes(root, device):
    directory = root / "experiments"
    paths = [directory / name for name in ("topology.py", "device_worker.py", "role_transport.py", "experiment_output.py")]
    paths += [path for path in (directory / EXPERIMENTS[device]).iterdir()
              if path.is_file() and (path.suffix in (".py", ".cu", ".cc", ".h", ".sh") or path.name == "CMakeLists.txt")]
    return {path.relative_to(root).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest() for path in paths}


def load_analysis(root, device):
    directory = root / "experiments" / EXPERIMENTS[device]
    spec = importlib.util.spec_from_file_location("selected_analysis", directory / "analyze.py")
    analysis = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(analysis)
    return analysis


def validated_config(root, args):
    directory = root / "experiments" / EXPERIMENTS[args.device]
    analysis = load_analysis(root, args.device)
    # Parse before validation so callers may explicitly override the duration.
    path = args.config or directory / "config.json"
    config = json.loads(path.read_text(), object_pairs_hook=analysis.unique_object)
    for key in ("duration_seconds", "timeslice_us", "in_flight_iterations", "switch_seconds"):
        value = getattr(args, key)
        if value is not None:
            if key not in config:
                raise ValueError(f"{key} is not an option for this experiment")
            config[key] = value
    if args.device == "gpu-switch" and args.duration_seconds is not None and args.switch_seconds is None:
        config["switch_seconds"] = args.duration_seconds // 2
    analysis.validate_config(config)
    if args.device == "cpu" and config.get("cpu_layout") != "shared-core":
        raise ValueError("new runs require cpu_layout=shared-core; historical records remain analyzable")
    if args.device in ("gpu", "gpu-switch") and config.get("workload_mode") != "event-pipeline-v2":
        raise ValueError("new runs require event-pipeline-v2; historical records remain analyzable")
    return config


def client_request(build, address, message):
    action, args = message.get("action"), message.get("args")
    if (action not in ("nodes", "submit", "get", "tasks", "share", "cancel") or
            not isinstance(args, list) or any(not isinstance(arg, str) for arg in args) or
            type(message.get("table")) is not bool):
        raise ValueError("unsupported control-side Client request")
    options = args[:args.index("--")] if "--" in args else args
    allowed = {"nodes": set(), "get": set(), "tasks": set(), "cancel": set(),
               "share": {"compute_share", "resource_id", "expected_revision"},
               "submit": {"task_id", "working_directory", "gpu_count", "gpu_profile", "gpu_share", "lease_duration_ms",
                          "cpu_core_count", "memory_bytes", "cpu_util"}}
    for argument in options:
        if argument.startswith("-") and (not argument.startswith("--") or "=" not in argument or
                                          argument[2:].split("=", 1)[0] not in allowed[action]):
            raise ValueError("device must not override control-side Client connection options")
    completed = subprocess.run([str(build / "client/drex"), action,
                                "--controller_address=" + address, "--rpc_timeout_ms=5000",
                                "--output=table" if message["table"] else "--output=json", *args],
                               capture_output=True, text=True, timeout=15)
    if completed.returncode:
        raise RuntimeError(completed.stderr.strip() or completed.stdout.strip() or "DReX Client failed")
    return completed.stdout if message["table"] else json.loads(completed.stdout)


def connect_local_device(stack, plan, worker_argv=None):
    if os.getpid() != 1:
        raise ValueError("local topology must run as PID 1 in its private control namespace")
    links = json.loads(command("ip", "-json", "link"))
    if [link["ifname"] for link in links] != ["lo"]:
        raise ValueError("local control network must initially contain only loopback; host network was not changed")
    command("ip", "link", "set", "lo", "up")
    command("ip", "link", "add", "drex-control", "type", "veth", "peer", "name", "drex-device")
    worker_argv = worker_argv or [sys.executable, "-u", "-B", str(Path(__file__).with_name("device_worker.py")), "--worker"]
    process = subprocess.Popen(["unshare", "--net", "--ipc", "--pid", "--fork", "--kill-child",
                                "--mount-proc", *worker_argv],
                               stdin=subprocess.PIPE, stdout=subprocess.PIPE, start_new_session=True)
    stack.callback(stop, process)
    channel = Channel(process.stdout, process.stdin)
    if channel.receive().get("kind") != "ready":
        raise ValueError("device namespace did not become ready")
    command("ip", "link", "set", "drex-device", "netns", str(process.pid))
    command("ip", "address", "add", CONTROL_IP + "/30", "dev", "drex-control")
    command("ip", "link", "set", "drex-control", "up")
    command("nsenter", "--target", str(process.pid), "--net", "ip", "address", "add", DEVICE_IP + "/30",
            "dev", "drex-device")
    command("nsenter", "--target", str(process.pid), "--net", "ip", "link", "set", "drex-device", "up")
    channel.send(dict(plan, kind="plan"))
    return process, channel


def connect_remote_device(stack, host, plan):
    if not host or host.startswith("-") or any(char.isspace() for char in host):
        raise ValueError("device host must be an SSH host alias or user@host")
    process = subprocess.Popen(["ssh", "-T", "-o", "BatchMode=yes", "-o", "ConnectTimeout=15",
                                "-o", "ServerAliveInterval=10", "-o", "ServerAliveCountMax=3",
                                "--", host, SSH_BOOTSTRAP], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               start_new_session=True)
    stack.callback(stop, process)
    channel = Channel(process.stdout, process.stdin)
    channel.send(dict(plan, kind="plan"))
    if channel.receive().get("kind") != "ready":
        raise ValueError("remote device worker did not become ready")
    channel.send(dict(plan, kind="plan"))
    return process, channel


def run_control(args, root, config):
    experiment = root / "experiments" / EXPERIMENTS[args.device]
    destination = experiment / "results"
    destination.mkdir(exist_ok=True)
    run = Path(tempfile.mkdtemp(prefix=time.strftime("%Y%m%d-%H%M%S-control-"), dir=destination))
    (run / "control").mkdir()
    write_json(run / "control/effective-config.json", config)
    build = args.drex_build_dir.resolve()
    device_root = str(args.device_root) if args.device_root else str(root)
    if not Path(device_root).is_absolute():
        raise ValueError("device root must be absolute on the device")
    plan = {"device": args.device, "device_root": device_root, "config": config,
            "device_build": str(args.device_build_dir) if args.device_build_dir else device_root + "/build/standard",
            "device_results": device_root + "/.cache/experiment-devices/" + run.name,
            "control_results": str(run),
            "controller_address": args.controller_address or CONTROL_IP + ":18070",
            "device_address": args.device_address or DEVICE_IP,
            "cgroup_root": str(args.cgroup_root) if args.cgroup_root else None,
            "strict": args.strict, "transport": "ssh" if args.device_host else "local-veth",
            "source_sha256": source_hashes(root, args.device)}
    if not Path(plan["device_build"]).is_absolute() or (plan["cgroup_root"] is not None and
                                                        not Path(plan["cgroup_root"]).is_absolute()):
        raise ValueError("device build and cgroup paths must be absolute on the device")
    validate_address(plan["controller_address"])
    device_ip = ipaddress.IPv4Address(plan["device_address"])
    if device_ip.is_unspecified or device_ip.is_multicast:
        raise ValueError("device address must identify a reachable interface")
    topology = {"schema_version": 1, "transport": plan["transport"], "roles_separated": True,
                "control": {"host": os.uname().nodename, "pid": os.getpid(), "root": str(root),
                            "network_namespace": os.readlink("/proc/self/ns/net"),
                            "controller_address": plan["controller_address"] if args.device != "cpu" else None},
                "device": {"ssh_host": args.device_host, "root": device_root,
                           "address": plan["device_address"], "results": plan["device_results"]},
                "evidence_transfer": "sha256-verified-stdio", "status": "incomplete"}
    write_json(run / "topology.json", topology)
    write_json(run / "control/metadata.json", {
        "source_sha256": plan["source_sha256"],
        "binary_sha256": {relative: hashlib.sha256((build / relative).read_bytes()).hexdigest()
                          for relative in ("client/drex", "controller/drex-controller")}
                         if args.device != "cpu" else {},
        "clock_domain": "control-monotonic-not-used-for-device-measurement"})
    print("DReX // EXPERIMENT / TWO-NODE TOPOLOGY", flush=True)
    print(output.table(["ROLE", "LOCATION", "RESPONSIBILITY"], [
        ["control", plan["controller_address"] if args.device != "cpu" else "control process", "Client / Controller / results" if args.device != "cpu" else "orchestration / results"],
        ["device", args.device_host or plan["device_address"],
         "Agent / cgroup / CPU" if args.device == "cpu-e2e" else
         "Agent / XSched / GPU" if args.device != "cpu" else "cgroup / CPU workloads"]]), flush=True)
    print(f"Control results: {run}\n", flush=True)
    receiver = EvidenceReceiver(run)
    try:
        with ExitStack() as stack:
            stack.callback(receiver.close)
            if args.device_host:
                process, channel = connect_remote_device(stack, args.device_host, plan)
            else:
                process, channel = connect_local_device(stack, plan)
            stack.callback(process.stdin.close)
            stack.callback(process.stdout.close)
            if args.device != "cpu":
                log = stack.enter_context((run / "control/controller.log").open("w"))
                controller = subprocess.Popen([str(build / "controller/drex-controller"),
                                                "--listen_address=" + plan["controller_address"]],
                                               stdout=log, stderr=subprocess.STDOUT, start_new_session=True)
                # Device shutdown must precede Controller shutdown.
                stack.callback(stop, controller)
                # In SSH mode a failed bind must never send tasks to an existing pool.
                wait_controller(controller, run / "control/controller.log")
            # Close input before waiting: a device blocked for a Client reply
            # observes EOF, cleans up its own processes and cannot hang forever.
            def shutdown_device():
                if not process.stdin.closed:
                    process.stdin.close()
                stop(process)
            stack.callback(shutdown_device)
            device_info_received = False
            while True:
                message = channel.receive()
                kind = message["kind"]
                if not device_info_received and kind not in ("device-info", "error"):
                    raise ValueError("device identity must precede measurement and evidence")
                if kind == "client":
                    if args.device == "cpu":
                        raise ValueError("CPU backend-only experiment must not claim DReX Client activity")
                    if controller.poll() is not None:
                        raise RuntimeError("experiment Controller exited before a Client operation")
                    try:
                        value = client_request(build, plan["controller_address"], message)
                        channel.send({"kind": "client-result", "value": value})
                    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
                        channel.send({"kind": "client-result", "error": str(error)})
                elif kind in ("file", "chunk", "file-end"):
                    receiver.accept(message)
                elif kind == "device-info":
                    if device_info_received or message["value"].get("source_hashes_verified") is not True:
                        raise ValueError("missing or duplicate verified device identity")
                    device_info_received = True
                    topology["device"].update(message["value"])
                    if not args.device_host:
                        if message["value"]["network_namespace"] == os.readlink("/proc/self/ns/net"):
                            raise ValueError("local control and device must use different network namespaces")
                        # Hide the device's evidence tree in the control mount
                        # namespace. Files can arrive only through the channel.
                        command("mount", "-t", "tmpfs", "-o", "mode=0700", "tmpfs", plan["device_results"])
                    write_json(run / "topology.json", topology)
                elif kind == "heartbeat":
                    pass
                elif kind == "done":
                    if receiver.active is not None or type(message.get("exit_code")) is not int:
                        raise ValueError("device completed with an incomplete evidence file")
                    code = message["exit_code"]
                    if code not in (0, 1, 2, 130):
                        raise ValueError("invalid experiment exit code")
                    channel.send({"kind": "evidence-received"})
                    process.stdin.close()
                    if process.wait(timeout=35) != 0:
                        raise RuntimeError("device worker failed after sending evidence")
                    break
                elif kind == "error":
                    raise RuntimeError(message["error"])
                else:
                    raise ValueError("unexpected device role message")
            if code in (0, 1):
                # Recompute from transferred evidence, not from a trusted verdict.
                measured = load_analysis(root, args.device).analyze_directory(run)
                result = json.loads((run / "result.json").read_text())
                expected_status = "passed" if measured["passed"] else "failed"
                expected_code = 1 if args.strict and not measured["passed"] else 0
                if (measured["passed"] != result["passed"] or result.get("status") != expected_status or
                        result.get("execution_status") != "completed" or code != expected_code):
                    raise ValueError("device and control-side acceptance disagree")
                write_json(run / "control/analysis.json", measured)
                code = 1 if args.strict and not measured["passed"] else 0
            elif "result.json" not in receiver.names:
                raise RuntimeError("device ended without a result record")
        topology["status"] = "completed" if code in (0, 1) else "device-error"
        topology["evidence"] = receiver.manifest
        write_json(run / "topology.json", topology)
        print(f"\nVerified control-side record: {run / 'result.json'}", flush=True)
        return code
    except (OSError, ValueError, RuntimeError, KeyError, TypeError, AttributeError, subprocess.SubprocessError, KeyboardInterrupt) as error:
        topology.update(status="interrupted" if isinstance(error, KeyboardInterrupt) else "error", error=str(error))
        write_json(run / "topology.json", topology)
        (run / "transport-error.txt").write_text(traceback.format_exc())
        # Never overwrite completed raw evidence with a fabricated acceptance.
        print(f"Topology ERROR: {error}\nRecord: {run / 'topology.json'}", file=sys.stderr)
        return 130 if isinstance(error, KeyboardInterrupt) else 2


def main(arguments=None):
    arguments = list(sys.argv[1:] if arguments is None else arguments)
    root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("device", choices=EXPERIMENTS)
    parser.add_argument("--device-host", help="SSH alias or user@host; omit for local two-node simulation")
    parser.add_argument("--device-root", type=Path, help="independently prepared checkout on the device")
    parser.add_argument("--device-build-dir", type=Path)
    parser.add_argument("--drex-build-dir", type=Path, default=root / "build/standard", help="control-side build")
    parser.add_argument("--controller-address", help="control-side IPv4:port reachable from the device")
    parser.add_argument("--device-address", help="device-side IPv4 address")
    parser.add_argument("--allow-device-listener", action="store_true", help="acknowledge remote XServer listener; restrict the device network")
    parser.add_argument("--cgroup-root", type=Path, help="prepared device-side CPU cgroup; local mode can delegate automatically")
    parser.add_argument("--config", type=Path)
    parser.add_argument("--duration-seconds", type=int)
    parser.add_argument("--timeslice-us", type=int)
    parser.add_argument("--switch-seconds", type=int)
    parser.add_argument("--in-flight-iterations", type=int)
    parser.add_argument("--strict", action="store_true")
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--inside-control", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args(arguments)
    try:
        if args.controller_address is not None:
            validate_address(args.controller_address)
        if args.device_address is not None:
            ipaddress.IPv4Address(args.device_address)
        if not args.device_host and ((args.controller_address is not None and
                                     args.controller_address.rpartition(":")[0] != CONTROL_IP) or
                                    (args.device_address is not None and args.device_address != DEVICE_IP)):
            raise ValueError("local simulation uses control 10.203.0.1 and device 10.203.0.2; custom host IPs require SSH mode")
        if args.device_host:
            if not args.device_root:
                raise ValueError("SSH mode requires --device-root")
            if args.device != "cpu" and (not args.device_address or not args.controller_address):
                raise ValueError("SSH DReX execution requires --device-address and --controller-address")
            if args.device in ("gpu", "gpu-switch") and not args.allow_device_listener:
                raise ValueError("SSH GPU mode requires --allow-device-listener; XServer has no authentication")
            if args.device in ("cpu", "cpu-e2e") and args.cgroup_root is None:
                raise ValueError("SSH CPU mode requires a prepared device-side --cgroup-root")
        config = validated_config(root, args)
        if args.device != "cpu":
            for relative in ("client/drex", "controller/drex-controller"):
                if not os.access(args.drex_build_dir / relative, os.X_OK):
                    raise ValueError(f"control-side executable unavailable: {relative}")
        if args.check:
            print("Control-side files checked. Device prerequisites are checked separately at launch; no hardware acceptance claimed.")
            return 0
        if not args.device_host and args.device in ("cpu", "cpu-e2e") and args.cgroup_root is None:
            uid = os.getuid()
            if uid == 0:
                raise ValueError("run as the ordinary checkout owner")
            argv = ["sudo", "--", "systemd-run", "--scope", "--quiet",
                    f"--unit=drex-cpu-experiment-{time.time_ns()}-{os.getpid()}",
                    "--property=Delegate=cpu cpuset memory pids", sys.executable, "-B",
                    str(root / "experiments" / EXPERIMENTS[args.device] / "delegate.py"), f"--uid={uid}",
                    f"--gid={pwd.getpwuid(uid).pw_gid}"]
            if args.device == "cpu-e2e":
                argv.append(f"--memory-bytes={2 * config['memory_bytes']}")
            argv += ["--", *arguments[1:]]
            os.execvp(argv[0], argv)
        if not args.device_host and not args.inside_control:
            argv = ["unshare", "--user", "--map-root-user", "--net", "--pid", "--fork", "--kill-child",
                    "--mount-proc", sys.executable, "-u", "-B", str(Path(__file__).resolve()),
                    *arguments, "--inside-control"]
            os.execvp(argv[0], argv)
        return run_control(args, root, config)
    except (OSError, ValueError, TypeError, KeyError, subprocess.SubprocessError) as error:
        parser.exit(2, f"experiment topology prerequisite failed: {error}\n")


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, lambda *_: (_ for _ in ()).throw(KeyboardInterrupt()))
    raise SystemExit(main())
