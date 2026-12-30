"""Run small, verified compute jobs on specified idle Agents."""

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys

from check_compute_provider import BOARDS, BUILTINS, check, check_reservation, identity, node_record, node_records, probe
from compute_coverage import TIERS, summarize, table, validate
from compute_demo import install_stop_handler
from compute_fairness import add_options, run_pair, table_header, table_row, validate_options
from compute_sdk import load_sdk


def settings_for(args, node_id, record):
    node = record["node"]
    check(node.get("compute_sessions_only") is True and len(node["compute_resources"]) == 1,
          "expected one dedicated compute Agent")
    check(record["health"] == "NODE_HEALTH_HEALTHY" and node.get("accepts_tasks")
          and not record.get("compute_drain_requested"), "node is not accepting compute sessions")
    device, = node["compute_resources"]
    labels = device["labels"]
    check(labels.get("drex.compute.node") == node_id, "update this Agent to enable node selection")
    check(device["kind"].startswith("COMPUTE_KIND_") and device["tier"].startswith("COMPUTE_TIER_"),
          "unexpected kind or tier prefix")
    kind = device["kind"][len("COMPUTE_KIND_"):].lower()
    tier = device["tier"][len("COMPUTE_TIER_"):].lower()
    check(kind in (*BUILTINS, *BOARDS) and tier in TIERS, "unsupported compute kind or tier")
    name = "sim-" + kind if labels.get("simulated") == "true" else kind
    check(not args.device or args.device == name, "unexpected compute target")
    shared = int(device["capacity"]["compute_units"]) > 1
    check(not args.fairness or shared, "fairness requires at least two session slots")
    return argparse.Namespace(device=name, tier=tier, sessions=2 if shared else 1, ordinal=None,
                              provider=labels.get("drex.provider") == "native-v1",
                              expect_uid=args.expect_uid, expect_model=args.expect_model)


def run(args, client):
    records = node_records(client, args.nodes)
    reports = []
    structured = args.output == "json" or (args.output == "auto" and not sys.stdout.isatty())
    try:
        # Do not start on the first node if a later selection already
        # fails the inventory, identity or idle checks.
        for node_id in args.nodes:
            record = records[node_id]
            identity(settings_for(args, node_id, record), record)
            check_reservation(record, 0)
        for node_id in args.nodes:
            initial = records[node_id]
            current = node_record(client, node_id) if reports else initial
            check(current["agent_instance_id"] == initial["agent_instance_id"] and current["node"] == initial["node"],
                  "Agent changed after initial checks")
            settings = settings_for(args, node_id, current)
            if args.fairness:
                check_reservation(current, 0)
                if not structured:
                    print(f"Node {ascii(node_id)}  |  {settings.tier}", flush=True)
                    table_header([settings.device])
                rows = list(run_pair(load_sdk().Linear, client, args.controller_address, settings.device,
                                     args.seconds or 3, args.steps, args.uneven, node=node_id,
                                     provider=settings.provider))
                after = node_record(client, node_id)
                check(after["agent_instance_id"] == initial["agent_instance_id"] and after["node"] == initial["node"],
                      "Agent changed during measurement")
                check_reservation(after, 0)
                if not structured:
                    for row in rows:
                        table_row(row)
                reports.extend(rows)
                continue
            report = probe(settings, client, args.controller_address, node_id, current)
            report["node_id"] = node_id
            validate(report)
            reports.append(report)
    except (KeyError, RuntimeError, ValueError) as error:
        raise RuntimeError(f"{node_id}: {error}") from error
    return reports


def main():
    parser = argparse.ArgumentParser(prog="drex probe", description=__doc__, allow_abbrev=False)
    parser.add_argument("nodes", nargs="+", help="exact node IDs from drex nodes; no fallback")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--require-complete", action="store_true", help="exit 3 if candidate coverage has gaps")
    mode.add_argument("--fairness", action="store_true", help="run two competing sessions instead of coverage checks")
    add_options(parser)
    parser.add_argument("--controller_address", default=os.environ.get("DREX_CONTROLLER_ADDRESS") or "127.0.0.1:8070")
    parser.add_argument("--device", choices=(*BUILTINS, *BOARDS, *(f"sim-{kind}" for kind in BOARDS)),
                        help="require this target before running")
    parser.add_argument("--expect-model")
    parser.add_argument("--expect-uid")
    parser.add_argument("--output", choices=("auto", "table", "json"), default="auto")
    args = parser.parse_intermixed_args()
    validate_options(parser, args)
    if not args.controller_address or any(not 1 <= len(node.encode("utf-8")) <= 255 for node in args.nodes):
        parser.error("expected a controller and a node ID of 1..255 bytes")
    if len(set(args.nodes)) != len(args.nodes):
        parser.error("expected distinct node IDs")
    if args.expect_model == "" or args.expect_uid == "":
        parser.error("expected non-empty model and UID filters")
    client = [Path(__file__).resolve().parents[1] / "drex-client", f"--controller_address={args.controller_address}"]
    reports = run(args, client)
    if args.fairness:
        if args.output == "json" or (args.output == "auto" and not sys.stdout.isatty()):
            print(json.dumps(reports))
        else:
            print("Verified all batches and counters  |  all test sessions released")
        return
    coverage = summarize(reports)
    if args.output == "json" or (args.output == "auto" and not sys.stdout.isatty()):
        print(json.dumps(reports[0] if len(reports) == 1 else reports, indent=2))
    elif len(reports) > 1:
        for report in reports:
            device = report["device"]
            print(f'OK  {ascii(report["node_id"])}  {device["target"]}  {device["tier"]}  {device["mode"]}  released')
        table(coverage)
    else:
        single(reports[0])
    if args.require_complete and not coverage["candidate_complete"]:
        sys.exit(3)


def single(report):
    info = report["device"]
    print(f'{ascii(report["node_id"])}  {info["target"]}  {info["tier"]}  {info["mode"]}  {info["model"]}')
    share = "60:40 -> 25:75" if report["sessions"] == 2 else "single session"
    calls = [*report["transforms"], report["search"]]
    service_us = sum(call["compute_ns"] for call in calls) / 1000
    print(f'OK  transform ({share})  top-2 search  released')
    print(f'Compute: {service_us:.2f} us total ({report["search"]["timer"]}, excludes transfers)')


if __name__ == "__main__":
    install_stop_handler()
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, ValueError, KeyError, RuntimeError, TimeoutError, subprocess.SubprocessError) as error:
        sys.exit(f"drex probe: {ascii(str(error))}")
