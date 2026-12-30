"""Test the DReX provider ABI with a CPU-only C fixture, not a vendor SDK."""

import json
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from scripts.compute_demo import endpoint, service


def qualify(build, library):
    tool = Path(__file__).resolve().parents[1] / "scripts/check_compute_provider.py"
    command = [sys.executable, "-B", tool, "--build", build, f"--provider={library}"]
    for target, ordinal, sessions in (("sim-asic", 5, 2), ("sim-fpga", 0, 1)):
        result = subprocess.check_output(
            [*command, target, f"--ordinal={ordinal}", f"--sessions={sessions}", "--expect-uid=test-001"],
            timeout=25)
        report = json.loads(result)
        timer = "device-event" if ordinal == 5 else "host"
        if (report["device"]["mode"] != "reference" or report["device"]["target"] != target
                or not report["released"] or report["search"]["timer"] != timer
                or len(report["transforms"]) != sessions or report["search"]["slices"] != 4):
            raise RuntimeError(f"invalid qualification report: {report}")
    for target, reason in (("sim-npu", "unexpected device UID"), ("npu", "incompatible device")):
        failed = subprocess.run([*command, target, "--expect-uid=wrong"], text=True, capture_output=True, timeout=25)
        if failed.returncode != 1 or failed.stdout or reason not in failed.stderr:
            raise RuntimeError(f"expected provider rejection: {failed.stderr}")


def run(build, library):
    address = endpoint()
    target = f"--controller_address={address}"
    controller = [build / "controller/drex-controller", f"--listen_address={address}"]
    agent = [build / "compute/drex-compute-agent", target, f"--provider={library}"]
    client = [build / "client/drex", target]
    for device, ordinal, limit, message in (
            ("sim-npu", 1, 1, "incompatible device"),
            ("sim-npu", 2, 1, "incompatible device"),
            ("sim-npu", 3, 1, "startup check failed"),
            ("sim-npu", 4, 1, "invalid device time"),
            ("sim-npu", 6, 1, "null buffer"),
            ("sim-npu", 7, 1, "upload failed"),
            ("sim-npu", 8, 1, "open failed"),
            ("npu", 0, 1, "incompatible device"),
            ("cpu", 0, 1, "must target FPGA"),
            ("gpu", 0, 1, "must target FPGA")):
        result = subprocess.run([*agent, f"--device={device}", f"--ordinal={ordinal}",
                                 f"--listen_address={endpoint()}", f"--max_sessions={limit}"],
                                text=True, capture_output=True, timeout=5)
        if result.returncode != 1 or message not in result.stderr or "compute.ready" in result.stderr:
            raise RuntimeError(f"expected {message} for {device} ordinal={ordinal}: {result.stderr}")

    with service(controller, b"server.started"):
        for device in ("sim-npu", "sim-dpu", "sim-fpga", "sim-asic"):
            command = [*agent, f"--device={device}", f"--node_id={device}", "--max_sessions=2",
                       f"--listen_address={endpoint()}"]
            with service(command, b"compute.ready"):
                output = subprocess.check_output([*client, "compute", device, "--weight=50"],
                                                 text=True, timeout=10)
                if "C adapter fixture" not in output or "CPU reference" not in output:
                    raise RuntimeError(f"wrong provider identity: {output}")
                data = "2 3\n" + "1 4\n" * 65
                run = subprocess.run([*client, "apply", device, "65", "2", "1", "--weight=50", "--timings"],
                                     input=data, capture_output=True, text=True, timeout=10, check=True)
                if run.stdout != "14\n" * 65 or "timer=host slices=3" not in run.stderr:
                    raise RuntimeError(f"wrong provider output: {run}")
                iteration = subprocess.run(
                    [*client, "apply", device, "65", "2", "2", "--steps=5", "--weight=50", "--timings"],
                    input="0 1 1 0\n" + "1 4\n" * 65, capture_output=True, text=True, timeout=10, check=True)
                if iteration.stdout != "4 1\n" * 65 or "timer=host slices=15" not in iteration.stderr:
                    raise RuntimeError(f"wrong provider transition: {iteration}")
                nodes = json.loads(subprocess.check_output(
                    [*client, "nodes", "--output=json"], text=True, timeout=5))
                node = next(n["node"] for n in nodes["nodes"] if n["node"]["node_id"] == device)
                slot = node["compute_resources"][0]
                if (slot["labels"]["hardware_backed"] != "false" or slot["vendor"] != "DReX test"
                        or slot["labels"]["drex.device.uid"] != "test-001"):
                    raise RuntimeError(f"missing reference metadata: {slot}")


if __name__ == "__main__":
    run(Path(sys.argv[1]), Path(sys.argv[2]))
    qualify(Path(sys.argv[1]), Path(sys.argv[2]))
