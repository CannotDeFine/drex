#!/usr/bin/env python3
"""Exercise one trusted compute provider in a private loopback pool; emit JSON."""

import argparse
from array import array
from contextlib import ExitStack
import json
from pathlib import Path
import subprocess
import sys

from compute_demo import endpoint_pair, install_stop_handler, service
from compute_scenario import request
from compute_sdk import load_sdk
from share_demo import default_build

sdk = load_sdk()
BOARDS = ("fpga", "npu", "dpu", "asic")
BUILTINS = ("cpu", "gpu")


def check(condition, reason):
    if not condition:
        raise RuntimeError(reason)


def node_record(client, node_id):
    return node_records(client, [node_id])[node_id]


def node_records(client, node_ids):
    wanted = set(node_ids)
    records = {}
    token = ""
    seen = set()
    while token not in seen:
        seen.add(token)
        page = request(client, "nodes", "--page_size=64", f"--page_token={token}")
        for record in page.get("nodes", []):
            name = record["node"]["node_id"]
            if name in wanted:
                records[name] = record
        if len(records) == len(wanted):
            return records
        token = page.get("next_page_token", "")
        if not token:
            missing = sorted(wanted.difference(records))
            raise RuntimeError(f"no such node: {missing[0]}; check drex nodes")
    raise RuntimeError("repeated node page token")


def identity(options, record):
    device, = record["node"]["compute_resources"]
    labels = device["labels"]
    reference = options.device.startswith("sim-")
    name = options.device[4:] if reference else options.device
    check(device["kind"] == f"COMPUTE_KIND_{name.upper()}" and
          device["tier"] == f"COMPUTE_TIER_{options.tier.upper()}", "wrong device kind or tier")
    check(labels["simulated"] == str(reference).lower() and
          labels["hardware_backed"] == str(not reference).lower(), "wrong backend mode")
    result = dict(target=options.device, tier=options.tier, model=device["model"],
                  mode="reference" if reference else "builtin", resource_id=device["resource_id"])
    if device.get("vendor"):
        result["vendor"] = device["vendor"]
    if labels.get("architecture"):
        result["architecture"] = labels["architecture"]
    if options.provider:
        check(labels["drex.provider"] == "native-v1", "expected provider v1")
        result.update(vendor=device["vendor"], uid=labels["drex.device.uid"])
        if not reference:
            result["mode"] = "provider-declared-hardware"
    elif options.device == "gpu":
        result["uid"] = labels["uuid"]
    if "uid" in result and options.ordinal is not None:
        result["ordinal"] = options.ordinal
    if options.expect_uid:
        check(result.get("uid") == options.expect_uid, "unexpected device UID")
    if options.expect_model:
        check(result["model"] == options.expect_model, "unexpected model")
    return result


def verify_record(stream, batches, slices, sent, node, macs):
    task = stream.status()
    check(task["state"] == "TASK_STATE_SUCCEEDED" and "allocation" not in task, "session was not released")
    check(task["placement"]["node_id"] == node, "unexpected placement")
    stats = task["compute_progress"]
    check(int(stats["completed_batches"]) == batches and int(stats["slices"]) == slices
          and int(stats["input_bytes"]) == sent, "incorrect progress counters")
    check(stats["timer"] == stream.timer and int(stats["compute_ns"]) > 0, "inconsistent timing")
    receipt = dict(task=stream.task_id, timer=stream.timer, compute_ns=int(stats["compute_ns"]),
                   batches=batches, slices=slices, input_bytes=sent)
    if "macs" in stats:
        check(int(stats["macs"]) == macs, "incorrect logical work count")
        receipt["macs"] = macs
    return receipt


def check_reservation(record, count):
    device, = record["node"]["compute_resources"]
    slot, = record["compute_reservations"]
    usage = slot.get("reserved", {})
    check(slot["resource_id"] == device["resource_id"] and int(usage.get("compute_units", 0)) == count
          and int(usage.get("utilization_percent", 0)) == (100 if count else 0),
          "probe requires an idle node" if count == 0 else "unexpected live reservations on the selected node")


def transforms(options, client, api):
    rows, inner, columns = 65, 17, 7
    cases = []
    with ExitStack() as stack:
        for i in range(options.sessions):
            weights = [(j * 5 + i) % 11 - 5 for j in range(inner * columns)]
            model = stack.enter_context(sdk.Linear(
                options.device, weights, inputs=inner, outputs=columns, rows=rows,
                weight=100 if options.sessions == 1 else (60, 40)[i], idle_only=i == 0, **api))
            cases.append((model, weights))
        for turn in range(2):
            if turn and len(cases) == 2:
                cases[0][0].set_weight(25)
                cases[1][0].set_weight(75)
            for model, weights in cases:
                data = [(j + turn * 7) % 19 - 9 for j in range(rows * inner)]
                expected = [sum(data[r * inner + k] * weights[k * columns + c] for k in range(inner))
                            for r in range(rows) for c in range(columns)]
                check(model(data).tolist() == expected, "incorrect non-square or partial-row product")
            check_reservation(node_record(client, api["node"]), len(cases))
    slices = 6 if len(cases) == 2 else 2
    sent = 4 * (inner * columns + 2 * rows * inner)
    return [verify_record(stream, 2, slices, sent, api["node"], 2 * rows * inner * columns)
            for stream, _ in cases]


