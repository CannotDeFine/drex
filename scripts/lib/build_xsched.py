#!/usr/bin/env python3
"""Build an unmodified, pinned XSched runtime outside the DReX CMake graph."""

from __future__ import annotations

import argparse
import fcntl
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys


def run(*arguments: str | Path, capture: bool = False) -> str:
    result = subprocess.run([str(value) for value in arguments], check=True,
                            text=True, stdout=subprocess.PIPE if capture else None)
    return result.stdout.strip() if capture else ""


def verify_source(source: Path, revision: str) -> None:
    if run("git", "-C", source, "rev-parse", "HEAD", capture=True) != revision:
        raise ValueError(f"XSched checkout does not match locked revision: {source}")
    if run("git", "-C", source, "status", "--porcelain", "--untracked-files=all",
           capture=True):
        raise ValueError(f"XSched checkout is dirty; refusing to alter it: {source}")
    modules = run("git", "-C", source, "submodule", "status", "--recursive", capture=True)
    # strip() removes the first status space, but never a failure marker.
    if any(line and line[0] in "+-U" for line in modules.splitlines()):
        raise ValueError("XSched submodules must match the pinned recursive gitlinks")


def verify_install(prefix: Path) -> None:
    for relative in ("bin/xserver", "lib/libshimcuda.so", "lib/libhalcuda.so",
                     "lib/libpreempt.so"):
        if not (prefix / relative).is_file():
            raise ValueError(f"incomplete XSched installation: {prefix / relative}")
    for name in ("libcuda.so", "libcuda.so.1"):
        alias = prefix / "lib" / name
        if not alias.is_symlink() or alias.resolve() != (prefix / "lib/libshimcuda.so").resolve():
            raise ValueError(f"invalid XSched CUDA interception alias: {alias}")


def install_notices(source: Path, destination: Path) -> None:
    files = run("git", "-C", source, "ls-files", "--recurse-submodules", capture=True)
    for relative in files.splitlines():
        name = Path(relative).name.lower()
        if (re.fullmatch(r"(?:licen[cs]e|copying|notice|copyright)(?:[._-].*)?", name)
                and Path(name).suffix in ("", ".txt", ".md", ".rst", ".html")):
            path = source / relative
            if path.is_file():
                target = destination / relative
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(path, target)
    if not (destination / "LICENSE").is_file():
        raise ValueError("XSched license was not found; refusing an incomplete distribution")


def build(root: Path, deps_prefix: Path, jobs: int) -> Path:
    lock = json.loads((root / "cmake/xsched.lock.json").read_text())
    revision = lock["revision"]
    if not re.fullmatch(r"[0-9a-f]{40}", revision):
        raise ValueError("XSched lock must contain a full commit SHA")
    if lock["repository"] != "https://github.com/XpuOS/xsched.git":
        raise ValueError("unexpected XSched upstream repository")
    cache = root / "3rdparty/build/xsched" / revision
    prefix = deps_prefix / "xsched" / revision
    source = cache / "source"
    cache.mkdir(parents=True, exist_ok=True)
    # Serialize bootstrap/install operations, including a custom dependency prefix.
    with (cache / "build.lock").open("w") as guard:
        fcntl.flock(guard, fcntl.LOCK_EX | fcntl.LOCK_NB)
        manifest = prefix / "share/drex/xsched.lock.json"
        if manifest.exists():
            if json.loads(manifest.read_text()) != lock:
                raise ValueError(f"XSched installation provenance mismatch: {prefix}")
            verify_install(prefix)
            print(f"XSched already installed: {prefix}")
            return prefix
        if prefix.exists() and any(prefix.iterdir()):
            raise ValueError(f"incomplete/unmanaged install at {prefix}; choose another prefix")
        if not source.exists():
            run("git", "clone", "--no-checkout", lock["repository"], source)
            run("git", "-C", source, "checkout", "--detach", revision)
        # Never reset a cache checkout or update a caller's reference tree.
        if run("git", "-C", source, "rev-parse", "HEAD", capture=True) != revision:
            raise ValueError(f"unexpected XSched checkout at {source}")
        if run("git", "-C", source, "status", "--porcelain", capture=True):
            raise ValueError(f"dirty XSched checkout at {source}")
        run("git", "-C", source, "submodule", "update", "--init", "--recursive")
        verify_source(source, revision)
        run("cmake", "-S", source, "-B", cache / "build",
            "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_POLICY_VERSION_MINIMUM=3.5",
            f"-DCMAKE_INSTALL_PREFIX={prefix}", "-DCMAKE_INSTALL_LIBDIR=lib",
            "-DCMAKE_SKIP_RPATH=ON", "-DPLATFORM_CUDA=ON", "-DSHIM_SOFTLINK=ON",
            "-DBUILD_SERVICE=ON", "-DBUILD_TEST=OFF")
        run("cmake", "--build", cache / "build", "--parallel", str(jobs))
        run("cmake", "--install", cache / "build")
        verify_install(prefix)
        install_notices(source, prefix / "share/licenses/xsched")
        manifest.parent.mkdir(parents=True, exist_ok=True)
        # Written last: an interrupted install is never mistaken for a ready runtime.
        manifest.write_text(json.dumps(lock, indent=2) + "\n")
        (manifest.parent / "submodules.txt").write_text(
            run("git", "-C", source, "submodule", "status", "--recursive", capture=True) + "\n")
        print(f"XSched installed: {prefix}")
        return prefix


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--prefix", type=Path, required=True)
    parser.add_argument("--jobs", type=int, required=True)
    args = parser.parse_args()
    try:
        if args.jobs < 1:
            raise ValueError("jobs must be positive")
        build(args.root.resolve(), args.prefix.resolve(), args.jobs)
        return 0
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
