#!/usr/bin/env python3
"""Start a private loopback compute pool, optionally check it and exit."""

import argparse
from contextlib import ExitStack, contextmanager
import json
from pathlib import Path
import re
import subprocess
import sys
import time

from compute_demo import endpoint, install_stop_handler, service
from compute_fairness import add_options, measure, validate_options
from compute_scenario import demonstrate
from share_demo import default_build


def check_target(client, device, sessions):
    # Two transforms with different inputs but a single resident matrix.
    # 65 rows force a partial last slice on a shared Agent.
    rows = 65
    batch = [list(range(rows)), list(reversed(range(rows)))]
    inputs = "2 -1 0 1 0 3\n" + "".join(f"{i} 1\n" for block in batch for i in block)
    expected = [str(x) for block in batch for i in block for x in (2 * i + 1, -i, 3)]
    share = 50 if sessions > 1 else 100
    command = [*client, "apply", device, str(rows), "2", "3", f"--weight={share}", "--timings"]
    result = subprocess.run(command, input=inputs, capture_output=True, text=True, timeout=15)
    if result.returncode or result.stdout.split() != expected:
        raise RuntimeError(f"{device}: incorrect matrix output or client failure: {result.stderr}")
    match = re.search(r"task=(\S+) node=(\S+) ", result.stderr)
    if not match or match[2] != f"local-{device}" or "calls_per_batch=1\n" not in result.stderr:
        raise RuntimeError(f"{device}: unexpected placement")
    status = json.loads(subprocess.check_output(
        [*client, "status", match[1], "--output=json"], text=True, timeout=5))
    if status["state"] != "TASK_STATE_SUCCEEDED" or "allocation" in status:
        raise RuntimeError(f"{device}: unreleased session")
    simulated = device.startswith("sim-")
    if simulated != ("simulation: CPU reference:" in result.stderr):
        raise RuntimeError(f"{device}: unexpected simulation mode")
    timer = "cuda-event" if device == "gpu" else "host"
    slices = 3 if sessions > 1 else 1
    if len(re.findall(rf"timer={timer} slices={slices} compute_ns=[1-9]\d*", result.stderr)) != 2:
        raise RuntimeError(f"{device}: incorrect slice timing: {result.stderr}")
    mode = "CPU reference" if simulated else "hardware"
    print(f"{device:<10} {mode:<15} {timer:<12} 2 batches verified, released", flush=True)


@contextmanager
def local_pool(build, devices, sessions, *, providers=None, operators=None, direct=True):
    installed = (build / "drex-controller").is_file()
    controller = build / ("drex-controller" if installed else "controller/drex-controller")
    agent = build / ("drex-compute-agent" if installed else "compute/drex-compute-agent")
    address = endpoint()
    target = f"--controller_address={address}"
    client = [build / ("drex-client" if installed else "client/drex-client"), target]
    with ExitStack() as stack:
        processes = [stack.enter_context(service(
            [controller, f"--listen_address={address}"], b"server.started"))]
        for device in devices:
            listen = endpoint()
            command = [agent, target, f"--device={device}", f"--node_id=local-{device}",
                       f"--listen_address={listen}", f"--max_sessions={sessions}"]
            if direct:
                command.append(f"--direct_address={listen}")
            if providers and device in providers:
                command.append(f"--provider={providers[device]}")
            if operators:
                command.append(f"--operators={operators}")
            processes.append(stack.enter_context(service(command, b"compute.ready")))
        yield client, address, processes


def coverage(client, address, devices, sessions, output, providers=None):
    from check_compute_provider import probe
    from compute_coverage import summarize, table

    reports = []
    for device in devices:
        options = argparse.Namespace(device=device, tier="medium", sessions=sessions,
                                     provider=(providers or {}).get(device), ordinal=0,
                                     expect_uid=None, expect_model=None)
        reports.append(probe(options, client, address, f"local-{device}"))
    result = summarize(reports)
    if output == "json":
        print(json.dumps(reports, indent=2))
    else:
        table(result)


def module_directory(build):
    return build if (build / "drex-controller").is_file() else build / "compute"


