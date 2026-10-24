#!/usr/bin/env python3
"""Deterministic experiment tests; no CUDA, namespaces, or device access."""

import copy
import csv
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from contextlib import ExitStack
from types import SimpleNamespace
from unittest import mock

sys.dont_write_bytecode = True
import analyze
import experiment
import delegate
import launch


def windows(iterations, offset=0):
    return [{"window": index + 1, "start_ns": 1_000_000_000 + index * 5_000_000_000 + offset,
             "end_ns": 1_000_000_000 + (index + 1) * 5_000_000_000 + offset,
             "iterations": iterations, "cpu_ns": iterations * 5_000_000} for index in range(15)]


class AnalysisTest(unittest.TestCase):
    def setUp(self):
        self.config = analyze.load_config(Path(__file__).with_name("config.json"))

    def test_ratio_and_inclusive_five_percent_boundaries(self):
        for high, accepted in ((600, True), (570, True), (630, True),
                               (569, False), (631, False)):
            with self.subTest(iterations=high):
                result = analyze.analyze(windows(200), windows(high), self.config)
                self.assertEqual(result["passed"], accepted)
                self.assertAlmostEqual(result["observed_ratio"], high / 200)

    def test_all_complete_shared_windows_and_no_boundary_cherry_picking(self):
        low, high = windows(200), windows(600, offset=100_000_000)
        low[0]["iterations"] = high[-1]["iterations"] = 1000000
        result = analyze.analyze(low, high, self.config)
        self.assertEqual(result["low"]["window_numbers"], list(range(3, 15)))
        self.assertEqual(result["high"]["window_numbers"], list(range(2, 14)))
        self.assertEqual(result["low"]["measured_seconds"], 60)
        self.assertEqual(result["observed_ratio"], 3)

    def test_aggregate_rate_uses_elapsed_time_instead_of_average_window_rates(self):
        low, high = windows(200), windows(600)
        low[5]["end_ns"] -= 1_000_000_000
        result = analyze.analyze(low, high, self.config)
        self.assertAlmostEqual(result["low"]["throughput_iterations_per_second"], 2600 / 64)
        self.assertAlmostEqual(result["observed_ratio"], 120 / (2600 / 64))

    def test_no_overlap_or_too_few_windows_are_errors(self):
        with self.assertRaisesRegex(ValueError, "shared steady"):
            analyze.analyze(windows(200), windows(600, offset=100_000_000_000), self.config)
        with self.assertRaisesRegex(ValueError, "three complete"):
            analyze.analyze(windows(200), windows(600, offset=55_000_000_000), self.config)

    def test_invalid_settings_and_duplicate_fields_are_rejected(self):
        for key, value in (("duration_seconds", 31), ("window_seconds", True),
                           ("low_share", 0), ("high_share", 80), ("operations_per_iteration", -1),
                           ("cpu_period_us", 99), ("relative_tolerance", .06),
                           ("relative_tolerance", float("nan")), ("cpu_layout", "unknown"), ("unknown", 1)):
            with self.subTest(key=key, value=value):
                config = copy.deepcopy(self.config)
                config[key] = value
                with self.assertRaises(ValueError):
                    analyze.validate_config(config)
        with self.assertRaisesRegex(ValueError, "duplicate"):
            json.loads('{"low_share": 25, "low_share": 75}',
                       object_pairs_hook=analyze.unique_object)

    def test_invalid_or_incomplete_csv_cannot_pass(self):
        with tempfile.TemporaryDirectory(prefix="drex-experiment-analysis-") as directory:
            path = Path(directory) / "data.csv"
            for mutation in ("missing", "negative", "nan", "backwards", "extra"):
                values = copy.deepcopy(windows(200))
                if mutation == "missing":
                    values.pop()
                elif mutation == "negative":
                    values[1]["iterations"] = -1
                elif mutation == "nan":
                    values[1]["iterations"] = "nan"
                elif mutation == "backwards":
                    values[1]["start_ns"] = 1
                elif mutation == "extra":
                    values[1]["iterations"] = "1,2"
                with path.open("w", newline="") as stream:
                    stream.write("window,start_ns,end_ns,iterations,cpu_ns\n")
                    for row in values:
                        stream.write(",".join(str(row[key]) for key in
                                              ("window", "start_ns", "end_ns", "iterations", "cpu_ns")) + "\n")
                with self.subTest(mutation=mutation), self.assertRaises(ValueError):
                    analyze.read_windows(path, 15)
            with path.open("w", newline="") as stream:
                writer = csv.DictWriter(stream, fieldnames=windows(200)[0].keys())
                writer.writeheader()
                writer.writerows(windows(200))
            self.assertEqual(analyze.read_windows(path, 15), windows(200))


