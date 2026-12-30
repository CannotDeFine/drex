"""Use the real HLS sources on the CPU. No XRT runtime or board is required."""

import json
import os
from pathlib import Path
import subprocess
import sys


def run(build):
    client = build / "client/drex"

    def pool(*args):
        return subprocess.check_output([client, "pool", "--u55c-sim", *args], text=True, timeout=60)

    reports = json.loads(pool("--coverage", "--output=json"))
    if [r["device"]["target"] for r in reports] != ["cpu", "sim-fpga"]:
        raise RuntimeError("unexpected targets")
    report = reports[1]
    device = report["device"]
    if (device["mode"] != "reference" or device["uid"] != "drex-matmul-csim-0"
            or not report["released"] or len(report["transforms"]) != 2):
        raise RuntimeError(f"missing C simulation: {report}")

    launcher = Path(__file__).resolve().parents[1] / "demo-u55c"
    env = dict(os.environ, DREX_CLIENT_BINARY=str(client))
    demo = subprocess.check_output([launcher], env=env, text=True, timeout=60)
    if "Sharing local-sim-fpga" not in demo or "0 active sessions" not in demo:
        raise RuntimeError(demo)
    comparison = json.loads(subprocess.check_output(
        [launcher, "--fairness", "--steps=2", "--seconds=0.1", "--output=json"], env=env, timeout=60))
    fpga = [row for row in comparison if row["device"] == "sim-fpga"]
    if ([row["weights"] for row in fpga] != [[50, 25], [75, 25]]
            or any([s["steps"] for s in row["streams"]] != [2, 2] for row in fpga)):
        raise RuntimeError("expected equal-work U55C simulation with a live weight change")
    elastic = pool("--elastic")
    if "search queued on sim-fpga" not in elastic or "96 ordered batches verified" not in elastic:
        raise RuntimeError(elastic)

    # Deliberately pass the simulation library for a physical request.
    provider = build / "compute/drex-u55c-csim.so"
    refused = subprocess.run([build / "compute/drex-compute-agent", "--device=fpga",
                              f"--provider={provider}"], capture_output=True, text=True, timeout=5)
    if refused.returncode != 1 or "incompatible device" not in refused.stderr:
        raise RuntimeError(f"expected native/simulation rejection, got {refused}")
    print("HLS simulation: identity, ranking, reweight, handoff and release verified")


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve())
