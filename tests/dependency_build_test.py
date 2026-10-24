#!/usr/bin/env python3
"""Exercise dependency option wiring without fetching or building dependencies."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class DependencyBuildTest(unittest.TestCase):
    def test_rdma_is_opt_in_and_is_reset_explicitly_on_normal_builds(self):
        with tempfile.TemporaryDirectory(prefix="drex-deps-options-") as directory:
            root = Path(directory)
            (root / "scripts/lib").mkdir(parents=True)
            (root / "cmake").mkdir()
            for relative in ("scripts/build_deps.sh", "scripts/lib/console.sh", "cmake/dependencies.lock"):
                shutil.copy2(ROOT / relative, root / relative)
            for name in ("brpc", "protobuf", "protobuf/third_party/abseil-cpp"):
                (root / "3rdparty" / name).mkdir(parents=True, exist_ok=True)
                (root / "3rdparty" / name / "CMakeLists.txt").touch()
            tools = root / "tools"
            tools.mkdir()
            git = tools / "git"
            git.write_text('#!/usr/bin/python3\nimport os,sys\nfrom pathlib import Path\n'
                           'if "update" in sys.argv and sys.argv[2] == str(Path(os.environ["TEST_LOCK"]).parent.parent):\n'
                           '    sys.exit(23)  # Never reset verified direct sources to an old index.\n'
                           'if "status" in sys.argv:\n'
                           '    for line in Path(os.environ["TEST_LOCK"]).read_text().splitlines():\n'
                           '        if line and not line.startswith("#"):\n'
                           '            name,revision=line.split(); print(" " + revision + " " + name)\n')
            git.chmod(0o755)
            cmake = tools / "cmake"
            cmake.write_text('#!/usr/bin/python3\nimport json,os,sys\n'
                             'with open(os.environ["TEST_CALLS"], "a") as stream:\n'
                             '    stream.write(json.dumps(sys.argv[1:]) + "\\n")\n')
            cmake.chmod(0o755)
            calls = root / "calls.jsonl"
            env = dict(os.environ, PATH=str(tools) + os.pathsep + os.environ["PATH"],
                       RPC_THIRD_PARTY_PREFIX=str(root / "prefix"), TEST_LOCK=str(root / "cmake/dependencies.lock"),
                       TEST_CALLS=str(calls), DREX_JOBS="1", NO_COLOR="1")
            for arguments, expected in ((["--with-rdma"], "ON"), ([], "OFF")):
                calls.write_text("")
                completed = subprocess.run(["bash", str(root / "scripts/build_deps.sh"), *arguments],
                                           env=env, capture_output=True, text=True, timeout=10)
                self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
                configured = [json.loads(line) for line in calls.read_text().splitlines()]
                brpc = next(call for call in configured if "-S" in call and str(root / "3rdparty/brpc") in call)
                self.assertIn("-DWITH_RDMA=" + expected, brpc)
            completed = subprocess.run(["bash", str(root / "scripts/build_deps.sh"), "--with-rdma",
                                        "--with-xsched=cuda", "--xsched-only"],
                                       env=env, capture_output=True, text=True, timeout=5)
            self.assertEqual(completed.returncode, 2)
            self.assertIn("cannot be combined", completed.stderr)


if __name__ == "__main__":
    unittest.main()
