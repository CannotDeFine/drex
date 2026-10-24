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


def config():
    return analyze.load_config(Path(__file__).with_name("config.json"))


def record(name, share, applied=False):
    value = {"spec": {"task_id": name}, "state": "TASK_STATE_RUNNING",
             "allocation": {"allocation_id": "allocation-" + name, "node_id": "fixture-node",
                            "compute_resources": [{"resource_id": "gpu:fixture", "kind": "COMPUTE_KIND_GPU",
                                                   "utilization_percent": share}]}}
    if applied:
        value["compute_share_update"] = {
            "revision": "1", "allocation_id": "allocation-" + name, "resource_id": "gpu:fixture",
            "previous_utilization_percent": 100 - share, "target_utilization_percent": share,
            "state": "TASK_COMPUTE_SHARE_UPDATE_STATE_APPLIED"}
    return value


def transition():
    processes = {"low": {"pid": 101, "start_ticks": 1001}, "high": {"pid": 102, "start_ticks": 1002}}
    queues = {"xqueues": [{"pid": 101, "device": 7, "handle": 100}, {"pid": 102, "device": 7, "handle": 200}]}
    return {"measurement_start_ns": 1_000_000_000, "switch_started_ns": 91_000_000_000,
            "switch_completed_ns": 93_000_000_000,
            "initial_records": {"low": record("low", 25), "high": record("high", 75)},
            "final_records": {"low": record("low", 75, True), "high": record("high", 25, True)},
            "processes_before": processes, "processes_after": copy.deepcopy(processes),
            "queues_before": queues, "queues_after": copy.deepcopy(queues),
            "updates": [{"task": "high", "previous": 75, "target": 25, "revision": 1,
                         "requested_ns": 91_000_000_000, "applied_observed_ns": 91_500_000_000,
                         "applied_record": record("high", 25, True)},
                        {"task": "low", "previous": 25, "target": 75, "revision": 1,
                         "requested_ns": 91_600_000_000, "applied_observed_ns": 92_000_000_000,
                         "applied_record": record("low", 75, True)}]}


def windows(before, after):
    return [{"window": index + 1, "start_ns": 1_000_000_000 + index * 5_000_000_000,
             "end_ns": 1_000_000_000 + (index + 1) * 5_000_000_000,
             "iterations": before if index < 18 else after} for index in range(36)]


