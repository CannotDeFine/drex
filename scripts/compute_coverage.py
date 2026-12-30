#!/usr/bin/env python3
"""Summarize successful DReX provider probes, never treating references as hardware."""

import argparse
from collections import defaultdict
import json
from pathlib import Path
import sys


KINDS = ("cpu", "gpu", "fpga", "dpu", "npu", "asic")
TIERS = ("low", "medium", "high")


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def field(record, name):
    value = record.get(name)
    require(isinstance(value, str) and value.strip() and value.isprintable(), f"invalid {name}")
    return value.strip()


def check_call(item, slices, size, macs):
    require(isinstance(item, dict), "missing compute receipt")
    require(type(item.get("compute_ns")) is int and item["compute_ns"] > 0, "invalid compute duration")
    expected = {"batches": 2, "slices": slices, "input_bytes": size}
    if "macs" in item:
        expected["macs"] = macs
    require(all(type(item.get(key)) is int and item[key] == value for key, value in expected.items()),
            "unexpected verification workload")
    return field(item, "timer"), field(item, "task")


def validate(report):
    require(isinstance(report, dict) and report.get("schema") == "drex.compute.provider-check.v1",
            "expected drex.compute.provider-check.v1")
    require(report.get("released") is True, "probe did not confirm release")
    device = report.get("device")
    require(isinstance(device, dict), "invalid device")
    target = field(device, "target")
    kind = target[4:] if target.startswith("sim-") else target
    tier = field(device, "tier")
    require(kind in KINDS and tier in TIERS, "unsupported compute kind or tier")
    mode = field(device, "mode")
    reference = kind != target
    builtin = kind in ("cpu", "gpu")
    require(not (builtin and reference), "unexpected simulated CPU or GPU")
    expected = "reference" if reference else "builtin" if builtin else "provider-declared-hardware"
    require(mode == expected, "target and mode disagree")
    model = " ".join(field(device, "model").casefold().split())
    require(reference == model.startswith("cpu reference:"), "inconsistent reference model")
    resource = field(device, "resource_id")
    identity = None
    if kind == "cpu":
        require(resource == "cpu-0" and "uid" not in device, "unexpected CPU resource")
    elif reference and resource == f"{target}-0":
        require("uid" not in device, "built-in reference cannot have a physical identity")
    else:
        uid = field(device, "uid")
        require(resource == f"{target}:{uid}", "resource does not match its physical identity")
        if kind == "gpu":
            require(uid.startswith("GPU-") and len(uid) > 4, "unexpected GPU identifier")
            identity = (kind, "", uid.casefold())
        else:
            # Match the Controller's hardware key. Board identifiers are
            # opaque to DReX and only unique within a vendor and kind.
            identity = (kind, field(device, "vendor"), uid)
    count = report.get("sessions")
    products = report.get("transforms")
    require(type(count) is int and count in (1, 2) and isinstance(products, list)
            and len(products) == count, "missing transform sessions")
    calls = [check_call(item, 6 if count == 2 else 2, 9316, 2 * 65 * 17 * 7) for item in products]
    calls.append(check_call(report.get("search"), 4, 51300, 2 * 23 * 513))
    timers, tasks = zip(*calls)
    require(len(set(tasks)) == len(calls), "expected distinct session tasks")
    allowed = {"cuda-event"} if kind == "gpu" else {"host"} if builtin else {"device-event", "host"}
    require(len(set(timers)) == 1 and set(timers) <= allowed, "inconsistent timing")
    return kind, mode, tier, model, identity


def summarize(reports):
    references = defaultdict(set)
    models = defaultdict(lambda: defaultdict(set))
    identities = {}
    for number, report in enumerate(reports, 1):
        try:
            kind, mode, tier, model, identity = validate(report)
            if mode == "reference":
                references[kind].add(tier)
                continue
            if identity:
                previous = identities.setdefault(identity, (model, tier))
                require(previous == (model, tier), "device identity reused with a different model or tier")
            models[kind][model].add(tier)
        except ValueError as error:
            raise ValueError(f"probe {number}: {error}") from error
    rows = []
    for kind in KINDS:
        # A label change alone cannot demonstrate a distinct specification.
        known = {m: t for m, t in models[kind].items() if m not in ("unknown", kind, "unspecified")}
        assigned = {tier for levels in known.values() if len(levels) == 1 for tier in levels}
        rows.append(dict(kind=kind, source=("builtin" if kind in ("cpu", "gpu") else "provider")
                         if models[kind] else "missing",
                         distinct_models=len(known), ambiguous_models=sum(len(v) > 1 for v in known.values()),
                         candidate_tiers=[t for t in TIERS if t in assigned],
                         reference_tiers=[t for t in TIERS if t in references[kind]]))
    missing = [row["kind"] for row in rows if row["source"] == "missing"]
    three = [row["kind"] for row in rows if len(row["candidate_tiers"]) == len(TIERS)]
    return dict(schema="drex.compute.coverage.v1", kinds=rows, missing_native=missing,
                three_tier_kinds=three, candidate_complete=not missing and len(three) >= 3,
                scope="operator reports; no independent hardware verification or certification")


def table(result):
    def levels(values):
        return " ".join(t[0].upper() if t in values else "-" for t in TIERS)

    print("KIND    NATIVE       MODELS    TIERS    REFERENCE")
    for row in result["kinds"]:
        print(f'{row["kind"]:<8}{row["source"]:<13}{row["distinct_models"]:<10}'
              f'{levels(row["candidate_tiers"]):<9}{levels(row["reference_tiers"])}')
    print(f'Native candidates: {6-len(result["missing_native"])}/6; '
          f'three distinct tiers: {len(result["three_tier_kinds"])}/3 required')
    print("Not certified. Provider identity and tier are operator declarations.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("probes", nargs="*", type=Path, help="JSON probe documents (default: one JSON document on stdin)")
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--require-complete", action="store_true", help="exit 3 if candidate coverage has gaps")
    args = parser.parse_args()
    documents = [json.loads(path.read_text(encoding="utf-8")) for path in args.probes]
    if not documents:
        documents = [json.load(sys.stdin)]
    reports = [item for doc in documents for item in (doc if isinstance(doc, list) else [doc])]
    require(reports, "no probe reports")
    result = summarize(reports)
    if args.json:
        print(json.dumps(result, indent=2))
    else:
        table(result)
    if args.require_complete and not result["candidate_complete"]:
        sys.exit(3)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError) as error:
        sys.exit(f"compute coverage: {error}")
