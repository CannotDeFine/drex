"""Verify a visible CUDA ordinal and fail closed on a different device."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / "scripts"))
from compute_pool import local_pool


def check_lazy_loading(build):
    with local_pool(build, ["cpu", "sim-fpga"], 1) as (client, _, services):
        for target, process in zip(("cpu", "sim-fpga"), services[1:]):
            subprocess.check_output([*client, "compute", target], timeout=10)
            maps = Path(f"/proc/{process.pid}/maps").read_text()
            if any(name in maps for name in ("drex-compute-cuda.so", "libcublas.so", "libcudart.so")):
                raise RuntimeError(f"{target} loaded the GPU backend")
    # An isolated copy of the executable, with no sibling module. Even a
    # working directory containing the correct module must not be searched.
    source = (build / "compute/drex-compute-agent").resolve()
    with TemporaryDirectory(dir=source.parent) as folder:
        agent = Path(folder) / source.name
        os.link(source, agent)
        failed = subprocess.run([agent, "--device=gpu", "--controller_address=127.0.0.1:0"],
                                cwd=source.parent, capture_output=True, text=True, timeout=10)
        if (failed.returncode != 1 or "cannot load DReX CUDA backend" not in failed.stderr
                or "compute.ready" in failed.stderr):
            raise RuntimeError(f"missing CUDA module was not rejected: {failed.stderr}")


def run(build, ordinal):
    check_lazy_loading(build)
    tool = root / "scripts/check_compute_provider.py"
    probe = [sys.executable, "-B", tool, "gpu", f"--build={build}", f"--ordinal={ordinal}"]
    report = json.loads(subprocess.check_output([*probe, "--sessions=1"], timeout=30))
    device = report["device"]
    uid = device["uid"]
    if (not uid.startswith("GPU-") or device["resource_id"] != f"gpu:{uid}"
            or device["ordinal"] != ordinal or device["mode"] != "builtin"):
        raise RuntimeError("inconsistent CUDA identity")
    pinned = json.loads(subprocess.check_output([*probe, f"--expect-uid={uid}"], timeout=30))
    if pinned["device"] != device or any(t["timer"] != "cuda-event" for t in pinned["transforms"]):
        raise RuntimeError("pinned CUDA device changed")
    agent = build / "compute/drex-compute-agent"
    for options, reason in (
        (["--device=gpu", "--ordinal=4294967295"], "outside the visible device list"),
        (["--device=gpu", f"--ordinal={ordinal}", "--expect_uid=GPU-not-the-requested-device"],
         "unexpected device UID"),
        (["--device=cpu", "--ordinal=1"], "nonzero ordinal requires CUDA or a provider"),
    ):
        result = subprocess.run([agent, "--controller_address=127.0.0.1:0", *options],
                                text=True, capture_output=True, timeout=15)
        if result.returncode != 1 or reason not in result.stderr or "compute.ready" in result.stderr:
            raise RuntimeError(f"device identity check failed: {result.stderr}")
    print(f"CUDA ordinal {ordinal} verified in exclusive and shared modes; mismatches refused")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--ordinal", type=int, default=0)
    args = parser.parse_args()
    run(args.build, args.ordinal)