class CpuSetupTest(unittest.TestCase):
    def test_both_workloads_must_join_their_own_cgroup_on_the_same_cpu(self):
        controls = {"low": {"cpu_ids": [31], "cpuset.cpus": "31", "pid": 100, "cgroup.procs": "100"},
                    "high": {"cpu_ids": [31], "cpuset.cpus": "31", "pid": 101, "cgroup.procs": "101"}}
        experiment.verify_cpu_assignment(controls, 31)
        for field, value in (("cpu_ids", [29]), ("cpuset.cpus", "29"), ("cgroup.procs", ""),
                             ("cgroup.procs", "101 102")):
            bad = copy.deepcopy(controls)
            bad["high"][field] = value
            with self.subTest(field=field, value=value), self.assertRaisesRegex(RuntimeError, "shared CPU"):
                experiment.verify_cpu_assignment(bad, 31)

    def test_launch_joins_cgroup_before_exec_and_never_executes_after_join_failure(self):
        with tempfile.TemporaryDirectory(prefix="drex-cpu-launch-") as directory:
            group = Path(directory)
            with mock.patch.object(os, "execv") as execute:
                execute.side_effect = lambda *_: self.assertEqual((group / "cgroup.procs").read_text(), "0")
                launch.launch(group, ["/fixture/workload", "data.csv"])
                execute.assert_called_once_with("/fixture/workload", ["/fixture/workload", "data.csv"])
                execute.reset_mock()
                with self.assertRaises(OSError):
                    launch.launch(group / "missing", ["/fixture/workload"])
                execute.assert_not_called()
                with self.assertRaises(ValueError):
                    launch.launch(group, ["relative-workload"])

    def test_preparation_only_owns_new_scope_and_drops_privileges_before_exec(self):
        class Executed(Exception):
            pass

        with tempfile.TemporaryDirectory(prefix="drex-cpu-scope-") as directory, ExitStack() as stack:
            scope = Path(directory)
            for name, value in {"cgroup.procs": str(os.getpid()),
                                "cgroup.controllers": "cpu cpuset memory pids",
                                "cpuset.cpus.effective": "0-3", "cpuset.mems.effective": "0",
                                "cgroup.subtree_control": "", "cgroup.threads": ""}.items():
                (scope / name).write_text(value)
            events = []
            stack.enter_context(mock.patch.object(sys, "argv", ["delegate.py", "--uid=1003", "--gid=1003",
                                                              "--", "--duration-seconds=120"]))
            stack.enter_context(mock.patch.object(os, "geteuid", return_value=0))
            stack.enter_context(mock.patch.object(delegate.pwd, "getpwuid",
                                                  return_value=SimpleNamespace(pw_name="fixture", pw_gid=1003)))
            stack.enter_context(mock.patch.object(delegate, "scope_directory", return_value=scope))
            stack.enter_context(mock.patch.object(delegate, "select_cpus", return_value=[2]))
            ownership = stack.enter_context(mock.patch.object(os, "chown"))
            for operation in ("initgroups", "setgid", "setuid"):
                stack.enter_context(mock.patch.object(os, operation,
                                                      side_effect=lambda *args, op=operation: events.append(op)))
            def execute(*args):
                events.append("exec")
                raise Executed()
            executed = stack.enter_context(mock.patch.object(os, "execv", side_effect=execute))
            with self.assertRaises(Executed):
                delegate.main()
            self.assertEqual(events, ["initgroups", "setgid", "setuid", "exec"])
            self.assertTrue(all(call.args[0].is_relative_to(scope) for call in ownership.call_args_list))
            self.assertEqual((scope / "tasks/cpuset.cpus").read_text(), "2")
            self.assertIn("--cgroup-root=" + str(scope / "tasks"), executed.call_args.args[1])
            self.assertTrue(executed.call_args.args[1][2].endswith("/experiments/topology.py"))
            self.assertEqual(executed.call_args.args[1][3], "cpu")
            self.assertEqual(executed.call_args.args[1][-1], "--duration-seconds=120")

    def test_selection_uses_only_one_logical_cpu(self):
        self.assertEqual(experiment.select_cpus([0, 31, 29]), [31])
        self.assertEqual(experiment.select_cpus([0]), [0])
        with self.assertRaises(ValueError):
            experiment.select_cpus([])

    def test_standalone_workload_compiles_and_records_real_cpu_time(self):
        with tempfile.TemporaryDirectory(prefix="drex-cpu-workload-") as directory:
            path = Path(directory)
            binary = path / "workload"
            subprocess.run(["c++", "-std=c++17", "-O3", "-Wall", "-Wextra", "-Werror",
                            str(Path(__file__).with_name("workload.cc")), "-o", str(binary)],
                           check=True, capture_output=True, text=True, timeout=20)
            process = subprocess.Popen([str(binary), str(path / "data.csv"), "2", "1", "1024", "1",
                                        str(path / "start"), str(path / "ready")],
                                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
            try:
                experiment.until("CPU workload ready", (path / "ready").is_file, 5)
                (path / "start").write_text(str(time.monotonic_ns() + 200_000_000))
                _, error = process.communicate(timeout=6)
                self.assertEqual(process.returncode, 0, error)
                measured = analyze.read_windows(path / "data.csv", 2)
                self.assertTrue(all(row["cpu_ns"] > 0 for row in measured))
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=5)
                process.stderr.close()

    def test_cpu_sets_and_scope_boundaries(self):
        self.assertEqual(experiment.parse_cpus("0-2,5,8-9"), [0, 1, 2, 5, 8, 9])
        for value in ("", "3-1", "-1", "1-2-3"):
            with self.subTest(value=value), self.assertRaises(ValueError):
                experiment.parse_cpus(value)
        self.assertEqual(delegate.scope_directory("0::/system.slice/drex-cpu-experiment-test.scope"),
                         Path("/sys/fs/cgroup/system.slice/drex-cpu-experiment-test.scope"))
        for membership in ("0::/", "0::/system.slice/ssh.service",
                           "0::/user.slice/drex-cpu-experiment-a.scope",
                           "0::/system.slice/drex-cpu-experiment-a.service"):
            with self.subTest(membership=membership), self.assertRaises(ValueError):
                delegate.scope_directory(membership)

    def test_actual_cpu_time_is_reported_without_changing_ratio_threshold(self):
        config = analyze.load_config(Path(__file__).with_name("config.json"))
        result = analyze.analyze(windows(200), windows(600), config)
        self.assertAlmostEqual(result["low"]["observed_cpu_utilization_percent"], 20)
        self.assertAlmostEqual(result["high"]["observed_cpu_utilization_percent"], 60)
        self.assertAlmostEqual(result["low"]["iterations_per_cpu_second"], 200)
        self.assertAlmostEqual(result["high"]["iterations_per_cpu_second"], 200)
        self.assertEqual(result["observed_ratio"], 3)

    def test_missing_or_wrong_kernel_quota_evidence_cannot_pass(self):
        config = analyze.load_config(Path(__file__).with_name("config.json"))
        with tempfile.TemporaryDirectory(prefix="drex-cpu-analysis-") as directory:
            path = Path(directory)
            (path / "config.json").write_text(json.dumps(config))
            with self.assertRaises(FileNotFoundError):
                analyze.analyze_directory(path)
            (path / "cpu-controls.json").write_text(json.dumps({
                "low": {"cpu.max": "max 100000", "cpu_ids": [0]},
                "high": {"cpu.max": "75000 100000", "cpu_ids": [1]}}))
            with self.assertRaisesRegex(ValueError, "requested CPU quota"):
                analyze.analyze_directory(path)

    def test_shared_core_kernel_evidence_and_legacy_analysis(self):
        config = analyze.load_config(Path(__file__).with_name("config.json"))
        with tempfile.TemporaryDirectory(prefix="drex-cpu-analysis-") as directory:
            path = Path(directory)
            (path / "workspace").mkdir()
            for name, count in (("low", 200), ("high", 600)):
                with (path / "workspace" / (name + ".csv")).open("w", newline="") as stream:
                    writer = csv.DictWriter(stream, fieldnames=windows(count)[0].keys())
                    writer.writeheader()
                    writer.writerows(windows(count))
            controls = {name: {"cpu.max": f"{share * 1000} 100000", "cpu_ids": [31],
                               "cpuset.cpus": "31", "cpuset.cpus.effective": "31", "cpu.weight": "100",
                               "memory.max": str(config["memory_bytes"]), "pid": pid, "cgroup.procs": str(pid),
                               "cgroup": str(path / name)}
                        for name, share, pid in (("low", 25, 100), ("high", 75, 101))}
            experiment.write_json(path / "config.json", config)
            experiment.write_json(path / "cpu-controls.json", controls)
            processes = {name: {"pid": value["pid"], "exit_code": 0} for name, value in controls.items()}
            experiment.write_json(path / "processes.json", processes)
            result = analyze.analyze_directory(path)
            self.assertTrue(result["passed"])
            self.assertFalse(result["drex_end_to_end"])
            self.assertEqual(result["validation_scope"], "cgroup-v2-backend")
            for field, value in (("cpu_ids", [29]), ("cpu_ids", [True]),
                                 ("cpuset.cpus", "29"), ("cpuset.cpus.effective", "29"),
                                 ("memory.max", "max"), ("cpu.weight", "75"),
                                 ("cgroup.procs", ""), ("pid", 100), ("cgroup", controls["low"]["cgroup"])):
                bad = copy.deepcopy(controls)
                bad["high"][field] = value
                experiment.write_json(path / "cpu-controls.json", bad)
                with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                    analyze.analyze_directory(path)
            experiment.write_json(path / "cpu-controls.json", controls)
            processes["high"]["exit_code"] = 1
            experiment.write_json(path / "processes.json", processes)
            with self.assertRaisesRegex(ValueError, "complete successfully"):
                analyze.analyze_directory(path)
            config.pop("cpu_layout")
            controls["high"]["cpu_ids"] = [29]
            experiment.write_json(path / "config.json", config)
            experiment.write_json(path / "cpu-controls.json", controls)
            legacy = analyze.analyze_directory(path)
            self.assertTrue(legacy["passed"])
            self.assertEqual(legacy["cpu_layout"], "exclusive-cores")

    def test_cgroups_apply_quotas_to_same_cpu_and_cleanup_on_setup_failure(self):
        config = analyze.load_config(Path(__file__).with_name("config.json"))
        for fail in (False, True):
            with self.subTest(fail=fail), tempfile.TemporaryDirectory(prefix="drex-cpu-groups-") as directory:
                root = Path(directory)
                (root / "cpuset.mems.effective").write_text("0")
                original_mkdir, original_rmdir, original_write = Path.mkdir, Path.rmdir, Path.write_text

                def create(group, *args, **kwargs):
                    original_mkdir(group, *args, **kwargs)
                    original_write(group / "cgroup.kill", "")
                    original_write(group / "cgroup.events", "populated 0\n")

                def remove(group):
                    self.assertEqual((group / "cgroup.kill").read_text(), "1")
                    for item in group.iterdir():
                        item.unlink()
                    original_rmdir(group)

                def write(path, value, *args, **kwargs):
                    if fail and path == root / "high/cpu.max":
                        raise PermissionError("quota write denied")
                    return original_write(path, value, *args, **kwargs)

                with mock.patch.object(Path, "mkdir", autospec=True, side_effect=create), \
                        mock.patch.object(Path, "rmdir", autospec=True, side_effect=remove), \
                        mock.patch.object(Path, "write_text", autospec=True, side_effect=write):
                    def prepare():
                        with ExitStack() as stack:
                            groups = experiment.prepare_cgroups(stack, root, 31, config)
                            for name, quota in (("low", "25000 100000"), ("high", "75000 100000")):
                                self.assertEqual((groups[name] / "cpuset.cpus").read_text(), "31")
                                self.assertEqual((groups[name] / "cpu.max").read_text(), quota)
                                self.assertEqual((groups[name] / "cpu.weight").read_text(), "100")
                    if fail:
                        with self.assertRaises(PermissionError):
                            prepare()
                    else:
                        prepare()
                self.assertFalse(any(item.is_dir() for item in root.iterdir()))

    def test_process_cleanup_escalates_only_owned_process_group(self):
        process = mock.Mock(pid=12345)
        process.poll.return_value = None
        process.wait.side_effect = [subprocess.TimeoutExpired("fixture", 5), 0]
        with tempfile.TemporaryDirectory(prefix="drex-cpu-process-") as directory, \
                mock.patch.object(subprocess, "Popen", return_value=process) as spawn, \
                mock.patch.object(os, "killpg") as kill:
            root = Path(directory)
            with ExitStack() as stack:
                experiment.start(stack, ["/fixture/workload"], root / "out.log", root)
            self.assertEqual(kill.call_args_list, [mock.call(12345, signal.SIGTERM), mock.call(12345, signal.SIGKILL)])
            self.assertTrue(spawn.call_args.kwargs["start_new_session"])

    def test_cleanup_does_not_remove_a_still_populated_cgroup(self):
        with tempfile.TemporaryDirectory(prefix="drex-cpu-cleanup-") as directory:
            group = Path(directory)
            (group / "cgroup.kill").write_text("")
            (group / "cgroup.events").write_text("populated 1\n")
            def wait(description, predicate, timeout):
                self.assertEqual((group / "cgroup.kill").read_text(), "1")
                self.assertFalse(predicate())
                raise RuntimeError("CPU cgroup cleanup timed out")
            with mock.patch.object(experiment, "until", side_effect=wait), \
                    mock.patch.object(Path, "rmdir") as remove:
                with self.assertRaisesRegex(RuntimeError, "cleanup timed out"):
                    experiment.remove_cgroup(group)
                remove.assert_not_called()