def run(args):
    devices = ["cpu"]
    providers = {}
    operators = (module_directory(args.build) / "drex-operators.so").resolve(strict=True) if args.operators else None
    if args.u55c_sim or args.u55c:
        target = "sim-fpga" if args.u55c_sim else "fpga"
        module = "drex-u55c-csim.so" if args.u55c_sim else "drex-u55c.so"
        path = (module_directory(args.build) / module).resolve(strict=True)
        providers[target] = path
        devices.append(target)
        if args.output != "json":
            print(f"{target}: " + ("HLS C simulation on CPU" if args.u55c_sim else "U55C hardware requested"),
                  flush=True)
    if args.cuda:
        devices.append("gpu")
    if args.reference:
        if not providers:
            devices.append("sim-fpga")
        devices.extend(["sim-npu", "sim-dpu", "sim-asic"])
    with local_pool(args.build, devices, args.sessions, providers=providers,
                    operators=operators, direct=not args.relay) as (client, address, processes):
        if args.fairness:
            measure(client, address, devices, args.seconds or 3, args.uneven, args.output or "table",
                    steps=args.steps)
            return
        if args.coverage:
            coverage(client, address, devices, args.sessions, args.output, providers)
            return
        if args.elastic:
            from compute_elastic import demonstrate_elastic
            demonstrate_elastic(client, address, devices)
            return
        if args.demo:
            demonstrate(client, devices, share_device=next(iter(providers), None))
            return
        if args.check:
            for device in devices:
                check_target(client, device, args.sessions)
            return
        print(f"Private compute pool: {', '.join(devices)}  |  Ctrl+C to stop")
        print(f"export DREX_CONTROLLER_ADDRESS={address}", flush=True)
        while all(p.poll() is None for p in processes):
            time.sleep(0.5)
        raise RuntimeError("a local service exited")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(prog="drex pool", description=__doc__)
    parser.add_argument("--cuda", action="store_true", help="add the first visible CUDA GPU")
    board = parser.add_mutually_exclusive_group()
    board.add_argument("--u55c-sim", action="store_true", help="run the U55C HLS kernel in software (no XRT)")
    board.add_argument("--u55c", action="store_true", help="attach to the already loaded DReX U55C kernel")
    parser.add_argument("--reference", action="store_true", help="add missing reference kinds: FPGA, NPU, DPU, ASIC")
    parser.add_argument("--operators", action="store_true",
                        help="also offer the bundled operators on every device (see drex operators)")
    parser.add_argument("--relay", action="store_true",
                        help="send all data through the Controller instead of directly to the Agents")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true", help="verify each device then exit")
    mode.add_argument("--coverage", action="store_true", help="probe models, transforms, search and release; report gaps")
    mode.add_argument("--demo", action="store_true", help="verify resident searches, live sharing and reuse")
    mode.add_argument("--elastic", action="store_true", help="grow and drain a pool during a verified batch job")
    mode.add_argument("--fairness", action="store_true", help="compare service, batches and MAC/s across two live weights")
    add_options(parser)
    parser.add_argument("--output", choices=("table", "json"), help="coverage or fairness report format")
    parser.add_argument("--sessions", type=int, choices=range(1, 9), default=2)
    parser.add_argument("--build", type=Path, default=default_build(), help=argparse.SUPPRESS)
    args = parser.parse_args()
    try:
        install_stop_handler()
        if args.coverage and args.sessions > 2:
            parser.error("--coverage requires --sessions=1 or 2")
        if args.output and not (args.coverage or args.fairness):
            parser.error("--output requires --coverage or --fairness")
        if args.fairness and args.sessions != 2:
            parser.error("--fairness requires --sessions=2")
        validate_options(parser, args)
        if args.demo and args.sessions < 2:
            parser.error("--demo requires at least 2 sessions")
        if args.elastic and not (args.cuda or args.reference or args.u55c_sim or args.u55c):
            parser.error("--elastic needs another target; add --cuda, --u55c-sim, --u55c or --reference")
        run(args)
    except KeyboardInterrupt:
        if args.coverage or args.fairness:
            sys.exit(130)
    except (OSError, RuntimeError, ValueError, KeyError, subprocess.SubprocessError) as error:
        sys.exit(f"drex pool: {error}")
