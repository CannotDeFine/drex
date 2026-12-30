#!/usr/bin/env python3
"""Run a private, loopback-only DReX pool and verify the remote matrix example."""

import argparse
import contextlib
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import time


class StopHandler:
    """Turn a launcher-only stop into one orderly unwinding of its services."""

    def __init__(self):
        self.deferred = False
        self.requested = False

    def __call__(self, signum, frame):
        if not self.requested:
            self.requested = True
            if not self.deferred:
                raise KeyboardInterrupt

    @contextlib.contextmanager
    def defer(self):
        # Do not interrupt Popen or wait before child ownership is settled.
        already_requested = self.requested
        self.deferred = True
        try:
            yield
        finally:
            self.deferred = False
        if self.requested and not already_requested:
            raise KeyboardInterrupt


def install_stop_handler():
    handler = StopHandler()
    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
        signal.signal(sig, handler)


def endpoint():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return f"127.0.0.1:{sock.getsockname()[1]}"


def endpoint_pair():
    """Select distinct ports when neither service has started listening."""
    with socket.socket() as controller:
        controller.bind(("127.0.0.1", 0))
        # Keep the first socket bound until the OS assigns the second port.
        return f"127.0.0.1:{controller.getsockname()[1]}", endpoint()


@contextlib.contextmanager
def service(command, marker, *, stdout=None):
    with tempfile.TemporaryFile() as log:
        handler = signal.getsignal(signal.SIGTERM)
        guard = handler.defer if isinstance(handler, StopHandler) else contextlib.nullcontext
        child = None
        try:
            with guard():
                child = subprocess.Popen(command, stdout=log if stdout is None else stdout, stderr=log)
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline and child.poll() is None:
                if marker in os.pread(log.fileno(), 65536, 0):
                    yield child
                    return
                time.sleep(0.025)
            raise RuntimeError(f"could not start {command[0]}")
        finally:
            if child is not None:
                with guard():
                    _reap(child, command, log)


def _reap(child, command, log):
    if child.poll() is None:
        child.send_signal(signal.SIGINT)
    try:
        child.wait(timeout=5)
    except subprocess.TimeoutExpired:
        child.kill()
        child.wait()
    # An operator stopping the private pool is not a service failure.
    exception = sys.exc_info()[0]
    if exception is not KeyboardInterrupt and (child.returncode or exception is not None):
        print(os.pread(log.fileno(), 65536, 0).decode(errors="replace"), file=sys.stderr)
        if child.returncode and exception is None:
            raise RuntimeError(f"{command[0]} exited with {child.returncode}")


def run(build, device, dimensions, check):
    address = endpoint()
    controller = [build / "controller/drex-controller", f"--listen_address={address}"]
    target = f"--controller_address={address}"
    client = [build / "client/drex", target]
    with service(controller, b"server.started"):
        agent = [build / "compute/drex-compute-agent", target, f"--device={device}",
                 f"--node_id=demo-{device}", f"--listen_address={endpoint()}"]
        with service(agent, b"compute.ready"):
            if dimensions:
                subprocess.run([*client, "matmul", device, *dimensions], check=True)
                return
            result = subprocess.check_output([*client, "compute", device], text=True, timeout=15)
            print(result, end="", flush=True)
            task_id = result.split()[0]
            task = json.loads(subprocess.check_output(
                [*client, "status", task_id, "--output=json"], timeout=5))
            if task.get("state") != "TASK_STATE_SUCCEEDED" or "allocation" in task:
                raise RuntimeError(f"session did not release its allocation: {task}")
            if check:
                command = [*client, "matmul", device, "2", "3", "1"]
                value = subprocess.check_output(command, input="1 -2 3 4 5 6 2 3 4\n",
                                                text=True, timeout=15)
                if value != "8\n47\n":
                    raise RuntimeError(f"incorrect matrix product: {value}")
                invalid = subprocess.run(command, input="1 2\n", capture_output=True,
                                         text=True, timeout=5)
                if invalid.returncode != 2 or invalid.stdout:
                    raise RuntimeError("accepted truncated matrix input")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("device", nargs="?", choices=["cpu", "gpu"], default="cpu")
    parser.add_argument("--matmul", nargs=3, metavar=("M", "K", "N"),
                        help="read two row-major matrices from stdin instead of using the example")
    parser.add_argument("--check", action="store_true", help="also test slot reuse and stdin validation")
    parser.add_argument("--build", type=Path,
                        default=Path(__file__).resolve().parents[1] / "build/standard")
    args = parser.parse_args()
    try:
        install_stop_handler()
        run(args.build, args.device, args.matmul, args.check)
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, RuntimeError, subprocess.SubprocessError, ValueError) as error:
        sys.exit(f"compute demo: {error}")
