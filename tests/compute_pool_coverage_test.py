"""Check local CLI reports end to end, including reference exclusions."""

import argparse
import json
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(root / "scripts"), str(root / "python")]
from compute_coverage import KINDS, summarize
from compute_demo import endpoint, service
from compute_pool import local_pool
from compute_scenario import request
from drex import Linear


def live(client, cuda):
    build = client.parent.parent
    devices = ["cpu", "sim-npu"] + (["gpu"] if cuda else [])
    with local_pool(build, devices, 2) as (cli, address, _):
        other = [build / "compute/drex-compute-agent", cli[1], "--node_id=other", "--device=cpu",
                 "--tier=low", f"--listen_address={endpoint()}"]

        def probe(node, *args, refused=False):
            command = [client, "probe", node, cli[1], *args]
            result = subprocess.run(command, text=True, capture_output=True, timeout=20)
            if result.returncode != int(refused) or (refused and result.stdout):
                raise RuntimeError(f"unexpected probe result: {result}")
            return result.stdout

        def tasks():
            return {task["spec"]["task_id"] for task in request(cli, "tasks")["tasks"]}

        with service(other, b"compute.ready"):
            with Linear("cpu", [2], inputs=1, outputs=1, controller=address, executable=client,
                        node="other", prepare=True) as owner:
                before = tasks()
                probe("other", refused=True)
                probe("other", "--fairness", refused=True)
                probe("local-cpu", "other", refused=True)
                probe("local-cpu", "missing", refused=True)
                probe("local-cpu", "local-sim-npu", "--device=cpu", refused=True)
                probe("local-sim-npu", "--device=npu", refused=True)
                probe("local-cpu", "--expect-model=wrong", refused=True)
                probe("missing", refused=True)
                if tasks() != before:
                    raise RuntimeError("refused probes submitted work")
                nodes = ["local-" + name for name in devices]
                group = subprocess.run([client, "probe", *nodes, cli[1], "--output=json", "--require-complete"],
                                       text=True, capture_output=True, timeout=40)
                if group.returncode != 3:
                    raise RuntimeError(f"expected incomplete candidate coverage: {group}")
                reports = json.loads(group.stdout)
                if [r["node_id"] for r in reports] != nodes:
                    raise RuntimeError("incorrect group order or membership")
                for report, name in zip(reports, devices):
                    if (report["sessions"] != 2
                            or report["device"]["target"] != name or owner([7])[0] != 14):
                        raise RuntimeError("wrong placement or peer interrupted")
                if summarize(reports)["missing_native"] != list(KINDS[2 if cuda else 1:]):
                    raise RuntimeError("live probes misreported native coverage")
                node = "local-gpu" if cuda else "local-cpu"
                phases = json.loads(probe(node, "--fairness", "--seconds=0.1", "--steps=2",
                                          "--uneven", "--output=json"))
                if ([p["weights"] for p in phases] != [[50, 25], [75, 25]]
                        or any(p["node_id"] != node for p in phases)
                        or owner([8])[0] != 16):
                    raise RuntimeError("incorrect fairness placement or unrelated task interrupted")
                for stream in phases[-1]["streams"]:
                    task = request(cli, "status", stream["task_id"])
                    if task["placement"]["node_id"] != node or task["state"] != "TASK_STATE_SUCCEEDED":
                        raise RuntimeError("wrong node or incomplete session")
            before = tasks()
            probe("local-cpu", "other", "--fairness", refused=True)
            if tasks() != before:
                raise RuntimeError("single-slot Agent must fail preflight before running on any target")
            text = probe("other", "--output=table")
            if "single session" not in text or "released" not in text or "host" not in text:
                raise RuntimeError("wrong summary for an exclusive Agent")
            text = probe("other", "local-sim-npu", "--output=table")
            if "Native candidates: 1/6" not in text or text.count("released") != 2 or "reference" not in text:
                raise RuntimeError("wrong candidate table")
            single = json.loads(probe("other", "--device=cpu", "--output=json"))
            if single["node_id"] != "other" or single["sessions"] != 1:
                raise RuntimeError("single-node JSON format changed")
            for group in request(cli, "capacity")["groups"]:
                if group.get("reserved_slots") or group.get("pending_sessions"):
                    raise RuntimeError("a live probe left work in the pool")


def run(command, cuda):
    native = ["cpu", "gpu"] if cuda else ["cpu"]
    if cuda:
        command.append("--cuda")
    references = ["sim-" + name for name in KINDS[2:]]
    sessions = 2 if cuda else 1
    raw = subprocess.check_output([*command, "--reference", "--coverage", "--output=json",
                                   f"--sessions={sessions}"], timeout=70)
    reports = json.loads(raw)
    if sorted(r["device"]["target"] for r in reports) != sorted(native + references):
        raise RuntimeError("unexpected target list")
    if any(r["sessions"] != sessions for r in reports):
        raise RuntimeError("wrong session layout")
    if any(r["search"]["macs"] != 23_598 or any(t["macs"] != 15_470 for t in r["transforms"])
           for r in reports):
        raise RuntimeError("missing or incorrect product counts")
    result = summarize(reports)
    if (result["candidate_complete"] or result["missing_native"] != list(KINDS[len(native):])
            or result["three_tier_kinds"] or
            any(row["reference_tiers"] != ["medium"] for row in result["kinds"][2:])):
        raise RuntimeError(f"incorrect live coverage: {result}")
    task_ids = [call["task"] for r in reports for call in [*r["transforms"], r["search"]]]
    if len(task_ids) != len(set(task_ids)):
        raise RuntimeError("a receipt was reused between targets")
    print(f"distinct tasks: {len(task_ids)}, native kinds: {len(native)}, references: {len(references)}")
    for option in ("--sessions=3", "--elastic"):
        failure = subprocess.run([*command, "--coverage", option], capture_output=True, timeout=5)
        if failure.returncode != 2 or failure.stdout:
            raise RuntimeError("invalid coverage options should not start a pool")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("client", type=Path)
    parser.add_argument("--cuda", action="store_true")
    args = parser.parse_args()
    run([args.client, "pool"], args.cuda)
    live(args.client.resolve(), args.cuda)
