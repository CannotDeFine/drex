#!/usr/bin/env python3
"""Deterministic experiment tests; no CUDA, namespaces, or device access."""

import copy
from contextlib import ExitStack
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.dont_write_bytecode = True
import analyze
import experiment


def windows(iterations, offset=0):
    return [{"window": index + 1, "start_ns": 1_000_000_000 + index * 5_000_000_000 + offset,
             "end_ns": 1_000_000_000 + (index + 1) * 5_000_000_000 + offset,
             "iterations": iterations} for index in range(15)]


class AnalysisTest(unittest.TestCase):
    def setUp(self):
        self.config = analyze.load_config(Path(__file__).with_name("config.json"))

    def test_pipeline_bookkeeping_counts_only_observed_completions(self):
        with tempfile.TemporaryDirectory(prefix="drex-weighted-pipeline-") as directory:
            binary = Path(directory) / "pipeline-test"
            subprocess.run(["c++", "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                            str(Path(__file__).with_name("test_pipeline.cc")), "-o", str(binary)],
                           check=True, capture_output=True, text=True, timeout=20)
            subprocess.run([str(binary)], check=True, capture_output=True, text=True, timeout=5)

    def test_pipeline_settings_and_legacy_analysis_remain_distinguishable(self):
        self.assertEqual(self.config["workload_mode"], "event-pipeline-v2")
        for depth in (0, 1, 65, True):
            with self.subTest(depth=depth), self.assertRaises(ValueError):
                analyze.validate_config(dict(self.config, in_flight_iterations=depth))
        for field in ("workload_mode", "in_flight_iterations"):
            incomplete = dict(self.config)
            incomplete.pop(field)
            with self.subTest(missing=field), self.assertRaises(ValueError):
                analyze.validate_config(incomplete)
        with self.assertRaises(ValueError):
            analyze.validate_config(dict(self.config, workload_mode="unknown"))
        legacy = dict(self.config)
        legacy.pop("workload_mode")
        legacy.pop("in_flight_iterations")
        current = analyze.analyze(windows(200), windows(600), self.config)
        previous = analyze.analyze(windows(200), windows(600), legacy)
        self.assertEqual(current["workload_mode"], "event-pipeline-v2")
        self.assertEqual(previous["workload_mode"], "synchronized-v1")
        self.assertTrue(previous["passed"])
        current.pop("workload_mode")
        previous.pop("workload_mode")
        self.assertEqual(current, previous)

    def test_ratio_and_inclusive_five_percent_boundaries(self):
        for high, accepted in ((600, True), (570, True), (630, True),
                               (569, False), (631, False)):
            with self.subTest(iterations=high):
                result = analyze.analyze(windows(200), windows(high), self.config)
                self.assertEqual(result["passed"], accepted)
                self.assertAlmostEqual(result["observed_ratio"], high / 200)

    def test_offline_analysis_requires_successful_allocations_and_requested_shares(self):
        records = {}
        for name, share in (("low", 25), ("high", 75)):
            records[name] = {"spec": {"task_id": name, "resources": {"compute_resources": [
                {"kind": "COMPUTE_KIND_GPU", "count": 1, "utilization_percent": share}]}},
                "state": "TASK_STATE_SUCCEEDED", "placement": {"allocation_id": "allocation-" + name,
                    "node_id": "node", "compute_resources": [{"kind": "COMPUTE_KIND_GPU",
                        "resource_id": "gpu", "utilization_percent": share}]}}
        with tempfile.TemporaryDirectory(prefix="drex-gpu-evidence-") as directory:
            run = Path(directory)
            (run / "workspace").mkdir()
            experiment.write_json(run / "config.json", self.config)
            for name, iterations in (("low", 200), ("high", 600)):
                with (run / "workspace" / (name + ".csv")).open("w", newline="") as stream:
                    writer = csv.DictWriter(stream, fieldnames=windows(200)[0].keys())
                    writer.writeheader()
                    writer.writerows(windows(iterations))
            def save(values):
                for name in ("low", "high"):
                    experiment.write_json(run / (name + "-latest.json"), values[name])
            save(records)
            result = analyze.analyze_directory(run)
            self.assertTrue(result["passed"])
            self.assertTrue(result["drex_end_to_end"])
            mutations = (
                lambda r: r["high"].update(state="TASK_STATE_FAILED"),
                lambda r: r["high"]["spec"].update(task_id="replacement"),
                lambda r: r["high"]["placement"].update(allocation_id="allocation-low"),
                lambda r: r["high"]["placement"].update(node_id="other-node"),
                lambda r: r["high"]["placement"]["compute_resources"][0].update(resource_id="other-gpu"),
                lambda r: r["high"]["placement"]["compute_resources"][0].update(utilization_percent=25),
                lambda r: r["high"]["spec"]["resources"]["compute_resources"][0].update(utilization_percent=25),
                lambda r: r["high"]["spec"]["resources"]["compute_resources"][0].update(count=2),
            )
            for index, mutate in enumerate(mutations):
                values = copy.deepcopy(records)
                mutate(values)
                save(values)
                with self.subTest(case=index), self.assertRaises(ValueError):
                    analyze.analyze_directory(run)
            (run / "high-latest.json").unlink()
            with self.assertRaises(OSError):
                analyze.analyze_directory(run)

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
                           ("low_share", 0), ("high_share", 80), ("vector_size", -1),
                           ("timeslice_us", 99), ("relative_tolerance", .06),
                           ("relative_tolerance", float("nan")), ("unknown", 1)):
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
                    stream.write("window,start_ns,end_ns,iterations\n")
                    for row in values:
                        stream.write(",".join(str(row[key]) for key in
                                              ("window", "start_ns", "end_ns", "iterations")) + "\n")
                with self.subTest(mutation=mutation), self.assertRaises(ValueError):
                    analyze.read_windows(path, 15)
            with path.open("w", newline="") as stream:
                writer = csv.DictWriter(stream, fieldnames=windows(200)[0].keys())
                writer.writeheader()
                writer.writerows(windows(200))
            self.assertEqual(analyze.read_windows(path, 15), windows(200))