class AnalysisTest(unittest.TestCase):
    def test_pipeline_bookkeeping_compiles_and_counts_only_observed_completions(self):
        with tempfile.TemporaryDirectory(prefix="drex-completion-pipeline-") as directory:
            binary = Path(directory) / "pipeline-test"
            subprocess.run(["c++", "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                            str(Path(__file__).with_name("test_pipeline.cc")), "-o", str(binary)],
                           check=True, capture_output=True, text=True, timeout=20)
            subprocess.run([str(binary)], check=True, capture_output=True, text=True, timeout=5)

    def test_pipeline_configuration_and_legacy_record_compatibility(self):
        values = config()
        self.assertEqual(values["workload_mode"], "event-pipeline-v2")
        for depth in (0, 1, 65, True):
            with self.subTest(depth=depth), self.assertRaises(ValueError):
                analyze.validate_config(dict(values, in_flight_iterations=depth))
        for field in ("workload_mode", "in_flight_iterations"):
            incomplete = dict(values)
            incomplete.pop(field)
            with self.subTest(missing=field), self.assertRaises(ValueError):
                analyze.validate_config(incomplete)
        with self.assertRaises(ValueError):
            analyze.validate_config(dict(values, workload_mode="unknown"))
        legacy = dict(values)
        legacy.pop("workload_mode")
        legacy.pop("in_flight_iterations")
        self.assertTrue(analyze.analyze(windows(200, 600), windows(600, 200), legacy, transition())["passed"])
        self.assertEqual(analyze.analyze(windows(200, 600), windows(600, 200), legacy, transition())["workload_mode"],
                         "synchronized-v1")

    def test_both_phases_reverse_with_unchanged_processes_and_allocations(self):
        result = analyze.analyze(windows(200, 600), windows(600, 200), config(), transition())
        self.assertTrue(result["passed"])
        self.assertAlmostEqual(result["phases"][0]["observed_ratio"], 3)
        self.assertAlmostEqual(result["phases"][1]["observed_ratio"], 1 / 3)
        self.assertEqual(result["change_factors"], {"low": 3, "high": 1 / 3})
        self.assertTrue(result["direction_passed"])

    def test_each_phase_must_meet_inclusive_five_percent_bounds(self):
        for before, after, accepted in ((570, 200, True), (630, 200, True), (569, 200, False),
                                         (631, 200, False), (600, 190, True), (600, 210, True),
                                         (600, 189, False), (600, 211, False)):
            with self.subTest(before=before, after=after):
                result = analyze.analyze(windows(200, 600), windows(before, after), config(), transition())
                self.assertEqual(result["passed"], accepted)

    def test_static_shares_cannot_pass_the_switch_experiment(self):
        result = analyze.analyze(windows(200, 200), windows(600, 600), config(), transition())
        self.assertFalse(result["passed"])
        self.assertFalse(result["direction_passed"])

    def test_good_phase_ratios_alone_do_not_replace_direction_or_window_checks(self):
        result = analyze.analyze(windows(200, 60), windows(600, 20), config(), transition())
        self.assertTrue(all(phase["passed"] for phase in result["phases"]))
        self.assertFalse(result["passed"])
        with self.assertRaisesRegex(ValueError, "three complete"):
            analyze.analyze(windows(200, 600)[:24], windows(600, 200)[:24], config(), transition())

    def test_transition_startup_and_final_windows_are_excluded_without_cherry_picking(self):
        low, high = windows(200, 600), windows(600, 200)
        for index in (0, 18, 19, 20, 35):
            low[index]["iterations"] = high[index]["iterations"] = 10000000
        result = analyze.analyze(low, high, config(), transition())
        self.assertTrue(result["passed"])
        for phase in result["phases"]:
            for name in ("low", "high"):
                self.assertFalse({1, 19, 20, 21, 36} & set(phase[name]["window_numbers"]))
        self.assertEqual(result["phases"][0]["low"]["window_numbers"], list(range(3, 19)))
        self.assertEqual(result["phases"][1]["low"]["window_numbers"], list(range(22, 36)))

    def test_pending_wrong_order_or_restarted_workload_evidence_cannot_pass(self):
        mutations = (
            lambda t: t["updates"][1]["applied_record"]["compute_share_update"].update(
                state="TASK_COMPUTE_SHARE_UPDATE_STATE_PENDING"),
            lambda t: t["updates"].reverse(),
            lambda t: t["processes_after"]["low"].update(start_ticks=9999),
            lambda t: t["queues_after"]["xqueues"][0].update(handle=9999),
            lambda t: t["final_records"]["low"]["allocation"].update(allocation_id="replacement"),
            lambda t: t["updates"][1].update(requested_ns=91_100_000_000),
            lambda t: t.update(switch_started_ns=50_000_000_000),
            lambda t: t["updates"][0].update(revision=2))
        for index, mutate in enumerate(mutations):
            value = transition()
            mutate(value)
            with self.subTest(mutation=index), self.assertRaises(ValueError):
                analyze.analyze(windows(200, 600), windows(600, 200), config(), value)

    def test_invalid_settings_and_duplicate_fields_are_rejected(self):
        for key, value in (("duration_seconds", 31), ("window_seconds", True), ("switch_seconds", 5),
                           ("switch_seconds", 170), ("settle_seconds", 0), ("update_timeout_seconds", 100),
                           ("low_share", 0), ("high_share", 80), ("vector_size", -1),
                           ("timeslice_us", 99), ("relative_tolerance", .06), ("unknown", 1)):
            values = config()
            values[key] = value
            with self.subTest(key=key), self.assertRaises(ValueError):
                analyze.validate_config(values)
        with self.assertRaises(ValueError):
            json.loads('{"low_share": 25, "low_share": 75}', object_pairs_hook=analyze.unique_object)

    def test_directory_requires_complete_csv_and_both_original_tasks_succeeded(self):
        with tempfile.TemporaryDirectory(prefix="drex-runtime-share-analysis-") as directory:
            path = Path(directory)
            (path / "workspace").mkdir()
            experiment.write_json(path / "config.json", config())
            experiment.write_json(path / "switch.json", transition())
            for name, before, after in (("low", 200, 600), ("high", 600, 200)):
                with (path / "workspace" / (name + ".csv")).open("w", newline="") as stream:
                    writer = csv.DictWriter(stream, fieldnames=windows(before, after)[0].keys())
                    writer.writeheader()
                    writer.writerows(windows(before, after))
                value = record(name, 75 if name == "low" else 25, True)
                value["placement"] = value.pop("allocation")
                value["state"] = "TASK_STATE_SUCCEEDED"
                experiment.write_json(path / (name + "-latest.json"), value)
            self.assertTrue(analyze.analyze_directory(path)["passed"])
            value["state"] = "TASK_STATE_FAILED"
            experiment.write_json(path / "high-latest.json", value)
            with self.assertRaisesRegex(ValueError, "complete successfully"):
                analyze.analyze_directory(path)
            with self.assertRaises(ValueError):
                analyze.read_windows(path / "workspace/low.csv", 35)


class RuntimeUpdateTest(unittest.TestCase):
    def test_share_request_waits_for_exact_applied_revision(self):
        with tempfile.TemporaryDirectory(prefix="drex-runtime-share-update-") as directory:
            path = Path(directory)
            value = transition()
            value["updates"] = []
            pending = record("high", 75)
            pending["compute_share_update"] = dict(record("high", 25, True)["compute_share_update"],
                                                    state="TASK_COMPUTE_SHARE_UPDATE_STATE_PENDING")
            with mock.patch.object(experiment, "client", side_effect=[record("high", 75), pending,
                                                                      pending, record("high", 25, True)]) as client, \
                    mock.patch.object(experiment.time, "sleep"):
                experiment.apply_update(Path("/fixture"), path, value, "high", 75, 25, 20, mock.Mock())
            request = client.call_args_list[1].args
            self.assertIn("share", request)
            self.assertIn("--compute_share=25", request)
            self.assertIn("--resource_id=gpu:fixture", request)
            self.assertEqual(value["updates"][0]["revision"], 1)
            self.assertIn("applied_observed_ns", value["updates"][0])
            self.assertEqual(client.call_count, 4)

    def test_complete_switch_decreases_before_increasing_without_relaunch(self):
        with tempfile.TemporaryDirectory(prefix="drex-runtime-share-order-") as directory:
            value = transition()
            high_pending = record("high", 75)
            high_pending["compute_share_update"] = dict(record("high", 25, True)["compute_share_update"],
                                                         state="TASK_COMPUTE_SHARE_UPDATE_STATE_PENDING")
            low_pending = record("low", 25)
            low_pending["compute_share_update"] = dict(record("low", 75, True)["compute_share_update"],
                                                        state="TASK_COMPUTE_SHARE_UPDATE_STATE_PENDING")
            with mock.patch.object(experiment, "client", side_effect=[record("high", 75), high_pending,
                                                                      record("high", 25, True), record("low", 25),
                                                                      low_pending, record("low", 75, True)]) as client, \
                    mock.patch.object(experiment, "task_records", return_value=list(value["final_records"].values())), \
                    mock.patch.object(experiment, "process_snapshot", return_value=value["processes_before"]), \
                    mock.patch.object(experiment, "capture_queues", return_value=value["queues_before"]):
                experiment.switch_shares(Path("/fixture"), Path(directory), config(), value, mock.Mock())
            requests = [call.args for call in client.call_args_list if call.args[1] == "share"]
            self.assertEqual([request[2] for request in requests], ["high", "low"])
            self.assertIn("--compute_share=25", requests[0])
            self.assertIn("--compute_share=75", requests[1])
            self.assertLessEqual(value["updates"][0]["applied_observed_ns"], value["updates"][1]["requested_ns"])

    def test_timeout_and_rejection_are_errors_not_applied_updates(self):
        for mode in ("timeout", "rejected"):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory(prefix="drex-runtime-share-update-") as directory:
                value = transition()
                value["updates"] = []
                rejected = record("high", 75)
                rejected["compute_share_update"] = dict(record("high", 25, True)["compute_share_update"],
                                                         state="TASK_COMPUTE_SHARE_UPDATE_STATE_REJECTED")
                with ExitStack() as stack:
                    stack.enter_context(mock.patch.object(experiment, "client",
                                                          side_effect=[record("high", 75), rejected, rejected]))
                    if mode == "timeout":
                        stack.enter_context(mock.patch.object(experiment.time, "monotonic_ns",
                                                              side_effect=[100, 20_000_000_101]))
                    with self.assertRaises((RuntimeError, ValueError)):
                        experiment.apply_update(Path("/fixture"), Path(directory), value,
                                                "high", 75, 25, 20, mock.Mock())
                self.assertNotIn("applied_observed_ns", value["updates"][0])

    def test_failed_decrease_never_submits_the_increase(self):
        with tempfile.TemporaryDirectory(prefix="drex-runtime-share-order-") as directory:
            with mock.patch.object(experiment, "apply_update", side_effect=RuntimeError("decrease rejected")) as apply:
                with self.assertRaisesRegex(RuntimeError, "decrease rejected"):
                    experiment.switch_shares(Path("/fixture"), Path(directory), config(), transition(), mock.Mock())
                self.assertEqual(apply.call_count, 1)
                self.assertEqual(apply.call_args.args[3:6], ("high", 75, 25))


class LifecycleTest(unittest.TestCase):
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
