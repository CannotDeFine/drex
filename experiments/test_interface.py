#!/usr/bin/env python3
"""Check the common command and presentation contract without running hardware."""

from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import tempfile
import unittest

import cli
import experiment_output as output


class CommandTest(unittest.TestCase):
    def test_gpu_name_matches_cpu_and_historical_records_stay_readable(self):
        self.assertEqual(cli.EXPERIMENTS["gpu"], "01-gpu-utilization")
        self.assertEqual(cli.EXPERIMENTS["cpu"], "02-cpu-utilization")
        with tempfile.TemporaryDirectory(prefix="drex-experiment-rename-") as directory:
            run = Path(directory)
            (run / "config.json").write_text(json.dumps({"duration_seconds": 75, "window_seconds": 5,
                "low_share": 25, "high_share": 75, "relative_tolerance": .05, "timeslice_us": 20000}))
            (run / "result.json").write_text(json.dumps({"experiment": "01-gpu-weighted-share",
                "status": "failed", "passed": False}))
            original = (run / "result.json").read_bytes()
            with redirect_stdout(io.StringIO()):
                self.assertEqual(cli.show("gpu", run), 0)
                self.assertEqual(cli.show("gpu", run, strict=True), 1)
            self.assertEqual((run / "result.json").read_bytes(), original)
            for other in ("cpu", "gpu-switch"):
                with self.assertRaisesRegex(ValueError, "different experiment"):
                    cli.show(other, run)

    def test_build_check_and_analysis_dispatch_to_only_the_selected_experiment(self):
        root = Path("/fixture/experiments")
        for device in ("cpu", "gpu", "gpu-switch"):
            directory = root / cli.EXPERIMENTS[device]
            self.assertEqual(cli.command_for(device, "build", ["-DFIXTURE=a b;literal"], root, 1003, 1003),
                             ["bash", str(directory / "build.sh"), "-DFIXTURE=a b;literal"])
            self.assertEqual(cli.command_for(device, "check", [], root, 1003, 1003),
                             ["bash", str(directory / "run.sh"), "--check"])
            command = cli.command_for(device, "analyze", ["/runs/a b"], root, 1003, 1003)
            self.assertEqual(command[-2:], [str(directory / "analyze.py"), "/runs/a b"])
            strict = cli.command_for(device, "analyze", ["/runs/a b", "--strict"], root, 1003, 1003)
            self.assertEqual(strict[-2:], ["/runs/a b", "--strict"])
            for values in ([], ["a", "b"]):
                with self.assertRaises(ValueError):
                    cli.command_for(device, "analyze", values, root, 1003, 1003)

    def test_cpu_run_prepares_only_a_temporary_scope_and_preserves_literal_arguments(self):
        arguments = ["--duration-seconds=120", "--config=/a b;literal/config.json"]
        command = cli.command_for("cpu", "run", arguments, Path("/fixture"), 1003, 1004)
        self.assertEqual(command[:5], ["sudo", "--", "systemd-run", "--scope", "--quiet"])
        self.assertTrue(command[5].startswith("--unit=drex-cpu-experiment-"))
        self.assertIn("--property=Delegate=cpu cpuset memory pids", command)
        self.assertIn("--uid=1003", command)
        self.assertIn("--gid=1004", command)
        self.assertEqual(command[-3:], ["--", *arguments])
        with self.assertRaisesRegex(ValueError, "ordinary checkout owner"):
            cli.command_for("cpu", "run", [], Path("/fixture"), 0, 0)

    def test_gpu_and_nonlaunching_cpu_commands_never_request_sudo(self):
        for device, arguments in (("gpu", []), ("gpu-switch", []), ("cpu", ["--help"]), ("cpu", ["--check"]),
                                  ("cpu", ["--cgroup-root=/scope/tasks"]),
                                  ("cpu", ["--cgroup-root", "/scope/tasks"])):
            with self.subTest(device=device, arguments=arguments):
                command = cli.command_for(device, "run", arguments, Path("/fixture"), 1003, 1003)
                self.assertEqual(command[0], "bash")
                self.assertEqual(command[2:], arguments)

    def test_show_is_read_only_and_preserves_device_scope_and_failed_exit_status(self):
        with tempfile.TemporaryDirectory(prefix="drex-experiment-interface-") as directory:
            run = Path(directory)
            config = {"duration_seconds": 75, "window_seconds": 5, "low_share": 25,
                      "high_share": 75, "relative_tolerance": .05, "timeslice_us": 20000}
            (run / "config.json").write_text(json.dumps(config))
            (run / "cpu-controls.json").write_text(json.dumps({"low": {"cpu_ids": [31]}, "high": {"cpu_ids": [31]}}))
            for device in ("cpu", "gpu", "gpu-switch"):
                for status in ("passed", "failed", "error", "interrupted"):
                    result = {"experiment": cli.EXPERIMENTS[device], "status": status,
                              "validation_scope": "cgroup-v2-backend" if device == "cpu" else "drex-end-to-end"}
                    (run / "result.json").write_text(json.dumps(result))
                    original = (run / "result.json").read_bytes()
                    with redirect_stdout(io.StringIO()) as stream:
                        code = cli.show(device, run)
                    self.assertEqual(code, 0 if status in ("passed", "failed") else 2)
                    with redirect_stdout(io.StringIO()):
                        strict_code = cli.show(device, run, strict=True)
                    self.assertEqual(strict_code, 0 if status == "passed" else 1 if status == "failed" else 2)
                    self.assertEqual((run / "result.json").read_bytes(), original)
                    self.assertIn(result["validation_scope"], stream.getvalue())
                    if device == "cpu":
                        self.assertIn("not DReX end-to-end", stream.getvalue())
                    other = "gpu" if device == "cpu" else "cpu"
                    with self.assertRaisesRegex(ValueError, "different experiment"):
                        cli.show(other, run)


