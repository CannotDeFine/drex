#!/usr/bin/env python3
"""Apply a local linear model to CSV rows using a DReX compute pool."""

import argparse
from array import array
from collections import deque
import csv
import json
import math
import sys

from drex import ComputeError, LinearPool, ShardedLinear, max_index_rows
from compute_table import add_compute_options, number, ranked_rows, read_table, run, session_options


def names(items, label, maximum):
    if (not isinstance(items, list) or not 1 <= len(items) <= maximum
            or not all(isinstance(x, str) and x.strip() for x in items)
            or len(set(items)) != len(items)):
        raise ValueError(f"{label}: expected 1..{maximum} unique non-empty names")
    return items


def predict(model, source, sink, devices, *, batch=None, id_column=None, burst=(), scale_after=0.5,
            progress=None, shard=False, split=None, top=None, **options):
    """Keep IDs and labels local. Only top-k uploads bias coefficients."""
    if not isinstance(model, dict) or set(model) - {"features", "outputs", "weights", "bias"}:
        raise ValueError("expected features, outputs, weights and optionally bias")
    if batch is None:
        batch = 32 if top is not None else 128
    if (shard or top is not None) and burst:
        raise ValueError("--shard and --top require fixed workers and cannot use --burst")
    if shard and len(devices) < 2:
        raise ValueError("--shard requires multiple devices")
    if split is not None and top is None:
        if not shard:
            raise ValueError("--split requires --shard")
        options["shard_weights"] = split
    maximum = 3072 if shard else 512
    features = names(model.get("features"), "features", 4096 if top is not None else maximum)
    if top is not None:
        maximum = len(devices) * max_index_rows(len(features), query_batch=batch)
    outputs = names(model.get("outputs"), "outputs", maximum)
    matrix = model.get("weights")
    bias = model.get("bias", [0] * len(outputs))

    def valid(row):
        return isinstance(row, list) and len(row) == len(outputs) and all(map(number, row))

    if not isinstance(matrix, list) or len(matrix) != len(features) or not all(map(valid, matrix)):
        raise ValueError("weights: expected one finite FP32 row per feature, one column per output")
    if not valid(bias):
        raise ValueError("bias: expected one finite FP32 value per output")
    if id_column in (outputs if top is None else ("rank", "output", "score")):
        raise ValueError("expected an ID column separate from outputs")
    records = read_table(source, features, id_column)
    if top is not None:
        # Score each output as a candidate, including bias before top-k.
        # Output names stay local; no dense output matrix crosses the relay.
        offset = any(bias)
        width = len(features) + offset
        if len(outputs) > len(devices) * max_index_rows(width, query_batch=batch):
            raise ValueError("model with bias exceeds ranking capacity")
        columns = matrix + [bias] if offset else matrix
        bank = array("f", (x for column in zip(*columns) for x in column))

        def queries():
            for i, (_, identifier, row) in enumerate(records, 1):
                if offset:
                    row.append(1)
                yield i if identifier is None else identifier, row

        return ranked_rows(sink, (id_column or "row", "rank", "output", "score"), bank, outputs,
                           queries(), devices, width=width, k=top, batch=batch, split=split,
                           metric="dot", progress=progress, **options)

    ids = deque()

    def rows():
        for _, identifier, values in records:
            if identifier is not None:
                ids.append(identifier)
            yield values

    writer = csv.writer(sink, lineterminator="\n")
    weights = (x for row in matrix for x in row)
    used = {}
    completed = 0
    backend = ShardedLinear if shard else LinearPool
    with backend(devices, weights, inputs=len(features), outputs=len(outputs), rows=batch, **options) as pool:
        writer.writerow(([id_column] if id_column is not None else []) + outputs)
        schedule = {} if shard else dict(burst=burst, scale_after=scale_after, cooperative=bool(burst))
        results = pool.map_rows(rows(), **schedule)
        for completed, result in enumerate(results, 1):
            scores = [value + offset for value, offset in zip(result, bias)]
            if not all(map(math.isfinite, scores)):
                raise ComputeError("non-finite model output")
            writer.writerow(([ids.popleft()] if id_column is not None else []) + scores)
            if sink is sys.stdout and completed % batch == 0:
                sink.flush()
            if (completed - 1) % batch == 0:
                workers = pool.shards if shard else (pool.last_batch,)
                for worker in workers:
                    used[worker.task_id] = None
                if progress:
                    progress(completed, workers)
    if progress:
        progress.finish(completed)
    return list(used)


def main(program, executable):
    parser = argparse.ArgumentParser(prog=program, description=__doc__, allow_abbrev=False)
    add_compute_options(parser)
    parser.add_argument("model", help="local JSON coefficients")
    parser.add_argument("--shard", action="store_true", help="split the model over 2..6 required workers")
    parser.add_argument("-k", "--top", type=int, help="rank 1..64 outputs per row on Agents (includes uploading bias)")
    parser.add_argument("--split", help="relative model sizes with --shard or --top, e.g. 1:3 in device order")
    parser.add_argument("--device", action="append", help="DEVICE, DEVICE@NODE or auto per worker (default: cpu)")
    parser.add_argument("--burst", action="append", default=[],
                        help="borrow a named worker (repeatable) or use auto to discover idle native devices")
    parser.add_argument("--scale-after", type=float, default=0.5, help="seconds of waiting before borrowing (0: eager)")
    parser.add_argument("--batch", type=int, help="rows per block, 1..512 (default 128); --top: 1..32 (default 32)")
    parser.add_argument("--id", dest="id_column", help="preserve this CSV column locally")
    args = parser.parse_args()
    if "auto" in args.burst and len(args.burst) > 1:
        parser.error("--burst auto cannot be combined with any other --burst")
    split = None if args.split is None else [int(w) for w in args.split.split(":")]
    with open(args.model, encoding="utf-8") as file:
        model = json.load(file)
    devices = args.device or ["cpu"]
    for name in devices + args.burst:
        if name.startswith("sim-"):
            print(f"{name.partition('@')[0]}: CPU reference", file=sys.stderr)
    ids = predict(model, sys.stdin, sys.stdout, devices, batch=args.batch, id_column=args.id_column, shard=args.shard,
                  burst="auto" if args.burst == ["auto"] else args.burst, scale_after=args.scale_after,
                  split=split, top=args.top, **session_options(args, executable))
    print(f"tasks: {' '.join(ids) or 'none'}", file=sys.stderr)


if __name__ == "__main__":
    run(main, "batch_predict.py")
