#!/usr/bin/env python3
"""Run a DReX Agent and its optional node-local XSched runtime in the foreground."""

from __future__ import annotations

import argparse
from contextlib import contextmanager
import http.client
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import time


AGENT_FLAGS = frozenset("""
controller_address rpc_transport listen_transport node_id listen_address advertise_address heartbeat_interval_ms
retry_interval_ms rpc_timeout_ms cpu_profile gpu_profile enable_task_execution
workspace_root executable_root state_directory cgroup_root task_pids_limit
command_poll_timeout_ms process_termination_grace_ms lease_check_interval_ms
lease_renew_before_ms lease_renewal_duration_ms verbose_brpc_logs
xsched_probe_timeout_ms xsched_up_timeslice_us xsched_health_check_interval_ms
""".split())
PATH_FLAGS = frozenset(("workspace_root", "executable_root", "state_directory", "cgroup_root"))


def log(level: str, message: str) -> None:
    print(f"{time.strftime('%H:%M:%S')} [{level}] node > {message}",
          file=sys.stderr, flush=True)


def object_keys(value: object, allowed: set | frozenset, label: str) -> dict:
    if not isinstance(value, dict) or set(value) - allowed:
        raise ValueError(f"invalid {label} fields; allowed: {', '.join(sorted(allowed))}")
    return value


def unique_object(pairs: list) -> dict:
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate configuration field: {key}")
        result[key] = value
    return result


def config_path(value: object, base: Path) -> Path:
    if not isinstance(value, str) or not value or "\0" in value:
        raise ValueError("paths must be nonempty strings without NUL bytes")
    path = Path(value)
    return (base / path).resolve()


def source_layout() -> bool:
    script = Path(__file__).resolve()
    return script.parent.name == "lib" and script.parent.parent.name == "scripts"


def lock_path() -> Path:
    script = Path(__file__).resolve()
    if source_layout():
        return script.parents[2] / "cmake/xsched.lock.json"
    return script.parent.parent / "share/drex/xsched.lock.json"


def load_config(path: Path) -> dict:
    """Validate node JSON and resolve local paths relative to its configuration."""
    path = path.resolve()
    data = object_keys(json.loads(path.read_text(), object_pairs_hook=unique_object),
                       {"agent_binary", "agent", "xsched"}, "node")
    script = Path(__file__).resolve()
    source_root = script.parents[2]
    in_source = source_layout()
    default_agent = (source_root / "build/standard/agent/drex-agent" if in_source
                     else script.parent / "drex-agent")
    binary = config_path(data.get("agent_binary", str(default_agent)), path.parent)
    flags = object_keys(data.get("agent", {}), AGENT_FLAGS, "agent")
    for name, value in flags.items():
        if type(value) not in (str, int, bool) or "\0" in str(value):
            raise ValueError(f"agent.{name} must be a string, integer, or boolean")
        if name in ("rpc_transport", "listen_transport") and value not in ("tcp", "rdma"):
            raise ValueError(f"agent.{name} must be tcp or rdma")
    if not flags.get("node_id"):
        raise ValueError("agent.node_id is required")
    args = [str(binary)]
    for name, value in flags.items():
        if name in PATH_FLAGS:
            value = str(config_path(value, path.parent))
        elif isinstance(value, bool):
            value = str(value).lower()
        args.append(f"--{name}={value}")
    scheduler = object_keys(data.get("xsched", {}),
                            {"mode", "prefix", "port", "startup_timeout_seconds",
                             "allow_remote_listener"}, "xsched")
    mode = scheduler.get("mode", "none")
    if mode not in ("none", "managed", "external"):
        raise ValueError("xsched.mode must be none, managed, or external")
    port = scheduler.get("port", 50000)
    timeout = scheduler.get("startup_timeout_seconds", 15)
    if type(port) is not int or not 1 <= port <= 65535:
        raise ValueError("xsched.port must be an integer in 1..65535")
    if type(timeout) is not int or not 1 <= timeout <= 300:
        raise ValueError("xsched.startup_timeout_seconds must be an integer in 1..300")
    if mode == "managed" and scheduler.get("allow_remote_listener") is not True:
        raise ValueError("pinned xserver binds 0.0.0.0; restrict it with your firewall, then "
                         "set xsched.allow_remote_listener=true to acknowledge this exposure")
    prefix = None
    if mode != "none":
        if in_source:
            lock = json.loads((source_root / "cmake/xsched.lock.json").read_text())
            default_prefix = source_root / "3rdparty/install/xsched" / lock["revision"]
        else:
            default_prefix = script.parent.parent / "libexec/drex/xsched"
        prefix = config_path(scheduler.get("prefix", str(default_prefix)), path.parent)
        args.extend(["--scheduling_backend=xsched-cuda-up",
                     f"--xsched_library_directory={prefix / 'lib'}",
                     f"--xsched_server_address=127.0.0.1:{port}"])
    else:
        args.append("--scheduling_backend=none")
    return {"agent": args, "mode": mode, "prefix": prefix, "port": port, "timeout": timeout}


