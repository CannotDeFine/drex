"""Verify the interactive A/B accounting without timing thresholds."""

import json
import subprocess
import sys


def run(client, *options):
    command = [client, "pool", *options]
    for invalid in (["--uneven"], ["--fairness", "--steps=3", "--uneven"],
                    ["--fairness", "--seconds=nan"], ["--fairness", "--sessions=1"]):
        result = subprocess.run([*command, *invalid], capture_output=True, timeout=5)
        if result.returncode != 2 or result.stdout:
            raise RuntimeError(f"should not have started a pool: {result}")
    reports = json.loads(subprocess.check_output([
        *command, "--fairness", "--seconds=0.1", "--uneven", "--steps=2", "--output=json"], timeout=80))
    devices = ["cpu", "gpu"] if "--cuda" in options else ["cpu"]
    if [r["device"] for r in reports] != [device for device in devices for _ in range(2)]:
        raise RuntimeError("unexpected targets")
    for first, second in zip(reports[::2], reports[1::2]):
        if first["weights"] != [50, 25] or second["weights"] != [75, 25]:
            raise RuntimeError("missing weight change")
        ids = [s["task_id"] for s in first["streams"]]
        if len(set(ids)) != 2 or [s["task_id"] for s in second["streams"]] != ids:
            raise RuntimeError("weight update replaced a session")
        for report in (first, second):
            a, b = report["streams"]
            if [a["steps"], b["steps"]] != [2, 1]:
                raise RuntimeError("incorrect relative costs")
            coverage = (a["contended_ns"] + b["contended_ns"]) / (a["compute_ns"] + b["compute_ns"])
            if report["competing_fraction"] != coverage or not 0 <= coverage <= 1:
                raise RuntimeError("incorrect fraction of service with both ready")
            for stream in (a, b):
                macs = 512 ** 3 * stream["completed_batches"] * stream["steps"]
                if stream["macs"] != macs or stream["gmac_s"] != macs / stream["elapsed_ns"]:
                    raise RuntimeError("incorrect MAC count or rate")
            rates = a["batches_s"] / b["batches_s"]
            if report["throughput_ratio"] != round(rates, 4) or report["mac_rate_ratio"] != round(2 * rates, 4):
                raise RuntimeError("batch and work ratios do not reflect different costs")


if __name__ == "__main__":
    run(*sys.argv[1:])
