#!/usr/bin/env python3
"""Role-boundary tests; opt-in namespace probe never accesses a GPU."""

from contextlib import ExitStack, redirect_stderr, redirect_stdout
import base64
import hashlib
import io
import json
import os
from pathlib import Path
import socket
import shutil
import subprocess
import sys
import tempfile
import unittest
from types import SimpleNamespace
from unittest import mock

from role_transport import Channel, DeviceSession, EvidenceReceiver, validate_collected
import topology


class TransportTest(unittest.TestCase):
    def test_channel_handles_multiple_frames_and_eof(self):
        read_fd, write_fd = os.pipe()
        with os.fdopen(read_fd, "rb", buffering=0) as reader, os.fdopen(write_fd, "wb", buffering=0) as writer:
            channel = Channel(reader, writer, timeout=.1)
            channel.send({"kind": "first", "literal": "a b;$(no shell)\n"})
            channel.send({"kind": "second"})
            self.assertEqual(channel.receive()["literal"], "a b;$(no shell)\n")
            self.assertEqual(channel.receive()["kind"], "second")
            with self.assertRaises(TimeoutError):
                channel.receive()
            writer.close()
            with self.assertRaises(ConnectionError):
                channel.receive()

    def test_device_client_is_delegated_to_control_and_errors_propagate(self):
        channel = mock.Mock()
        channel.receive.return_value = {"kind": "client-result", "value": {"state": "running"}}
        session = DeviceSession(channel, {"device_results": "/device/results"})
        self.assertEqual(session.client("get", ["task"]), {"state": "running"})
        channel.send.assert_called_once_with({"kind": "client", "action": "get", "args": ["task"], "table": False})
        channel.receive.return_value = {"kind": "client-result", "error": "Controller unreachable"}
        with self.assertRaisesRegex(RuntimeError, "unreachable"):
            session.client("get", ["task"])

    def test_copy_is_independent_checksummed_and_read_only_after_collection(self):
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            device, control = base / "device", base / "control"
            (device / "workspace").mkdir(parents=True)
            control.mkdir()
            data = b"original raw evidence\n" * 20000
            (device / "workspace/low.csv").write_bytes(data)
            receiver = EvidenceReceiver(control)
            channel = mock.Mock()
            channel.send.side_effect = receiver.accept
            session = DeviceSession(channel, {"device_results": str(device)})
            session.record_run(device)
            session.publish()
            self.assertEqual((control / "workspace/low.csv").read_bytes(), data)
            self.assertNotEqual((control / "workspace/low.csv").stat().st_ino,
                                (device / "workspace/low.csv").stat().st_ino)
            topology.write_json(control / "topology.json", {"status": "completed", "roles_separated": True,
                                                            "evidence": receiver.manifest})
            validate_collected(control)
            (control / "workspace/low.csv").write_bytes(b"changed")
            with self.assertRaisesRegex(ValueError, "changed"):
                validate_collected(control)

    def test_receiver_rejects_unsafe_duplicate_and_corrupt_evidence(self):
        with tempfile.TemporaryDirectory() as directory:
            receiver = EvidenceReceiver(Path(directory))
            self.addCleanup(receiver.close)
            for name in ("../outside", "/absolute", "control/metadata.json", "topology.json", "a/../b", "a\\b", "", ".", 1):
                with self.subTest(name=name), self.assertRaises(ValueError):
                    receiver.accept({"kind": "file", "name": name})
            receiver.accept({"kind": "file", "name": "result.json"})
            receiver.accept({"kind": "chunk", "data": base64.b64encode(b"data").decode()})
            with self.assertRaisesRegex(ValueError, "checksum"):
                receiver.accept({"kind": "file-end", "size": 4, "sha256": "wrong"})
            receiver.close()
            with self.assertRaisesRegex(ValueError, "duplicate"):
                receiver.accept({"kind": "file", "name": "result.json"})

    def test_incomplete_topology_never_becomes_offline_acceptance(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            validate_collected(path)  # Historical records are not rewritten.
            for status in ("incomplete", "error", "device-error", "interrupted"):
                topology.write_json(path / "topology.json", {"status": status, "roles_separated": True})
                with self.assertRaisesRegex(ValueError, "did not complete"):
                    validate_collected(path)


class ControlTest(unittest.TestCase):
    def test_client_operations_wait_for_the_owned_controller_to_bind(self):
        with tempfile.TemporaryDirectory() as directory:
            log = Path(directory) / "controller.log"
            log.write_text("server bind failed\n")
            process = mock.Mock()
            process.poll.return_value = 1
            with self.assertRaisesRegex(RuntimeError, "Controller exited"):
                topology.wait_controller(process, log)
            process.poll.return_value = None
            with self.assertRaisesRegex(RuntimeError, "confirm startup"):
                topology.wait_controller(process, log, timeout=.001)
            log.write_text("controller > server.started listen=10.0.0.1:18070\n")
            topology.wait_controller(process, log)

    def test_local_setup_refuses_to_modify_an_unisolated_host_network(self):
        with ExitStack() as stack, mock.patch.object(os, "getpid", return_value=123), \
                mock.patch.object(topology, "command") as command:
            with self.assertRaisesRegex(ValueError, "private control namespace"):
                topology.connect_local_device(stack, {})
            command.assert_not_called()
        with ExitStack() as stack, mock.patch.object(os, "getpid", return_value=1), \
                mock.patch.object(topology, "command", return_value='[{"ifname":"lo"},{"ifname":"eth0"}]') as command:
            with self.assertRaisesRegex(ValueError, "host network was not changed"):
                topology.connect_local_device(stack, {})
            command.assert_called_once_with("ip", "-json", "link")

    def test_control_reanalyzes_completed_evidence_and_never_accepts_partial_transfers(self):
        for case in ("pass", "fail", "strict-fail", "corrupt", "disconnect", "analysis-disagrees"):
            with self.subTest(case=case), tempfile.TemporaryDirectory() as directory, ExitStack() as stack:
                root = Path(directory)
                (root / "experiments/02-cpu-utilization").mkdir(parents=True)
                args = SimpleNamespace(device="cpu", drex_build_dir=root / "control-build", device_root=None,
                                       device_build_dir=None, controller_address=None, device_address=None,
                                       cgroup_root=Path("/device/cgroup"), strict=case == "strict-fail", device_host=None)
                passed = case not in ("fail", "strict-fail")
                frames = [{"kind": "device-info", "value": {"network_namespace": "net:[device-fixture]",
                                                             "source_hashes_verified": True}}]
                result = {"experiment": "02-cpu-utilization", "status": "passed" if passed else "failed",
                          "execution_status": "completed", "passed": passed}
                for name, value in (("config.json", {}), ("result.json", result)):
                    data = json.dumps(value).encode()
                    frames += [{"kind": "file", "name": name}, {"kind": "chunk", "data": base64.b64encode(data).decode()},
                               {"kind": "file-end", "size": len(data), "sha256": hashlib.sha256(data).hexdigest()}]
                if case == "corrupt":
                    frames[-1]["sha256"] = "wrong"
                if case == "disconnect":
                    frames[-1] = ConnectionError("fixture disconnected")
                else:
                    frames.append({"kind": "done", "exit_code": 1 if case == "strict-fail" else 0})
                process, channel = mock.Mock(), mock.Mock()
                process.stdin, process.stdout = io.BytesIO(), io.BytesIO()
                process.poll.return_value = 0
                process.wait.return_value = 0
                channel.receive.side_effect = frames
                stack.enter_context(mock.patch.object(topology, "connect_local_device", return_value=(process, channel)))
                stack.enter_context(mock.patch.object(topology, "source_hashes", return_value={}))
                stack.enter_context(mock.patch.object(topology, "command"))
                analysis = stack.enter_context(mock.patch.object(topology, "load_analysis"))
                analysis.return_value.analyze_directory.return_value = {"passed": not passed if case == "analysis-disagrees" else passed}
                stack.enter_context(redirect_stdout(io.StringIO()))
                stack.enter_context(redirect_stderr(io.StringIO()))
                code = topology.run_control(args, root, {})
                expected = 2 if case in ("corrupt", "disconnect", "analysis-disagrees") else 1 if case == "strict-fail" else 0
                self.assertEqual(code, expected)
                run = next((root / "experiments/02-cpu-utilization/results").iterdir())
                recorded = json.loads((run / "topology.json").read_text())
                self.assertEqual(recorded["status"], "error" if expected == 2 else "completed")
                if expected == 2:
                    with self.assertRaises(ValueError):
                        validate_collected(run)
                else:
                    validate_collected(run)
                    self.assertEqual(json.loads((run / "result.json").read_text()), result)

    def test_client_is_owned_by_control_and_preserves_literal_device_paths(self):
        response = mock.Mock(returncode=0, stdout='{"task":"fixture"}', stderr="")
        arguments = ["--working_directory=/device/a b;literal", "--", "/device/bin/workload", "--output=literal"]
        with mock.patch.object(subprocess, "run", return_value=response) as run:
            value = topology.client_request(Path("/control/build"), "10.203.0.1:18070",
                                            {"action": "submit", "args": arguments, "table": False})
        self.assertEqual(value, {"task": "fixture"})
        self.assertEqual(run.call_args.args[0][0], "/control/build/client/drex")
        self.assertIn("--controller_address=10.203.0.1:18070", run.call_args.args[0])
        self.assertEqual(run.call_args.args[0][-len(arguments):], arguments)
        for action, arguments in (("submit", ["--cpu_core_count=1", "--memory_bytes=67108864", "--cpu_util=25",
                                               "--", "/device/cpu-workload"]), ("cancel", ["low"])):
            with mock.patch.object(subprocess, "run", return_value=response) as run:
                topology.client_request(Path("/control/build"), "10.203.0.1:18070",
                                        {"action": action, "args": arguments, "table": False})
            self.assertEqual(run.call_args.args[0][-len(arguments):], arguments)
        for action, args in (("config", []), ("get", ["--controller_address=other:1"]),
                             ("get", ["--flagfile=/device/override"]), ("get", ["--fromenv=output"]),
                             ("get", ["-controller_address=other:1"]), ("nodes", ["--undefok=output"])):
            with self.assertRaises(ValueError):
                topology.client_request(Path("/control"), "10.203.0.1:18070",
                                        {"action": action, "args": args, "table": False})

    def test_ssh_bootstrap_never_interpolates_paths_into_shell_command(self):
        process, channel = mock.Mock(), mock.Mock()
        channel.receive.return_value = {"kind": "ready"}
        plan = {"device_root": "/device/a b;$(literal)", "device": "gpu"}
        with ExitStack() as stack, mock.patch.object(topology.subprocess, "Popen", return_value=process) as launch, \
                mock.patch.object(topology, "Channel", return_value=channel):
            topology.connect_remote_device(stack, "device-alias", plan)
            process.poll.return_value = 0
        argv = launch.call_args.args[0]
        self.assertEqual(argv[-1], topology.SSH_BOOTSTRAP)
        self.assertNotIn(plan["device_root"], argv[-1])
        self.assertEqual(channel.send.call_args.args[0]["device_root"], plan["device_root"])
        for host in ("-oProxyCommand=bad", "two hosts", ""):
            with ExitStack() as stack, self.assertRaises(ValueError):
                topology.connect_remote_device(stack, host, plan)

    def test_cpu_scope_preparation_keeps_the_role_separated_entrypoint(self):
        root = Path(__file__).resolve().parent.parent
        argv = ["topology.py", "cpu", "--duration-seconds=75"]
        with mock.patch.object(sys, "argv", argv), mock.patch.object(os, "execvp", side_effect=RuntimeError("exec")) as execute:
            with self.assertRaisesRegex(RuntimeError, "exec"):
                topology.main()
        command = execute.call_args.args[1]
        self.assertEqual(command[:5], ["sudo", "--", "systemd-run", "--scope", "--quiet"])
        self.assertIn(str(root / "experiments/02-cpu-utilization/delegate.py"), command)

    def test_cpu_end_to_end_uses_its_own_scope_and_requires_remote_runtime_addresses(self):
        root = Path(__file__).resolve().parent.parent
        with mock.patch.object(os, "access", return_value=True), \
                mock.patch.object(os, "execvp", side_effect=RuntimeError("exec")) as execute:
            with self.assertRaisesRegex(RuntimeError, "exec"):
                topology.main(["cpu-e2e", "--duration-seconds=30"])
        command = execute.call_args.args[1]
        self.assertIn(str(root / "experiments/04-cpu-end-to-end/delegate.py"), command)
        with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as error:
            topology.main(["cpu-e2e", "--device-host=fixture", "--device-root=/device",
                           "--cgroup-root=/device/tasks", "--check"])
        self.assertEqual(error.exception.code, 2)
        with mock.patch.object(os, "access", return_value=True), redirect_stdout(io.StringIO()):
            self.assertEqual(topology.main(["cpu-e2e", "--device-host=fixture", "--device-root=/device",
                                           "--cgroup-root=/device/tasks", "--controller-address=10.0.0.1:18070",
                                           "--device-address=10.0.0.2", "--check"]), 0)

    def test_all_configurations_validate_without_starting_devices(self):
        for device in topology.EXPERIMENTS:
            with mock.patch.object(sys, "argv", ["topology.py", device, "--check"]), \
                    mock.patch.object(os, "access", return_value=True), redirect_stdout(io.StringIO()):
                self.assertEqual(topology.main(), 0)

    @unittest.skipUnless(os.environ.get("DREX_EXPERIMENT_NETWORK_TESTS") == "1", "opt-in network namespace probe")
    def test_real_two_namespace_network_and_independent_evidence(self):
        result = subprocess.run(["unshare", "--user", "--map-root-user", "--net", "--pid", "--fork", "--kill-child",
                                 "--mount-proc", sys.executable, "-B", __file__, "--network-control"],
                                capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("separate networks, separate evidence, TCP verified", result.stdout)

    @unittest.skipUnless(os.environ.get("DREX_EXPERIMENT_NETWORK_TESTS") == "1", "opt-in role startup probe")
    def test_production_workers_retain_prerequisite_errors_before_agent_startup(self):
        repository = Path(__file__).resolve().parent.parent
        for selector in ("gpu", "gpu-switch", "cpu-e2e"):
            with self.subTest(selector=selector), tempfile.TemporaryDirectory(prefix="drex-role-startup-") as directory:
                root = Path(directory)
                experiments = root / "experiments"
                experiments.mkdir()
                for name in ("topology.py", "device_worker.py", "role_transport.py", "experiment_output.py", "cli.py", "run.sh"):
                    shutil.copy2(repository / "experiments" / name, experiments / name)
                selected = topology.EXPERIMENTS[selector]
                shutil.copytree(repository / "experiments" / selected, experiments / selected,
                                ignore=shutil.ignore_patterns("build", "results", "__pycache__"))
                for relative in ("controller/drex-controller", "client/drex", "agent/drex-agent"):
                    target = root / "build/standard" / relative
                    target.parent.mkdir(parents=True, exist_ok=True)
                    target.symlink_to(repository / "build/standard" / relative)
                workload = experiments / selected / "build"
                workload.mkdir()
                binary = ("cpu-end-to-end-workload" if selector == "cpu-e2e" else
                          "gpu-utilization-workload" if selector == "gpu" else "runtime-share-workload")
                (workload / binary).symlink_to("/usr/bin/true")
                (root / "scripts").mkdir()
                (root / "scripts/run_node.sh").symlink_to(repository / "scripts/run_node.sh")
                tools = root / "fixture-tools"
                tools.mkdir()
                query = tools / "nvidia-smi"
                query.write_text('#!/usr/bin/python3\nimport sys\n'
                                 'print("GPU-fixture, simulated-busy-device, fixture-driver, 7.0" '
                                 'if any(a.startswith("--query-gpu=") for a in sys.argv) '
                                 'else "424242, fixture-busy-device")\n')
                query.chmod(0o755)
                environment = dict(os.environ, PATH=str(tools) + os.pathsep + os.environ["PATH"])
                options = ["--cgroup-root=/sys/fs/cgroup"] if selector == "cpu-e2e" else []
                completed = subprocess.run(["bash", str(experiments / "run.sh"), selector, "run", *options],
                                           capture_output=True, text=True, env=environment, timeout=20)
                self.assertEqual(completed.returncode, 2, completed.stdout + completed.stderr)
                run = next((experiments / selected / "results").iterdir())
                recorded = json.loads((run / "topology.json").read_text())
                self.assertEqual(recorded["status"], "device-error")
                self.assertNotEqual(recorded["control"]["network_namespace"], recorded["device"]["network_namespace"])
                expected = "dedicated cgroup subtree" if selector == "cpu-e2e" else "GPU compute processes already exist"
                self.assertIn(expected, json.loads((run / "result.json").read_text())["error"])
                self.assertIn("result.json", recorded["evidence"])
                self.assertFalse((run / "node.log").exists(), "busy-device refusal must precede Agent/XSched startup")
                self.assertFalse((run / "agent.log").exists(), "invalid CPU cgroups must be refused before Agent startup")


def network_device():
    from device_worker import prepare_device
    channel = Channel(sys.stdin.buffer, sys.stdout.buffer)
    channel.send({"kind": "ready"})
    plan = channel.receive()
    Path(plan["device_results"]).mkdir()
    prepare_device(plan)
    if (Path(plan["control_results"]) / "control-secret").exists():
        raise RuntimeError("device can see control-side files")
    with socket.create_connection((topology.CONTROL_IP, plan["port"]), timeout=5) as connection:
        connection.sendall(b"device to control")
        if connection.recv(100) != b"control to device":
            raise RuntimeError("cross-namespace TCP failed")
    path = Path(plan["device_results"]) / "device-secret"
    path.write_text("device evidence")
    channel.send({"kind": "device-info", "network_namespace": os.readlink("/proc/self/ns/net")})
    if channel.receive()["kind"] != "collect":
        raise RuntimeError("missing collect request")
    session = DeviceSession(channel, plan)
    session.record_run(Path(plan["device_results"]))
    session.publish()
    channel.send({"kind": "done"})
    channel.receive()


def network_control():
    with tempfile.TemporaryDirectory(prefix="drex-role-probe-") as directory, ExitStack() as stack:
        root = Path(directory)
        control = root / "control"
        control.mkdir()
        (control / "control-secret").touch()
        server = stack.enter_context(socket.socket())
        server.bind(("0.0.0.0", 0))
        server.listen()
        server.settimeout(5)
        plan = {"device_results": str(root / "device"), "control_results": str(control),
                "transport": "local-veth", "device": "gpu", "port": server.getsockname()[1]}
        process, channel = topology.connect_local_device(stack, plan, [sys.executable, "-B", __file__, "--network-device"])
        with server.accept()[0] as connection:
            if connection.recv(100) != b"device to control":
                raise RuntimeError("invalid TCP probe")
            connection.sendall(b"control to device")
        info = channel.receive()
        if info["network_namespace"] == os.readlink("/proc/self/ns/net"):
            raise RuntimeError("network namespaces are shared")
        topology.command("mount", "-t", "tmpfs", "-o", "mode=0700", "tmpfs", plan["device_results"])
        stack.callback(topology.command, "umount", plan["device_results"])
        if (root / "device/device-secret").exists():
            raise RuntimeError("control can see device-side files")
        receiver = EvidenceReceiver(control)
        stack.callback(receiver.close)
        channel.send({"kind": "collect"})
        while True:
            message = channel.receive()
            if message["kind"] == "done":
                break
            receiver.accept(message)
        channel.send({"kind": "received"})
        if process.wait(timeout=5) != 0 or (control / "device-secret").read_text() != "device evidence":
            raise RuntimeError("evidence collection failed")
        process.stdin.close()
        process.stdout.close()
        print("separate networks, separate evidence, TCP verified")


if __name__ == "__main__":
    if sys.argv[1:] == ["--network-control"]:
        network_control()
    elif sys.argv[1:] == ["--network-device"]:
        network_device()
    else:
        unittest.main()