def validate_files(config: dict) -> None:
    """Check runtime artifacts and provenance without launching either process."""
    binary = Path(config["agent"][0])
    if not binary.is_file() or not os.access(binary, os.X_OK):
        raise ValueError(f"Agent executable is unavailable: {binary}")
    prefix = config["prefix"]
    if prefix is None:
        return
    shim = prefix / "lib/libshimcuda.so"
    for name in ("libshimcuda.so", "libhalcuda.so", "libpreempt.so"):
        if not (prefix / "lib" / name).is_file():
            raise ValueError(f"XSched library is unavailable: {prefix / 'lib' / name}")
    for name in ("libcuda.so", "libcuda.so.1"):
        alias = prefix / "lib" / name
        if not alias.is_symlink() or alias.resolve() != shim.resolve():
            raise ValueError(f"XSched alias must resolve to libshimcuda.so: {alias}")
    if config["mode"] == "managed":
        expected = json.loads(lock_path().read_text())
        manifest = prefix / "share/drex/xsched.lock.json"
        if not manifest.is_file() or json.loads(manifest.read_text()) != expected:
            raise ValueError("managed XSched must match the runtime lock; rebuild with "
                             "scripts/build_deps.sh --with-xsched=cuda or use external mode")
        server = prefix / "bin/xserver"
        if not server.is_file() or not os.access(server, os.X_OK):
            raise ValueError(f"XSched server is unavailable: {server}")


def ipc_in_use(path: Path = Path("/proc/sysvipc/msg")) -> bool:
    # The pinned Linux XSched uses SysV message queue key 1. A second receiver
    # would delete the first receiver's queue, even if its HTTP port differs.
    lines = path.read_text().splitlines()
    if not lines or not lines[0].split() or lines[0].split()[0] != "key":
        raise ValueError("cannot inspect the XSched IPC namespace")
    return any(line.split() and int(line.split()[0]) == 1 for line in lines[1:])


def domain_lock_name() -> str:
    return f"\0drex-xsched-{os.stat('/proc/self/ns/ipc').st_ino}"


@contextmanager
def managed_guard(port: int):
    """Hold exclusive launcher ownership without deleting existing IPC state."""
    # Abstract sockets cannot be redirected through a filesystem symlink and
    # serialize DReX launchers across users in the same network namespace.
    with socket.socket(socket.AF_UNIX) as guard:
        try:
            guard.bind(domain_lock_name())
        except OSError as error:
            raise ValueError("another DReX launcher owns this XSched domain") from error
        if ipc_in_use():
            raise ValueError("XSched IPC key 1 already exists; use external mode. "
                             "No existing server or IPC queue was modified")
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
            try:
                probe.bind(("0.0.0.0", port))
            except OSError as error:
                raise ValueError(f"XSched port {port} is occupied; use external mode") from error
        yield


