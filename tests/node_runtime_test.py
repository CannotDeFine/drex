#!/usr/bin/env python3
"""Deterministic launcher tests: fake child processes, no XSched or GPU access."""

import importlib.util
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("node_runtime", ROOT / "scripts/lib/node_runtime.py")
runtime = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(runtime)

FAKE_PROCESS = r'''#!/usr/bin/env python3
import http.server
import os
from pathlib import Path
import signal
import sys
import threading
import time

root = Path(__file__).resolve().parents[2]
is_server = Path(sys.argv[0]).name == "xserver"
name = "server" if is_server else "agent"
def record(message):
    with (root / "events").open("a") as output:
        output.write(message + "\n")
def stop(signum, frame):
    if name == "agent":
        time.sleep(0.15)
    record(name + ".stop")
    sys.exit(0)
signal.signal(signal.SIGINT, stop)
signal.signal(signal.SIGTERM, stop)
record(name + ".start")
record(name + ".library=" + os.environ.get("LD_LIBRARY_PATH", ""))
if is_server:
    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            body = b'{"policy": 4}'
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        def log_message(self, *args):
            pass
    server = http.server.HTTPServer(("127.0.0.1", int(sys.argv[2])), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
else:
    record("agent.args=" + repr(sys.argv[1:]))
while True:
    if (root / (name + ".fail")).exists():
        record(name + ".fail")
        sys.exit(7)
    time.sleep(0.02)
'''


