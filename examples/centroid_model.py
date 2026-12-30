#!/usr/bin/env python3
"""Fit a nearest-centroid classifier locally; pipe labeled CSV in and receive DReX model JSON."""

import argparse
import csv
import json
import math
import sys

from compute_table import number, read_table


def train(source, features, label):
    """Keep one running sum and count per class; never retain training rows."""
    if not 1 <= len(features) <= 512 or len(set(features)) != len(features) or not all(f.strip() for f in features):
        raise ValueError("expected 1..512 distinct, non-empty feature names")
    if not label.strip() or label in features:
        raise ValueError("choose a label column separate from the features")
    sums = {}
    counts = {}
    for line, name, values in read_table(source, features, label):
        if not name.strip() or len(name) > 1024:
            raise ValueError(f"line {line}: expected a label with 1..1024 characters")
        if name not in sums:
            if len(sums) == 512:
                raise ValueError("expected at most 512 classes")
            sums[name] = [0.0] * len(features)
            counts[name] = 0
        counts[name] += 1
        total = sums[name]
        for index, value in enumerate(values):
            total[index] += value
    if len(sums) < 2:
        raise ValueError("expected at least two classes")

    # Maximizing 2*x.c - c.c is equivalent to minimizing squared distance
    # to c. The dropped x.x term is identical for every class.
    centers = [[x / counts[name] for x in total] for name, total in sums.items()]
    bias = [-math.fsum(v * v for v in row) for row in centers]
    if not all(map(number, bias)):
        raise ValueError("class norms exceed FP32; rescale training and query features")
    return dict(features=features, outputs=list(sums), bias=bias,
                weights=[[2 * v for v in column] for column in zip(*centers)])


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--label", required=True, help="column containing the class name")
    parser.add_argument("--features", nargs="+", required=True, help="numeric columns shared with query rows")
    args = parser.parse_args()
    try:
        model = train(sys.stdin, args.features, args.label)
        print(json.dumps(model, ensure_ascii=False, allow_nan=False))
    except (csv.Error, ValueError, OSError) as error:
        sys.exit(f"centroid_model: {error}")


if __name__ == "__main__":
    main()
