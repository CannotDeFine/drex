"""Check that throughput and device time are measured independently."""

import io
import os
from pathlib import Path
import re
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import pool_display
from share_demo import Measurement, gpu_summary, rates


class PoolMetricsTest(unittest.TestCase):
    def test_counter_deltas(self):
        before = {"fg": (10, 9, 90), "bg": (10, 5, 35)}
        after = {"fg": (1_000_010, 209, 6_000_090), "bg": (1_000_010, 105, 2_000_035)}
        result = rates(before, after)
        fg, bg = result["fg"], result["bg"]
        self.assertEqual((fg.rate, bg.rate), (200, 100))
        self.assertEqual((fg.mean_us, bg.mean_us), (30, 20))
        summary = gpu_summary(fg, bg, 3, True)
        self.assertIn("time 3.0000:1", summary)
        self.assertIn("rate 2.0000:1 (-33.33%)", summary)
        self.assertIn("unequal batches", gpu_summary(fg, bg, 3, False))
        self.assertIsNone(rates(before, before))
        self.assertIsNone(rates(after, before))


class DashboardTest(unittest.TestCase):
    def test_stages_fit_and_bars_use_measured_time(self):
        simulated = {"labels": {"drex.control.timer": "host"}}
        devices = {"cuda": {"labels": {"drex.control.timer": "cuda-event", "drex.demo.gemm_side": "384"},
                            "model": "NVIDIA GeForce GTX 1660 SUPER"},
                   "a100": simulated, "dpu": simulated}
        tasks = {"gpu-full": ("a100", 100, 0), "dpu-fg": ("dpu", 2, 0), "dpu-bg": ("dpu", 1, 0)}
        for phase, weight in enumerate((50, 2, 3), start=1):
            tasks["gpu-fg"] = ("cuda", weight, phase - 1)
            if phase > 1:
                tasks["gpu-bg"] = ("cuda", 1, 0)
            metrics = {key: Measurement(100, 1_000_000, 100_000_000) for key in tasks}
            metrics["gpu-fg"] = Measurement(150, 1_000_000, 150_000_000)
            for columns in (72, 80, 120):
                lines = pool_display.render(devices, tasks, metrics, phase, 19.5, "12:00:00",
                                            phase == 2, columns, 0)
                clean = [re.sub(r"\033\[[0-9;]*m", "", line) for line in lines]
                self.assertLess(len(clean), pool_display.MIN_LINES)
                self.assertLess(max(map(len, clean)), columns)
                frame = "\n".join(clean)
                self.assertEqual(frame.count("SIMULATED"), 2)
                self.assertIn("CUDA EVENT", frame)
                self.assertIn("384×384 FP32", frame)
                self.assertIn(f"{len(tasks)} tasks", frame)
                if phase == 1:
                    self.assertIn("Waiting to join", frame)
                    self.assertNotIn("APPLIED", frame)
                else:
                    self.assertIn("60.0%", frame)
                    self.assertIn("40.0%", frame)
                    self.assertIn(f"APPLIED r{phase - 1}", frame)
                    self.assertIn(f"Target {weight}:1", frame)
                    self.assertIn("Time 1.5000:1", frame)

    def test_terminal_lifecycle(self):
        output = io.StringIO()
        with patch("sys.stdout", output):
            self.assertFalse(pool_display.enabled(False))
            with self.assertRaises(KeyboardInterrupt):
                with pool_display.Dashboard({}, False):
                    raise KeyboardInterrupt
        self.assertIn("\033[?1049h\033[?25l", output.getvalue())
        self.assertTrue(output.getvalue().endswith("\033[?25h\033[?1049l"))

    def test_fallback(self):
        with patch("sys.stdout.isatty", return_value=True), \
                patch.dict(os.environ, {"TERM": "xterm-256color"}, clear=True), \
                patch("shutil.get_terminal_size", return_value=os.terminal_size((80, 24))) as size:
            self.assertTrue(pool_display.enabled(False))
            self.assertFalse(pool_display.enabled(True))
            size.return_value = os.terminal_size((80, 15))
            self.assertFalse(pool_display.enabled(False))
            size.return_value = os.terminal_size((60, 24))
            self.assertFalse(pool_display.enabled(False))
            size.return_value = os.terminal_size((80, 24))
            os.environ["NO_COLOR"] = "1"
            self.assertFalse(pool_display.enabled(False))


if __name__ == "__main__":
    unittest.main()