class LifecycleTest(unittest.TestCase):
    def test_check_validates_pipeline_override_without_starting_runtime(self):
        import io
        from contextlib import redirect_stdout
        with mock.patch.object(sys, "argv", ["experiment.py", "--check", "--in-flight-iterations=16"]), \
                mock.patch.object(experiment, "check_files"), \
                mock.patch.object(experiment, "validate_config", wraps=analyze.validate_config) as validate, \
                mock.patch.object(experiment, "prepare_namespace") as namespace, \
                mock.patch.object(experiment, "run_experiment") as launch, redirect_stdout(io.StringIO()):
            self.assertEqual(experiment.main(), 0)
            self.assertEqual(validate.call_args.args[0]["in_flight_iterations"], 16)
            namespace.assert_not_called()
            launch.assert_not_called()

    def test_legacy_run_config_is_not_silently_upgraded(self):
        import io
        from contextlib import redirect_stderr
        legacy = analyze.load_config(Path(__file__).with_name("config.json"))
        legacy.pop("workload_mode")
        legacy.pop("in_flight_iterations")
        with tempfile.TemporaryDirectory(prefix="drex-legacy-config-") as directory:
            path = Path(directory) / "config.json"
            path.write_text(json.dumps(legacy))
            original = path.read_bytes()
            with mock.patch.object(sys, "argv", ["experiment.py", "--check", "--config", str(path)]), \
                    mock.patch.object(experiment, "check_files") as preflight, redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as error:
                    experiment.main()
                self.assertEqual(error.exception.code, 2)
                preflight.assert_not_called()
            self.assertEqual(path.read_bytes(), original)

    def test_same_gpu_is_serialized_and_busy_gpu_is_rejected(self):
        with tempfile.TemporaryDirectory(prefix="drex-experiment-lock-") as directory:
            root = Path(directory)
            with mock.patch.object(experiment, "command", return_value=""), ExitStack() as first:
                experiment.lock_gpu(first, root, {"uuid": "test-gpu"})
                with ExitStack() as second, self.assertRaisesRegex(ValueError, "already owns"):
                    experiment.lock_gpu(second, root, {"uuid": "test-gpu"})
            with mock.patch.object(experiment, "command", return_value="1234 existing-workload"):
                with ExitStack() as stack, self.assertRaisesRegex(ValueError, "already exist"):
                    experiment.lock_gpu(stack, root, {"uuid": "test-gpu"})

    def test_separate_run_paths_and_gpu_only_node_configuration(self):
        config = analyze.load_config(Path(__file__).with_name("config.json"))
        with tempfile.TemporaryDirectory(prefix="drex-experiment-config-") as directory:
            base = Path(directory)
            first = experiment.node_config(base / "first", base / "drex", base / "own-build/workload", config)
            second = experiment.node_config(base / "second", base / "drex", base / "own-build/workload", config)
            self.assertNotEqual(first["agent"]["state_directory"], second["agent"]["state_directory"])
            self.assertNotEqual(first["agent"]["workspace_root"], second["agent"]["workspace_root"])
            self.assertNotIn("cgroup_root", first["agent"])
            self.assertEqual(first["agent"]["executable_root"], str(base / "own-build"))

    def test_only_owned_processes_stop_in_reverse_startup_order_on_failure(self):
        with tempfile.TemporaryDirectory(prefix="drex-experiment-lifecycle-") as directory:
            base = Path(directory)
            events = base / "events"
            unowned = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"])
            self.addCleanup(experiment.stop, unowned)
            with self.assertRaisesRegex(RuntimeError, "fixture failure"):
                with ExitStack() as stack:
                    processes = []
                    for name in ("controller", "node"):
                        ready = base / (name + ".ready")
                        code = ("import signal,time,sys; from pathlib import Path; "
                                f"signal.signal(signal.SIGTERM, lambda *_: "
                                f"(Path({str(events)!r}).open('a').write({name!r}+'\\n'),sys.exit(0))); "
                                f"Path({str(ready)!r}).touch(); time.sleep(60)")
                        processes.append(experiment.start(stack, [sys.executable, "-c", code],
                                                          base / (name + ".log")))
                        experiment.until("fake process ready", ready.is_file, 5)
                    raise RuntimeError("fixture failure")
            self.assertEqual(events.read_text().splitlines(), ["node", "controller"])
            self.assertTrue(all(process.poll() is not None for process in processes))
            self.assertIsNone(unowned.poll())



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
                        stack.enter_context(mock.patch.object(experiment, "gpu_inventory", return_value={}))
                        stack.enter_context(mock.patch.object(experiment, "lock_gpu"))
                        stack.enter_context(mock.patch.object(experiment, "snapshot", return_value={}))
                        measured = stack.enter_context(mock.patch.object(experiment, "measure"))
                        if case == "error":
                            measured.side_effect = RuntimeError("fixture execution error")
                        elif case == "interrupt":
                            measured.side_effect = KeyboardInterrupt()
                        else:
                            measured.return_value = {"passed": case == "pass"}
                        code = experiment.run_experiment(settings, local, root, base / "build", base / "workload", strict=strict)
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