class NodeRuntimeTest(unittest.TestCase):
    def test_transport_flags_are_independent_and_validate_without_hardware(self):
        self.data["agent"].update(rpc_transport="rdma", listen_transport="tcp")
        arguments = self.config()["agent"]
        self.assertIn("--rpc_transport=rdma", arguments)
        self.assertIn("--listen_transport=tcp", arguments)
        for field in ("rpc_transport", "listen_transport"):
            for value in ("auto", True, 1):
                self.data["agent"][field] = value
                with self.assertRaisesRegex(ValueError, "tcp or rdma"):
                    self.config()
            self.data["agent"][field] = "tcp"

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="drex-node-test-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.prefix = self.root / "runtime"
        (self.prefix / "bin").mkdir(parents=True)
        (self.prefix / "lib").mkdir()
        (self.prefix / "share/drex").mkdir(parents=True)
        (self.prefix / "share/drex/xsched.lock.json").write_text(
            (ROOT / "cmake/xsched.lock.json").read_text())
        lock_patch = mock.patch.object(runtime, "domain_lock_name",
                                       return_value=f"\0drex-xsched-test-{os.getpid()}")
        lock_patch.start()
        self.addCleanup(lock_patch.stop)
        for name in ("agent", "xserver"):
            target = self.prefix / "bin" / name
            target.write_text(FAKE_PROCESS)
            target.chmod(0o755)
        for name in ("libshimcuda.so", "libhalcuda.so", "libpreempt.so"):
            (self.prefix / "lib" / name).touch()
        for name in ("libcuda.so", "libcuda.so.1"):
            (self.prefix / "lib" / name).symlink_to("libshimcuda.so")
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            self.port = probe.getsockname()[1]
        self.path = self.root / "node.json"
        self.data = {
            "agent_binary": str(self.prefix / "bin/agent"),
            "agent": {"node_id": "test", "controller_address": "127.0.0.1:8070",
                      "workspace_root": "path with spaces;$(false)", "enable_task_execution": True},
            "xsched": {"mode": "managed", "prefix": str(self.prefix), "port": self.port,
                       "allow_remote_listener": True, "startup_timeout_seconds": 1}}

    def config(self):
        self.path.write_text(json.dumps(self.data))
        return runtime.load_config(self.path)

    def events(self):
        path = self.root / "events"
        return path.read_text().splitlines() if path.exists() else []

    def wait_event(self, event):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            if event in self.events():
                return
            time.sleep(0.02)
        self.fail(f"missing {event}: {self.events()}")

    def start(self):
        self.config()
        # Skip the real machine's global IPC guard: only fake children are used.
        code = ("import runpy,sys; m=runpy.run_path(sys.argv[1]); "
                "sys.exit(m['supervise'](m['load_config'](m['Path'](sys.argv[2]))))")
        output = (self.root / "output").open("w")
        self.addCleanup(output.close)
        child = subprocess.Popen([sys.executable, "-B", "-c", code,
                                  str(ROOT / "scripts/lib/node_runtime.py"), str(self.path)],
                                 stdout=output, stderr=output)
        def cleanup():
            if child.poll() is None:
                child.terminate()
                child.wait(timeout=5)
        self.addCleanup(cleanup)
        return child

    def test_config_paths_and_no_shell_interpretation(self):
        config = self.config()
        runtime.validate_files(config)
        self.assertIn(f"--workspace_root={self.root}/path with spaces;$(false)", config["agent"])
        self.assertIn("--enable_task_execution=true", config["agent"])
        self.assertIn("--scheduling_backend=xsched-cuda-up", config["agent"])

    def test_reject_unsafe_or_unknown_configuration(self):
        changes = [({"flagfile": "bad"}, None), ({"scheduling_backend": "none"}, None),
                   (None, {"mode": "invalid"}), (None, {"port": True}),
                   (None, {"port": 65536}), (None, {"startup_timeout_seconds": 0}),
                   (None, {"allow_remote_listener": False})]
        for agent, scheduler in changes:
            original = json.loads(json.dumps(self.data))
            if agent:
                self.data["agent"].update(agent)
            if scheduler:
                self.data["xsched"].update(scheduler)
            with self.assertRaises(ValueError):
                self.config()
            self.data = original
        self.path.write_text('{"agent": {}, "agent": {}}')
        with self.assertRaisesRegex(ValueError, "duplicate"):
            runtime.load_config(self.path)

    def test_reject_invalid_alias(self):
        (self.prefix / "lib/libcuda.so").unlink()
        (self.prefix / "lib/libcuda.so").touch()
        with self.assertRaisesRegex(ValueError, "alias"):
            runtime.validate_files(self.config())

    def test_managed_provenance_is_required(self):
        (self.prefix / "share/drex/xsched.lock.json").write_text('{}')
        with self.assertRaisesRegex(ValueError, "runtime lock"):
            runtime.validate_files(self.config())
        self.data["xsched"]["mode"] = "external"
        runtime.validate_files(self.config())

    def test_install_inside_repository_uses_installed_defaults(self):
        self.data.pop("agent_binary")
        self.data["xsched"].pop("prefix")
        with mock.patch.object(runtime, "__file__", str(ROOT / "local/bin/drex-node")):
            config = self.config()
            self.assertEqual(config["agent"][0], str(ROOT / "local/bin/drex-agent"))
            self.assertEqual(config["prefix"], ROOT / "local/libexec/drex/xsched")
            self.assertEqual(runtime.lock_path(), ROOT / "local/share/drex/xsched.lock.json")

    def test_existing_ipc_is_not_removed(self):
        table = self.root / "msg"
        table.write_text("key msqid\n1 123\n")
        self.assertTrue(runtime.ipc_in_use(table))
        table.write_text("key msqid\n5 123\n")
        self.assertFalse(runtime.ipc_in_use(table))
        with mock.patch.object(runtime, "ipc_in_use", return_value=True):
            with self.assertRaisesRegex(ValueError, "already exists"):
                with runtime.managed_guard(self.port):
                    self.fail("must not start a second server")

    def test_managed_lock_and_port_conflict(self):
        with mock.patch.object(runtime, "ipc_in_use", return_value=False):
            with runtime.managed_guard(self.port):
                with self.assertRaisesRegex(ValueError, "another DReX"):
                    with runtime.managed_guard(self.port):
                        self.fail("duplicate launcher acquired the lock")
            with socket.socket() as occupied:
                occupied.bind(("127.0.0.1", self.port))
                with self.assertRaisesRegex(ValueError, "occupied"):
                    with runtime.managed_guard(self.port):
                        self.fail("occupied port was accepted")

    def test_shutdown_order_and_environment(self):
        child = self.start()
        self.wait_event("agent.start")
        child.send_signal(signal.SIGINT)
        self.assertEqual(child.wait(timeout=5), 0)
        events = self.events()
        self.assertLess(events.index("agent.stop"), events.index("server.stop"))
        self.assertIn(f"server.library={self.prefix}/lib" + (
            ":" + os.environ["LD_LIBRARY_PATH"] if os.environ.get("LD_LIBRARY_PATH") else ""), events)
        self.assertIn("agent.library=" + os.environ.get("LD_LIBRARY_PATH", ""), events)

    def test_server_failure_keeps_agent_alive_without_restart(self):
        child = self.start()
        self.wait_event("agent.start")
        (self.root / "server.fail").touch()
        with self.assertRaises(subprocess.TimeoutExpired):
            child.wait(timeout=0.5)
        self.assertNotIn("agent.stop", self.events())
        self.assertEqual(self.events().count("server.start"), 1)
        child.terminate()
        self.assertEqual(child.wait(timeout=5), 0)
        self.assertIn("agent.stop", self.events())

    def test_agent_failure_stops_owned_server(self):
        child = self.start()
        self.wait_event("agent.start")
        (self.root / "agent.fail").touch()
        self.assertEqual(child.wait(timeout=5), 7)
        self.assertIn("server.stop", self.events())

    def test_external_mode_does_not_stop_server(self):
        server = subprocess.Popen([str(self.prefix / "bin/xserver"), "UP", str(self.port)])
        self.addCleanup(lambda: runtime.stop_process(server, signal.SIGINT, "xserver"))
        self.wait_event("server.start")
        self.data["xsched"]["mode"] = "external"
        self.data["xsched"]["allow_remote_listener"] = False
        child = self.start()
        self.wait_event("agent.start")
        child.terminate()
        self.assertEqual(child.wait(timeout=5), 0)
        self.assertIsNone(server.poll())
        self.assertNotIn("server.stop", self.events())

    def test_readiness_timeout_does_not_start_agent(self):
        self.data["xsched"]["mode"] = "external"
        child = self.start()
        self.assertNotEqual(child.wait(timeout=5), 0)
        self.assertNotIn("agent.start", self.events())

    def test_managed_readiness_failure_cleans_server(self):
        server = self.prefix / "bin/xserver"
        server.write_text(FAKE_PROCESS.replace('body = b\'{"policy": 4}\'',
                                               'body = b\'{"policy": 1}\''))
        child = self.start()
        self.assertNotEqual(child.wait(timeout=5), 0)
        self.assertNotIn("agent.start", self.events())
        self.assertIn("server.stop", self.events())

    def test_stop_during_startup(self):
        server = self.prefix / "bin/xserver"
        server.write_text(FAKE_PROCESS.replace('body = b\'{"policy": 4}\'',
                                               'body = b\'{"policy": 1}\''))
        child = self.start()
        self.wait_event("server.start")
        child.terminate()
        self.assertEqual(child.wait(timeout=5), 0)
        self.assertNotIn("agent.start", self.events())
        self.assertIn("server.stop", self.events())

    def test_policy_validation(self):
        for body, expected in ((b'{"policy":4}', True), (b'{"policy":1}', False),
                               (b'{"policy":"4"}', False), (b'[]', False),
                               (b'bad', False), (b' ' * 4097, False)):
            connection = mock.MagicMock()
            connection.getresponse.return_value.status = 200
            connection.getresponse.return_value.read.return_value = body
            with mock.patch.object(runtime.http.client, "HTTPConnection", return_value=connection):
                self.assertEqual(runtime.policy_ready(self.port), expected)
            connection.close.assert_called_once()

    def test_cpu_mode_and_check_are_non_launching(self):
        self.data["xsched"] = {"mode": "none"}
        self.config()
        checked = subprocess.run([sys.executable, "-B", str(ROOT / "scripts/lib/node_runtime.py"),
                                  "--config", str(self.path), "--check"], capture_output=True)
        self.assertEqual(checked.returncode, 0, checked.stderr)
        self.assertEqual(self.events(), [])
        child = self.start()
        self.wait_event("agent.start")
        child.terminate()
        self.assertEqual(child.wait(timeout=5), 0)
        self.assertNotIn("server.start", self.events())


if __name__ == "__main__":
    unittest.main()
