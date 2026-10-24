#!/usr/bin/env python3
"""No-network checks for the optional dependency bootstrap contract."""

import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("build_xsched", ROOT / "scripts/lib/build_xsched.py")
builder = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(builder)


class XSchedBuildTest(unittest.TestCase):
    def test_argument_validation(self):
        for args, code in ((["--help"], 0), (["--xsched-only"], 2), (["--with-xsched=unknown"], 2)):
            result = subprocess.run([str(ROOT / "scripts/build_deps.sh"), *args], capture_output=True)
            self.assertEqual(result.returncode, code, result.stderr)

    def test_source_validation(self):
        revision = "a" * 40
        for output, good in (([revision, "", " 123 submodule"], True),
                             (["b" * 40], False),
                             ([revision, " M changed"], False),
                             ([revision, "", "+123 submodule"], False),
                             ([revision, "", "-123 submodule"], False)):
            with mock.patch.object(builder, "run", side_effect=output):
                if good:
                    builder.verify_source(Path("source"), revision)
                else:
                    with self.assertRaises(ValueError):
                        builder.verify_source(Path("source"), revision)

    def test_lock_and_existing_install_fail_closed(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "cmake").mkdir()
            lock = json.loads((ROOT / "cmake/xsched.lock.json").read_text())
            (root / "cmake/xsched.lock.json").write_text(json.dumps(lock))
            prefix = root / "install"
            installed = prefix / "xsched" / lock["revision"]
            installed.mkdir(parents=True)
            (installed / "unmanaged").touch()
            with mock.patch.object(builder, "run") as run:
                with self.assertRaisesRegex(ValueError, "unmanaged"):
                    builder.build(root, prefix, 2)
                run.assert_not_called()
            lock["revision"] = "main"
            (root / "cmake/xsched.lock.json").write_text(json.dumps(lock))
            with self.assertRaisesRegex(ValueError, "full commit"):
                builder.build(root, prefix, 2)

    def test_packaging_and_installed_launcher(self):
        with tempfile.TemporaryDirectory(prefix="drex-package-test-") as directory:
            root = Path(directory)
            runtime = root / "runtime with spaces"
            for relative in ("bin/xserver", "lib/libshimcuda.so", "lib/libhalcuda.so",
                             "lib/libpreempt.so", "share/drex/submodules.txt",
                             "share/licenses/xsched/LICENSE"):
                path = runtime / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.touch()
            (runtime / "bin/xserver").chmod(0o755)
            manifest = runtime / "share/drex/xsched.lock.json"
            manifest.write_text((ROOT / "cmake/xsched.lock.json").read_text())
            for name in ("libcuda.so", "libcuda.so.1"):
                (runtime / "lib" / name).symlink_to(runtime / "lib/libshimcuda.so")
            (root / "CMakeLists.txt").write_text(
                'cmake_minimum_required(VERSION 3.22)\nproject(package_test NONE)\n'
                f'set(PROJECT_SOURCE_DIR "{ROOT}")\n'
                'set(CMAKE_INSTALL_BINDIR bin)\nset(CMAKE_INSTALL_DOCDIR share/doc/drex)\n'
                'set(DREX_BUNDLE_XSCHED ON)\n'
                f'set(DREX_XSCHED_ROOT "{runtime}")\n'
                f'include("{ROOT}/cmake/XSchedRuntime.cmake")\n')
            configure = ["cmake", "-S", str(root), "-B", str(root / "build")]
            def checked(args):
                result = subprocess.run(args, capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                return result
            checked(configure)
            installed = root / "installed"
            checked(["cmake", "--install", str(root / "build"), "--prefix", str(installed)])
            self.assertTrue((installed / "libexec/drex/xsched/lib/libcuda.so").is_symlink())
            for name in ("libcuda.so", "libcuda.so.1"):
                self.assertEqual((installed / "libexec/drex/xsched/lib" / name).readlink(), Path("libshimcuda.so"))
            self.assertTrue((installed / "libexec/drex/xsched/share/licenses/xsched/LICENSE").exists())
            config = root / "node.json"
            config.write_text(json.dumps({"agent_binary": "/bin/true", "agent": {"node_id": "test"},
                                          "xsched": {"mode": "managed", "allow_remote_listener": True}}))
            result = checked([str(installed / "bin/drex-node"), "--config", str(config), "--check"])
            self.assertEqual(json.loads(result.stdout)["prefix"], str(installed / "libexec/drex/xsched"))
            # A system-driver alias or a different revision must not be packaged.
            alias = runtime / "lib/libcuda.so"
            alias.unlink()
            alias.symlink_to("libhalcuda.so")
            self.assertNotEqual(subprocess.run(configure, capture_output=True).returncode, 0)
            alias.unlink()
            alias.symlink_to("libshimcuda.so")
            manifest.write_text(json.dumps({"revision": "a" * 40, "repository": "other"}))
            self.assertNotEqual(subprocess.run(configure, capture_output=True).returncode, 0)


if __name__ == "__main__":
    unittest.main()
