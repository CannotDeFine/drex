#!/usr/bin/env python3
"""Rank a local CSV of vectors by cosine similarity or raw dot product."""

import argparse
from array import array
import csv
import sys

from compute_table import add_compute_options, ranked_rows, read_table, run, session_options
from drex import max_index_rows


def vectors(source, features, id_column, role, metric):
    try:
        for line, name, row in read_table(source, features, id_column):
            if not name.strip() or len(name) > 1024:
                raise ValueError(f"line {line}: expected a nonempty ID of at most 1024 characters")
            if metric == "cosine" and not any(row):
                raise ValueError(f"line {line}: cosine requires a nonzero FP32 vector")
            yield name, row
    except (ValueError, csv.Error) as error:
        raise ValueError(f"{role}: {error}") from None


def match(candidates, queries, sink, devices, features, *, id_column="id", k=1, batch=1, split=None,
          progress=None, metric="cosine", **options):
    """Return task IDs in shard order. Only the selected numeric columns leave this process."""
    if not 1 <= len(devices) <= 6:
        raise ValueError("expected one to six devices")
    if not features or len(set(features)) != len(features) or any(not name.strip() for name in features):
        raise ValueError("expected unique nonempty feature names")
    width = len(features)
    limit = len(devices) * max_index_rows(width, query_batch=batch)
    bank = array("f")
    lookup = []
    seen = set()
    for name, row in vectors(candidates, features, id_column, "candidates", metric):
        if len(lookup) >= limit:
            raise ValueError(f"candidate limit is {limit} for this batch size and device count")
        if name in seen:
            raise ValueError("candidate IDs must be unique")
        seen.add(name)
        lookup.append(name)
        bank.extend(row)
    if len(lookup) < len(devices):
        raise ValueError("expected at least one candidate per device")

    stream = vectors(queries, features, id_column, "queries", metric)
    return ranked_rows(sink, ("query_id", "rank", "candidate_id", metric), bank, lookup, stream, devices,
                       width=width, k=k, batch=batch, split=split, metric=metric, progress=progress, **options)


def main(program, executable):
    parser = argparse.ArgumentParser(prog=program, description=__doc__, allow_abbrev=False)
    add_compute_options(parser)
    parser.add_argument("candidates", help="local CSV file; query CSV comes from stdin")
    parser.add_argument("--features", nargs="+", required=True, help="numeric column names in both tables")
    parser.add_argument("--metric", choices=("cosine", "dot"), default="cosine", help="ranking score (default: cosine)")
    parser.add_argument("--id", default="id", help="local row identifier column (default: id)")
    parser.add_argument("--device", action="append", help="DEVICE, DEVICE@NODE or auto per shard (default: cpu)")
    parser.add_argument("--split", help="relative candidate counts, one positive integer per device, e.g. 1:3")
    parser.add_argument("-k", "--top", type=int, default=1, help="matches per query, 1..64")
    parser.add_argument("--batch", type=int, default=1, help="queries per session call, 1..32")
    args = parser.parse_args()
    devices = args.device or ["cpu"]
    split = None if args.split is None else [int(w) for w in args.split.split(":")]
    for name in devices:
        if name.startswith("sim-"):
            print(f"{name.partition('@')[0]}: CPU reference", file=sys.stderr)
    with open(args.candidates, encoding="utf-8-sig", newline="") as candidates:
        tasks = match(candidates, sys.stdin, sys.stdout, devices, args.features, id_column=args.id,
                      k=args.top, batch=args.batch, split=split, metric=args.metric, **session_options(args, executable))
    print(f"tasks: {' '.join(tasks) or 'none'}", file=sys.stderr)


if __name__ == "__main__":
    run(main, "nearest_rows.py")
