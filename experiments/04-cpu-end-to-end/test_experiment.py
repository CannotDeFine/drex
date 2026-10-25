#!/usr/bin/env python3
"""Validate CPU acceptance evidence without claiming physical quota execution."""

from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import tempfile
import unittest
from unittest import mock

from analyze import analyze_directory, validate_config
import experiment


CONFIG = {"duration_seconds": 30, "window_seconds": 5, "low_share": 25, "high_share": 75,
          "memory_bytes": 67108864, "relative_tolerance": .05}


def write(path, value):
    path.write_text(json.dumps(value))


def fixture(directory):
    """Synthetic records cover evidence validation only, never hardware acceptance."""
    write(directory / "config.json", CONFIG)
    write(directory / "node.json", {"cgroup_root": "/sys/fs/cgroup/acceptance/tasks",
                                    "workspace_root": "/device/workspace", "executable_root": "/device/bin"})
    write(directory / "node-ready.json", {"node": {"node_id": "cpu-end-to-end-04", "cpu_core_ids": [2, 4],
                                                  "memory_bytes": str(2 * CONFIG["memory_bytes"])}})
    write(directory / "cleanup.json", {name: {"groups": [], "processes": []}
                                      for name in ("after_completion", "after_cancel", "after_recovery")})
    (directory / "workspace").mkdir()
    controls = {}
    for name, share, cores, state in (("low", 25, [2], "TASK_STATE_SUCCEEDED"),
                                     ("high", 75, [4], "TASK_STATE_SUCCEEDED"),
                                     ("cancel", 100, [2, 4], "TASK_STATE_CANCELED"),
                                     ("recovery", 100, [2, 4], "TASK_STATE_SUCCEEDED")):
        resources = {"cpu_core_count": len(cores), "memory_bytes": str(CONFIG["memory_bytes"] * len(cores)),
                     "cpu_utilization_percent": share}
        grant = {"allocation_id": "allocation-" + name, "task_id": name, "node_id": "cpu-end-to-end-04",
                 "cpu_core_ids": cores, "memory_bytes": resources["memory_bytes"], "cpu_utilization_percent": share}
        duration, window, start = (30, 5, "start.ns") if name in ("low", "high") else (1, 1, name + "-start.ns")
        spec = {"task_id": name, "resources": resources,
                "process": {"argv": ["/device/bin/cpu-end-to-end-workload", name, str(duration), str(window), start],
                            "working_directory": "/device/workspace"}}
        write(directory / (name + "-submitted.json"), {"spec": spec, "state": "TASK_STATE_ALLOCATED", "allocation": grant})
        write(directory / (name + "-running.json"), {"spec": spec, "state": "TASK_STATE_RUNNING", "allocation": grant})
        write(directory / (name + "-final.json"), {"spec": spec, "state": state, "placement": grant})
        pid = ("low", "high", "cancel", "recovery").index(name) + 100
        group = "/sys/fs/cgroup/acceptance/tasks/drex-task-" + grant["allocation_id"].encode().hex()
        cpus = ",".join(map(str, cores))
        control = {"cpu.max": f"{share * 1000 * len(cores)} 100000", "cpuset.cpus": cpus,
                   "cpuset.cpus.effective": cpus, "memory.max": resources["memory_bytes"],
                   "pids.max": "256", "pid": pid, "cgroup.procs": str(pid), "cgroup": group,
                   "proc_cgroup": "0::" + group.removeprefix("/sys/fs/cgroup") + "\n"}
        (directory / "workspace" / (name + ".ready")).write_text(str(pid))
        if name in ("low", "high"):
            controls[name] = control
        else:
            write(directory / (name + "-control.json"), control)
    write(directory / "cpu-controls.json", controls)
    for name, share in (("low", 25), ("high", 75)):
        rows = ["window,start_ns,end_ns,iterations,cpu_ns"]
        for index in range(1, 7):
            begin = 1_000_000_000 + (index - 1) * 5_000_000_000
            rows.append(f"{index},{begin},{begin + 5_000_000_000},{share * 10},{share * 50_000_000}")
        (directory / "workspace" / (name + ".csv")).write_text("\n".join(rows) + "\n")


class EvidenceTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.run = Path(self.temporary.name)
        fixture(self.run)

    def mutate(self, filename, change):
        path = self.run / filename
        value = json.loads(path.read_text())
        change(value)
        write(path, value)

    def test_complete_public_lifecycle_and_kernel_evidence_pass(self):
        result = analyze_directory(self.run)
        self.assertTrue(result["passed"])
        self.assertTrue(all(result["checks"].values()))
        self.assertEqual(result["low"]["window_numbers"], [2, 3, 4, 5])
        self.assertEqual(result["acceptance_metric"], "process-cpu-time")

    def test_cpu_time_not_throughput_is_acceptance_metric(self):
        path = self.run / "workspace/low.csv"
        path.write_text(path.read_text().replace(",250,", ",125,"))
        self.assertTrue(analyze_directory(self.run)["passed"], "core throughput differences are diagnostic")
        path.write_text(path.read_text().replace(",1250000000", ",1000000000"))
        result = analyze_directory(self.run)
        self.assertFalse(result["passed"])
        self.assertFalse(result["checks"]["cpu_time"])
        self.assertAlmostEqual(result["low"]["relative_error_percent"], 20)

    def test_five_percent_boundary_is_inclusive(self):
        path = self.run / "workspace/low.csv"
        path.write_text(path.read_text().replace(",1250000000", ",1312500000"))
        self.assertTrue(analyze_directory(self.run)["passed"])

    def test_different_quota_or_membership_cannot_pass(self):
        original = (self.run / "cpu-controls.json").read_text()
        for field, value in (("cpu.max", "max 100000"), ("cpu.max", "25000 1000000"),
                             ("cpuset.cpus.effective", "3"), ("memory.max", "max"),
                             ("cgroup.procs", "99"), ("proc_cgroup", "0::/outside")):
            with self.subTest(field=field, value=value):
                self.mutate("cpu-controls.json", lambda item: item["low"].update({field: value}))
                with self.assertRaises(ValueError):
                    analyze_directory(self.run)
                (self.run / "cpu-controls.json").write_text(original)

    def test_request_grant_terminal_identity_and_release_are_checked(self):
        cases = [("low-running.json", lambda item: item["spec"]["resources"].update(cpu_utilization_percent=100)),
                 ("low-final.json", lambda item: item["placement"].update(cpu_core_ids=[4])),
                 ("cancel-final.json", lambda item: item.update(state="TASK_STATE_SUCCEEDED")),
                 ("high-final.json", lambda item: item.update(allocation={"allocation_id": "still-reserved"})),
                 ("recovery-running.json", lambda item: item["allocation"].update(cpu_core_ids=[2, 2])),
                 ("cleanup.json", lambda item: item["after_cancel"].update(processes=[123])),
                 ("low-submitted.json", lambda item: item["spec"]["process"].update(argv=["/device/bin/wrong"])),
                 ("low-running.json", lambda item: item["allocation"].update(task_id="other-task")),
                 ("cancel-control.json", lambda item: item.update(**{"cpu.max": "max 100000"})),
                 ("recovery-control.json", lambda item: item.update(cgroup="/sys/fs/cgroup/unrelated"))]
        for filename, change in cases:
            with self.subTest(filename=filename):
                original = (self.run / filename).read_text()
                self.mutate(filename, change)
                with self.assertRaises(ValueError):
                    analyze_directory(self.run)
                (self.run / filename).write_text(original)

    def test_incomplete_or_invalid_windows_are_errors(self):
        path = self.run / "workspace/high.csv"
        original = path.read_text()
        for value in ("\n".join(original.splitlines()[:-1]) + "\n",
                      original.replace(",3750000000", ",6000000000")):
            with self.subTest(value=value):
                path.write_text(value)
                with self.assertRaises(ValueError):
                    analyze_directory(self.run)

    def test_configuration_cannot_weaken_acceptance_or_make_unbounded_runs(self):
        for field, value in (("duration_seconds", 10), ("duration_seconds", 3600),
                             ("relative_tolerance", .1), ("relative_tolerance", float("nan")),
                             ("low_share", True), ("memory_bytes", 1)):
            with self.subTest(field=field), self.assertRaises(ValueError):
                validate_config(dict(CONFIG, **{field: value}))

    def test_sampling_gaps_and_wrong_allocation_group_cannot_pass(self):
        path = self.run / "workspace/low.csv"
        rows = path.read_text().splitlines()
        for index in range(3, len(rows)):
            values = rows[index].split(",")
            values[1] = str(int(values[1]) + 1_000_000_000)
            values[2] = str(int(values[2]) + 1_000_000_000)
            rows[index] = ",".join(values)
        original = path.read_text()
        path.write_text("\n".join(rows) + "\n")
        with self.assertRaisesRegex(ValueError, "invalid CPU measurement window"):
            analyze_directory(self.run)
        path.write_text(original)
        self.mutate("cpu-controls.json", lambda item: item["low"].update(
            cgroup="/sys/fs/cgroup/acceptance/tasks/drex-task-unrelated",
            proc_cgroup="0::/acceptance/tasks/drex-task-unrelated"))
        with self.assertRaisesRegex(ValueError, "Controller grant"):
            analyze_directory(self.run)

    def test_readback_cleanup_never_deletes_or_kills_user_resources(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.assertEqual(experiment.wait_clean(root, []), {"groups": [], "processes": []})
            self.assertTrue(root.exists())

    def test_common_display_uses_cpu_time_checks_and_keeps_columns_aligned(self):
        import experiment_output as output
        result = analyze_directory(self.run)
        result["status"] = "passed"
        with redirect_stdout(io.StringIO()) as stream:
            output.outcome(result, CONFIG, {"low": "CPU 2", "high": "CPU 4"}, self.run)
        text = stream.getvalue()
        self.assertIn("CPU time (low)", text)
        self.assertIn("Capacity reuse", text)
        self.assertNotIn("Measured high/low", text)
        for block in text.split("\n\n"):
            lines = [line for line in block.splitlines() if line.startswith(("|", "+"))]
            if lines:
                self.assertEqual(len({output.width(line) for line in lines}), 1)
                separators = [[output.width(line[:index]) for index, char in enumerate(line) if char == "|"]
                              for line in lines if line.startswith("|")]
                self.assertTrue(all(row == separators[0] for row in separators))

    def test_device_dispatches_cpu_e2e_without_a_gpu_or_backend_shortcut(self):
        import device_worker
        module = mock.Mock()
        module.validate_config.return_value = CONFIG
        module.run_experiment.return_value = 0
        plan = {"device": "cpu-e2e", "device_root": str(Path(__file__).resolve().parents[2]),
                "device_build": "/device/build", "device_results": str(self.run / "device"),
                "config": CONFIG, "source_sha256": {}, "strict": True, "cgroup_root": "/device/tasks"}
        with mock.patch.dict("sys.modules", {"experiment": module}), \
                mock.patch.object(device_worker, "source_hashes", return_value={}), \
                mock.patch.object(device_worker, "prepare_device"), \
                mock.patch.object(device_worker, "DeviceSession") as session:
            code, _ = device_worker.run_device(mock.Mock(), plan)
        self.assertEqual(code, 0)
        module.check_files.assert_called_once()
        args, kwargs = module.run_experiment.call_args
        self.assertEqual(args[-2].name, "cpu-end-to-end-workload")
        self.assertTrue(args[-1])
        self.assertIs(kwargs["session"], session.return_value)


if __name__ == "__main__":
    unittest.main()
