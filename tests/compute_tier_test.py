"""Check tier placement on declared software profiles, never count them as hardware."""

from contextlib import ExitStack
import json
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(root), str(root / "python")]
from drex import Linear
from scripts.compute_demo import endpoint, service


def run(build):
    address = endpoint()
    target = f"--controller_address={address}"
    client = [build / "client/drex", target]
    controller = [build / "controller/drex-controller", f"--listen_address={address}"]
    tiers = ["high", "medium", "low"]
    with service(controller, b"server.started"):
        for kind in ["fpga", "npu", "asic", "dpu"]:
            device = f"sim-{kind}"
            with ExitStack() as stack:
                # Reverse order: first-fit would consume the high tier for every task.
                for index, tier in enumerate(tiers):
                    command = [build / "compute/drex-compute-agent", target, f"--device={device}",
                               f"--tier={tier}", f"--node_id={kind}-{index}",
                               f"--listen_address={endpoint()}"]
                    stack.enter_context(service(command, b"compute.ready"))
                summary = json.loads(subprocess.check_output([*client, "capacity", "--output=json"], timeout=6))
                row, = [r for r in summary["groups"] if r["kind"] == f"COMPUTE_KIND_{kind.upper()}"]
                if (not row["reference"] or int(row["registered_devices"]) != 3 or
                        [int(row["ready_" + t]) for t in tiers] != [1, 1, 1]):
                    raise RuntimeError(f"tier summary mismatch: {row}")
                for index, tier in enumerate(tiers):
                    out = subprocess.check_output([*client, "compute", device, f"--min_tier={tier}"],
                                                  text=True, timeout=10)
                    task, node = out.split()[:2]
                    state = json.loads(subprocess.check_output(
                        [*client, "status", task, "--output=json"], text=True, timeout=5))
                    placement = state["placement"]["compute_resources"][0]
                    if (node != f"{kind}-{index}" or placement["tier"] != f"COMPUTE_TIER_{tier.upper()}"
                            or "CPU reference" not in out):
                        raise RuntimeError(f"incorrect tier or reference identity: {out}")

                # Override lowest-suitable placement. Do not silently move
                # a second call to either of the two free Agents.
                pin = f"{kind}-0"
                with Linear(device, [2], inputs=1, outputs=1, node=pin, try_now=True,
                            controller=address, executable=client[0]) as stream:
                    if stream([7])[0] != 14 or stream.status()["allocation"]["node_id"] != pin:
                        raise RuntimeError("node constraint did not override tier preference")
                    for flags in ([f"--node={pin}"], [f"--node={kind}-2", "--min_tier=medium"]):
                        refused = subprocess.run([*client, "compute", device, "--try_now", *flags],
                                                 capture_output=True, timeout=6)
                        if refused.returncode != 6 or refused.stdout:
                            raise RuntimeError(f"ignored node, tier or occupancy: {refused}")

                # The reference mode must never satisfy the native target.
                if kind == "npu":
                    missing = subprocess.run([*client, "compute", kind], text=True,
                                             capture_output=True, timeout=10)
                    if missing.returncode != 1 or missing.stdout or "compute:" not in missing.stderr:
                        raise RuntimeError("native request did not fail closed")
        bad = subprocess.run([*client, "compute", "cpu", "--min_tier=invalid"],
                             capture_output=True, timeout=5)
        if bad.returncode != 2 or bad.stdout:
            raise RuntimeError("accepted invalid tier")


if __name__ == "__main__":
    run(Path(sys.argv[1]))