def policy_ready(port: int) -> bool:
    # A direct loopback connection deliberately ignores HTTP proxy variables.
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=0.3)
    try:
        connection.request("GET", "/policy")
        response = connection.getresponse()
        body = response.read(4097)
        if response.status != 200 or len(body) > 4096:
            return False
        value = json.loads(body)
        return isinstance(value, dict) and type(value.get("policy")) is int and value["policy"] == 4
    except (OSError, ValueError, http.client.HTTPException):
        return False
    finally:
        connection.close()


def stop_process(process: subprocess.Popen | None, sig: int, name: str) -> None:
    if process is None or process.poll() is not None:
        return
    log("INFO", f"{name}.stopping")
    try:
        process.send_signal(sig)
    except ProcessLookupError:
        pass
    # Never SIGKILL the Agent: it must reap workloads before XSched is stopped.
    try:
        process.wait(timeout=10)
    except subprocess.TimeoutExpired:
        if name == "agent":
            log("WARN", "agent cleanup is still running; keeping XSched alive until it exits")
            process.wait()
        else:
            log("WARN", "owned xserver did not stop; terminating it after Agent shutdown")
            process.kill()
            process.wait()


def supervise(config: dict) -> int:
    """Run owned processes in the foreground and stop the Agent before XSched."""
    stopping = False

    def request_stop(_signum, _frame):
        nonlocal stopping
        stopping = True

    previous = {sig: signal.signal(sig, request_stop) for sig in (signal.SIGINT, signal.SIGTERM)}
    server = None
    agent = None
    server_failure_reported = False
    try:
        if config["mode"] == "managed":
            environment = os.environ.copy()
            library = str(config["prefix"] / "lib")
            environment["LD_LIBRARY_PATH"] = library + (
                ":" + environment["LD_LIBRARY_PATH"] if environment.get("LD_LIBRARY_PATH") else "")
            log("WARN", f"xserver.starting listener=0.0.0.0:{config['port']} policy=UP")
            server = subprocess.Popen([str(config["prefix"] / "bin/xserver"), "UP",
                                       str(config["port"])], env=environment, start_new_session=True)
        if config["mode"] != "none":
            deadline = time.monotonic() + config["timeout"]
            while not stopping:
                if server is not None and server.poll() is not None:
                    raise ValueError(f"owned xserver exited before readiness: {server.returncode}")
                if policy_ready(config["port"]):
                    break
                if time.monotonic() >= deadline:
                    raise ValueError("XSched did not become ready with UP policy 4 before timeout")
                time.sleep(0.1)
        if stopping:
            return 0
        log("INFO", f"agent.starting scheduler={config['mode']}")
        # Do not inject XSched's CUDA interception directory into the Agent.
        agent = subprocess.Popen(config["agent"], start_new_session=True)
        while not stopping:
            if agent.poll() is not None:
                if agent.returncode:
                    log("ERROR", "agent exited abnormally; inspect task cgroups and process groups before restarting")
                return agent.returncode if agent.returncode >= 0 else 128 - agent.returncode
            if server is not None and server.poll() is not None and not server_failure_reported:
                log("ERROR", "owned xserver exited; GPU admission is degraded; keeping Agent and CPU execution alive")
                server_failure_reported = True
            time.sleep(0.1)
        return 0
    finally:
        stop_process(agent, signal.SIGTERM, "agent")
        stop_process(server, signal.SIGINT, "xserver")
        for sig, handler in previous.items():
            signal.signal(sig, handler)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", required=True, type=Path, help="node JSON configuration")
    parser.add_argument("--check", action="store_true",
                        help="validate configuration and files; do not launch processes")
    args = parser.parse_args()
    try:
        config = load_config(args.config)
        validate_files(config)
        if args.check:
            print(json.dumps(config, default=str, indent=2))
            return 0
        if config["mode"] == "managed":
            with managed_guard(config["port"]):
                return supervise(config)
        return supervise(config)
    except (OSError, ValueError) as error:
        log("ERROR", str(error))
        return 1


if __name__ == "__main__":
    sys.exit(main())
