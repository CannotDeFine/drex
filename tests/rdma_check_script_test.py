#!/usr/bin/env python3
"""Test the RDMA gate with tiny CMake projects, without RDMA hardware."""

import os
from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class RdmaCheckScriptTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="drex-rdma-gate-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name) / "source with spaces"
        self.root.mkdir()
        self.build = self.root / "build"

    def configure(self, body, *options):
        (self.root / "CMakeLists.txt").write_text(
            'cmake_minimum_required(VERSION 3.22)\nproject(Fixture NONE)\n'
            'option(DREX_ENABLE_RDMA "Fixture RDMA support" ON)\n'
            'include(CTest)\n' + body)
        result = subprocess.run(
            ["cmake", "-S", str(self.root), "-B", str(self.build), *options],
            capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def run_gate(self, root=None, build=None):
        return subprocess.run(
            ["bash", "-euo", "pipefail", "-c",
             'source "$1"; source "$2"; drex_check_rdma_build "$3" "$4" 1',
             "rdma-check-test", str(ROOT / "scripts/lib/console.sh"),
             str(ROOT / "scripts/lib/rdma_checks.sh"),
             str(root or self.root), str(build or self.build)],
            env=dict(os.environ, NO_COLOR="1"), capture_output=True, text=True, timeout=10)

    def test_gate_enables_previously_disabled_tests(self):
        self.configure('if(BUILD_TESTING)\n'
                       'add_test(NAME fixture COMMAND "${CMAKE_COMMAND}" -E true)\n'
                       'endif()\n', "-DBUILD_TESTING=OFF")
        result = self.run_gate()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("BUILD_TESTING:BOOL=ON", (self.build / "CMakeCache.txt").read_text())
        self.assertIn("1/1 Test", result.stdout)

    def test_empty_test_suite_is_an_error(self):
        self.configure("")
        result = self.run_gate()
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("No tests were found", result.stdout)

    def test_failed_test_is_an_error(self):
        self.configure('add_test(NAME fixture COMMAND "${CMAKE_COMMAND}" -E false)\n')
        result = self.run_gate()
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("fixture", result.stdout)

    def test_configure_failure_is_not_hidden_by_later_steps(self):
        self.configure("")
        (self.root / "CMakeLists.txt").write_text('message(FATAL_ERROR "fixture failure")\n')
        result = self.run_gate()
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("fixture failure", result.stdout)
        self.assertNotIn("Test project", result.stdout)

    def test_build_failure_does_not_run_tests(self):
        self.configure('add_custom_target(fail ALL COMMAND "${CMAKE_COMMAND}" -E false)\n'
                       'add_test(NAME fixture COMMAND "${CMAKE_COMMAND}" -E true)\n')
        result = self.run_gate()
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("Test project", result.stdout)

    def test_missing_cache_wrong_checkout_and_tcp_only_build_are_rejected(self):
        self.configure("", "-DDREX_ENABLE_RDMA=OFF")
        for kwargs in ({"build": self.root / "missing"},
                       {"root": self.root.parent}, {}):
            with self.subTest(kwargs=kwargs):
                result = self.run_gate(**kwargs)
                self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                self.assertIn("preconfigured RDMA build for this checkout", result.stderr)
        self.configure("", "-DDREX_ENABLE_RDMA=ON")
        result = self.run_gate(root=self.root.parent)
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