class ExitStatusTest(unittest.TestCase):
    def test_runner_completion_is_separate_from_acceptance_and_errors_remain_nonzero(self):
        import io
        from contextlib import redirect_stdout, redirect_stderr
        settings = analyze.load_config(Path(__file__).with_name("config.json"))
        for strict in (False, True):
            for case in ("pass", "fail", "error", "interrupt"):
                with self.subTest(strict=strict, case=case), tempfile.TemporaryDirectory(prefix="drex-experiment-exit-") as directory:
                    base = Path(directory)
                    local, root, cgroup = base / "experiment", base / "repository", base / "cgroup"
                    for path in (local, root, cgroup):
                        path.mkdir()
                    with ExitStack() as stack:
                        stack.enter_context(redirect_stdout(io.StringIO()))
                        stack.enter_context(redirect_stderr(io.StringIO()))
                        stack.enter_context(mock.patch.object(experiment, "command", return_value="fixture"))
                        stack.enter_context(mock.patch.object(experiment, "check_cgroup", return_value=[31]))
                        stack.enter_context(mock.patch.object(experiment, "sha256", return_value="fixture"))
                        measured = stack.enter_context(mock.patch.object(experiment, "measure"))
                        if case == "error":
                            measured.side_effect = RuntimeError("fixture execution error")
                        elif case == "interrupt":
                            measured.side_effect = KeyboardInterrupt()
                        else:
                            measured.return_value = {"passed": case == "pass"}
                        code = experiment.run_experiment(settings, local, root, base / "workload", cgroup, strict=strict)
                    expected = 2 if case == "error" else 130 if case == "interrupt" else int(strict and case == "fail")
                    self.assertEqual(code, expected)
                    files = list((local / "results").glob("*/result.json"))
                    self.assertEqual(len(files), 1)
                    saved = json.loads(files[0].read_text())
                    self.assertEqual(saved["status"], {"pass": "passed", "fail": "failed", "error": "error", "interrupt": "interrupted"}[case])
                    self.assertEqual(saved["execution_status"], "completed" if case in ("pass", "fail") else saved["status"])
                    self.assertEqual(saved["passed"], case == "pass")

    def test_analyzer_default_and_strict_exit_codes_do_not_change_measurements(self):
        import io
        from contextlib import redirect_stdout, redirect_stderr
        for strict in (False, True):
            for passed in (False, True):
                arguments = ["analyze.py", "/fixture"] + (["--strict"] if strict else [])
                with mock.patch.object(sys, "argv", arguments), \
                        mock.patch.object(analyze, "analyze_directory", return_value={"passed": passed}), \
                        redirect_stdout(io.StringIO()) as stream:
                    self.assertEqual(analyze.main(), int(strict and not passed))
                    self.assertEqual(json.loads(stream.getvalue())["passed"], passed)
            with mock.patch.object(sys, "argv", ["analyze.py", "/fixture"] + (["--strict"] if strict else [])), \
                    mock.patch.object(analyze, "analyze_directory", side_effect=ValueError("missing evidence")), \
                    redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as error:
                    analyze.main()
                self.assertEqual(error.exception.code, 2)


if __name__ == "__main__":
    unittest.main()
