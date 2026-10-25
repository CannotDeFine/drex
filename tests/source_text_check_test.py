#!/usr/bin/env python3
"""Exercise source text policy with isolated repositories and Unicode fixtures."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class SourceTextCheckTest(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="drex-source-text-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        (self.root / "scripts").mkdir()
        shutil.copy2(ROOT / "scripts/check_source_text.py", self.root / "scripts/check_source_text.py")
        subprocess.run(["git", "init", "--quiet", str(self.root)], check=True)

    def write(self, relative, text):
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")

    def check(self, env=None):
        return subprocess.run([sys.executable, "-B", str(self.root / "scripts/check_source_text.py")],
                              env=env, capture_output=True, text=True, timeout=5)

    def test_english_escaped_fixtures_and_table_symbols_are_allowed(self):
        self.write("tests/example.cc", '// Wide-glyph fixture.\nconst char *text = "\\u4E2D\\U0001F44D";\n')
        self.write("scripts/console.sh", "# Table borders are presentation, not emoji.\n"
                   "printf '\u256d\u2500\u256e \u00b7 \u203a'\n")
        result = self.check()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_comments_strings_and_extensionless_hooks_are_checked(self):
        for path, text in (("client/example.cc", "// \u4e2d\u6587\n"),
                           ("config/node.json", '{"label": "\U0001f44d"}\n'),
                           (".githooks/example", "# \U0001f1e8\U0001f1f3\n"),
                           ("scripts/star.sh", "# \u2b50\n"),
                           ("CMakeLists.txt", "# \U00020000\n"),
                           ("tests/keycap.py", 'value = "1\ufe0f\u20e3"\n')):
            with self.subTest(path=path):
                self.write(path, text)
                result = self.check()
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertIn(f"{path}:1:", result.stderr)
                self.assertIn("use English text or escaped Unicode test fixtures", result.stderr)
                (self.root / path).unlink()

    def test_external_generated_and_ignored_sources_are_not_checked(self):
        self.write(".gitignore", "local.py\n")
        for path in ("3rdparty/library/example.cc", "build/generated.cc",
                     "experiments/01/results/local.py", "xsched/example.h", "local.py"):
            self.write(path, "// \u4e2d\u6587 \U0001f44d\n")
        result = self.check()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_tracked_and_untracked_sources_are_checked_and_deleted_files_are_skipped(self):
        self.write("common/tracked.h", "// \u4e2d\u6587\n")
        subprocess.run(["git", "-C", str(self.root), "add", "common/tracked.h"], check=True)
        result = self.check()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        (self.root / "common/tracked.h").unlink()
        result = self.check()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_invalid_utf8_is_an_error(self):
        (self.root / "invalid.py").write_bytes(b"\xff\n")
        result = self.check()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("cannot read UTF-8 source", result.stderr)

    def test_enumeration_failure_cannot_report_success(self):
        self.write("tools/git", "#!/bin/sh\nexit 23\n")
        (self.root / "tools/git").chmod(0o755)
        result = self.check(env=dict(os.environ, PATH=str(self.root / "tools") + os.pathsep + os.environ["PATH"]))
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("could not enumerate files", result.stderr)
        self.assertNotIn("passed", result.stdout)


if __name__ == "__main__":
    unittest.main()