def ranking(options, api):
    width, rows = 513, 23
    data = array("f", [0]) * (width * rows)
    for row in range(rows):
        data[row * width + (row if row else width - 1)] = 1
    query = array("f", [0]) * width
    query[4], query[-1] = 3, 4
    with sdk.VectorIndex(options.device, data, dimensions=width, k=2, idle_only=True, **api) as index:
        for a, b in ((0, 4), (4, 0)):
            matches = index(query)
            check([m["index"] for m in matches] == [a, b] and
                  all(abs(m["score"] - score) <= 2e-5 for m, score in zip(matches, (0.8, 0.6))),
                  "incorrect multi-tile ranking")
            query[4], query[-1] = 4, 3
    return verify_record(index, 2, 4, 4 * width * (rows + 2), api["node"], 2 * rows * width)


def run(options):
    build = options.build.resolve()
    address, agent_address = endpoint_pair()
    target = f"--controller_address={address}"
    controller = [build / "controller/drex-controller", f"--listen_address={address}"]
    agent = [build / "compute/drex-compute-agent", target, f"--listen_address={agent_address}",
             "--node_id=probe", f"--device={options.device}", f"--max_sessions={options.sessions}",
             f"--ordinal={options.ordinal}", f"--tier={options.tier}"]
    if options.provider:
        agent.append(f"--provider={options.provider}")
    if options.expect_uid:
        agent.append(f"--expect_uid={options.expect_uid}")
    if options.expect_model:
        agent.append(f"--expect_model={options.expect_model}")
    client = [build / "client/drex", target]
    with service(controller, b"server.started"), service(agent, b"compute.ready"):
        return probe(options, client, address, "probe")


def probe(options, client, address, node_id, record=None):
    """Verify a single Agent even if other replicas of that kind are active."""
    record = record or node_record(client, node_id)
    api = dict(controller=address, executable=client[0], min_tier=options.tier,
               node=node_id, try_now=True)
    device = identity(options, record)
    check_reservation(record, 0)
    products = transforms(options, client, api)
    search = ranking(options, api)
    after = node_record(client, node_id)
    check(after["agent_instance_id"] == record["agent_instance_id"] and after["node"] == record["node"],
          "Agent was replaced or changed during probe")
    check_reservation(after, 0)
    timers = {item["timer"] for item in [*products, search]}
    allowed = {"cuda-event"} if options.device == "gpu" else {"host"}
    if options.provider:
        allowed.add("device-event")
    check(len(timers) == 1 and timers <= allowed, "unexpected timing source")
    return dict(schema="drex.compute.provider-check.v1", device=device, sessions=options.sessions,
                transforms=products, search=search, released=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("device", choices=(*BUILTINS, *BOARDS, *(f"sim-{kind}" for kind in BOARDS)))
    parser.add_argument("--build", type=Path, default=default_build())
    parser.add_argument("--provider", type=Path, help="absolute path to a trusted local provider v1 library")
    parser.add_argument("--ordinal", type=int, default=0)
    parser.add_argument("--tier", choices=("low", "medium", "high"), default="medium")
    parser.add_argument("--sessions", type=int, choices=(1, 2), default=2)
    parser.add_argument("--expect-model")
    parser.add_argument("--expect-uid")
    options = parser.parse_args()
    if options.device in BUILTINS:
        if options.provider or (options.device == "cpu" and options.ordinal):
            parser.error("built-ins do not use providers; only CUDA and board adapters accept an ordinal")
    elif options.device.startswith("sim-") and options.provider is None:
        if options.ordinal or options.expect_uid:
            parser.error("built-in reference devices have no UID or selectable ordinal")
    elif not options.provider or not options.provider.is_absolute() or not options.provider.is_file():
        parser.error("checking this target requires --provider with an absolute path to a trusted library")
    if not 0 <= options.ordinal <= 0xffffffff:
        parser.error("ordinal must be a uint32")
    print(json.dumps(run(options), indent=2))


if __name__ == "__main__":
    install_stop_handler()
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.SubprocessError) as error:
        sys.exit(f"provider check: {error}")
