#!/usr/bin/env python3
"""Exercise CUDA source discovery without a CUDA toolchain or hardware."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class CudaCheckTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="drex-cuda-script-test-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        (self.root / "scripts").mkdir()
        shutil.copy2(ROOT / "scripts/check_cuda.sh", self.root / "scripts/check_cuda.sh")
        self.bin = self.root / "bin"
        self.bin.mkdir()
        self.environment = dict(os.environ, PATH=str(self.bin) + ":" + os.environ["PATH"],
                                DREX_CUDA_TEST_LOG=str(self.root / "calls"))
        self.tool("clang-format", '#!/bin/sh\nprintf "format %s\\n" "$*" >> "$DREX_CUDA_TEST_LOG"\n')
        self.tool("nvcc", '#!/bin/sh\nprintf "compile %s\\n" "$*" >> "$DREX_CUDA_TEST_LOG"\n')

    def tool(self, name, body):
        path = self.bin / name
        path.write_text(body)
        path.chmod(0o755)

    def run_check(self):
        return subprocess.run(["bash", str(self.root / "scripts/check_cuda.sh")],
                              env=self.environment, capture_output=True, text=True, timeout=5)

    def test_missing_retired_directory_and_generated_artifacts(self):
        for name in ("01-gpu/workload.cu", "01-gpu/helper.cuh", "02-gpu/workload.cu",
                     "01-gpu/build/generated.cu", "01-gpu/results/generated.cu"):
            path = self.root / "experiments" / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch()
        result = self.run_check()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("3 file(s)", result.stdout)
        self.assertIn("2 translation unit(s)", result.stdout)
        calls = (self.root / "calls").read_text()
        self.assertNotIn("generated.cu", calls)
        self.assertIn("helper.cuh", calls)
        self.assertEqual(calls.count("compile "), 2)

    def test_scan_and_sort_failure_cannot_report_success(self):
        (self.root / "experiments").mkdir()
        for tool in ("find", "sort"):
            with self.subTest(tool=tool):
                self.tool(tool, "#!/bin/sh\nexit 23\n")
                result = self.run_check()
                self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertNotIn("passed", result.stdout)
                self.assertFalse((self.root / "calls").exists())
                (self.bin / tool).unlink()

    def test_no_experiment_directory_reports_empty_source_set(self):
        result = self.run_check()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("no CUDA source files", result.stdout)


if __name__ == "__main__":
    unittest.main()