class PresentationTest(unittest.TestCase):
    def test_workload_version_is_visible_only_when_recorded(self):
        config = {"duration_seconds": 180, "window_seconds": 5, "low_share": 25,
                  "high_share": 75, "relative_tolerance": .05}
        for pipeline in (False, True):
            settings = dict(config)
            if pipeline:
                settings.update(workload_mode="event-pipeline-v2", in_flight_iterations=8)
            with redirect_stdout(io.StringIO()) as stream:
                output.header("GPU", "drex-end-to-end", "fixture control", settings, Path("/fixture/run"))
            self.assertEqual("event-pipeline-v2" in stream.getvalue(), pipeline)
            if pipeline:
                self.assertIn("in-flight iterations: 8", stream.getvalue())

    def test_runtime_switch_phase_table_keeps_original_task_names_and_reversed_shares(self):
        config = {"duration_seconds": 180, "window_seconds": 5, "low_share": 25,
                  "high_share": 75, "relative_tolerance": .05}
        phases = []
        for name, shares, low, high in (("before", [25, 75], 100, 300), ("after", [75, 25], 300, 100)):
            phases.append({"name": name, "shares": shares,
                           "low": {"throughput_iterations_per_second": low},
                           "high": {"throughput_iterations_per_second": high}, "observed_ratio": high / low,
                           "expected_ratio": shares[1] / shares[0], "relative_error_percent": 0, "passed": True})
        result = {"status": "passed", "phases": phases, "direction_passed": True,
                  "change_factors": {"low": 3, "high": 1 / 3}}
        with redirect_stdout(io.StringIO()) as stream:
            output.outcome(result, config, "GPU shared", Path("/fixture/run"))
        text = stream.getvalue()
        for label in ("before", "after", "HIGH/LOW", "TARGET", "ERROR", "2/2 passed", "Throughput direction"):
            self.assertIn(label, text)
        workload_rows = [line for line in text.splitlines() if line.startswith("| low ") or line.startswith("| high ")]
        self.assertIn("75/100", workload_rows[0])
        self.assertIn("25/100", workload_rows[1])

    def test_tables_expand_without_truncating_and_align_display_cells(self):
        label = "GPU " + "long-device-name-" * 15
        rendered = output.table(["WORKLOAD", "DEVICE", "RATE"],
                                [["low", label, "123456789012345.67"], ["high", "设备 e\u0301", "1.00"]], right=(2,))
        lines = rendered.splitlines()
        self.assertEqual(len({output.width(line) for line in lines}), 1)
        self.assertIn(label, rendered)
        positions = []
        for line in lines:
            if line.startswith("|"):
                positions.append([output.width(line[:index]) for index, char in enumerate(line) if char == "|"])
        self.assertTrue(all(value == positions[0] for value in positions))

    def test_control_characters_cannot_break_table_rows(self):
        rendered = output.table(["VALUE"], [["a\nb\r\t\x1b[31m"]])
        self.assertEqual(len(rendered.splitlines()), 5)
        self.assertNotIn("\x1b", rendered)
        self.assertEqual(len({output.width(line) for line in rendered.splitlines()}), 1)
        for headers, rows in (([], []), (["one"], [[1, 2]])):
            with self.assertRaises(ValueError):
                output.table(headers, rows)

    def test_cpu_and_gpu_share_transcript_structure_and_honest_share_labels(self):
        config = {"duration_seconds": 75, "window_seconds": 5, "low_share": 25,
                  "high_share": 75, "relative_tolerance": .05}
        for device in ("CPU", "GPU"):
            result = {"status": "passed", "expected_ratio": 3, "observed_ratio": 2.99,
                      "relative_error_percent": .33,
                      "low": {"throughput_iterations_per_second": 100},
                      "high": {"throughput_iterations_per_second": 299}}
            with redirect_stdout(io.StringIO()) as stream:
                output.header(device, "fixture scope", "fixture control", config, Path("/fixture/run"))
                output.workloads(config, device + " shared")
                output.window(1, 15, 100, 299)
                output.outcome(result, config, device + " shared", Path("/fixture/run"))
            text = stream.getvalue()
            for label in ("WORKLOAD", "STATE", "DEVICE", "SHARE", "THROUGHPUT (iter/s)",
                          "window 01/15", "25/100", "75/100", "METRIC", "VALUE", "PASS", "Record:"):
                self.assertIn(label, text)
            self.assertNotIn("25%", text)
            self.assertIn("COMPLETED", text)
            self.assertIn("Acceptance", text)


if __name__ == "__main__":
    unittest.main()
