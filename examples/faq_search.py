#!/usr/bin/env python3
"""Retrieve a local FAQ entry with one resident DReX cosine index."""

import argparse
from collections import Counter
import math
import re
import sys
import unicodedata

from drex import ComputeError, VectorIndex


# Titles, answers and query strings stay in this process. Replace the rows
# with application records, or feed existing model embeddings to VectorIndex.
FAQ = [
    ("list device nodes, free compute and pool capacity", "drex nodes"),
    ("show task state, completed batches and compute time", "drex status TASK_ID"),
    ("follow task progress until it finishes", "drex watch TASK_ID"),
    ("adjust the weight or share of a running session", "drex share TASK_ID WEIGHT"),
    ("cancel or stop a running task and release its compute", "drex cancel TASK_ID"),
    ("start a local GPU compute pool on a CUDA device", "drex pool --cuda"),
    ("demonstrate six device kinds, vector search, queueing and reuse", "drex pool --cuda --reference --demo"),
    ("demonstrate GPU scheduling throughput with CUDA Event timing", "drex demo --cuda"),
]


def terms(text):
    # Split CJK runs, which have no spaces, into overlapping character pairs.
    for word in re.findall(r"[a-z0-9_]+|[\u4e00-\u9fff]+", unicodedata.normalize("NFKC", text).lower()):
        if word.isascii() or len(word) == 1:
            yield word
        else:
            for i in range(len(word) - 1):
                yield word[i:i + 2]


def answer(questions, device, records=FAQ, **options):
    """Create TF-IDF vectors locally and return the best matching local record."""
    frequency = Counter(term for title, _ in records for term in set(terms(title)))
    vocabulary = {term: 1 + math.log((len(records) + 1) / (frequency[term] + 1))
                  for term in sorted(frequency)}

    def encode(text):
        counts = Counter(terms(text))
        return [counts[token] * weight for token, weight in vocabulary.items()]

    bank = [value for title, _ in records for value in encode(title)]
    with VectorIndex(device, bank, dimensions=len(vocabulary), **options) as index:
        for question in questions:
            query = encode(question)
            if not any(query):
                yield None
                continue
            best = index.search(query)[0]
            yield records[best["index"]][1], best["score"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--device", default="cpu")
    parser.add_argument("questions", nargs="*", help="one query per argument, or read lines from stdin")
    args = parser.parse_args()
    if args.device.startswith("sim-"):
        print(f"{args.device}: CPU reference", file=sys.stderr)
    for result in answer(args.questions or sys.stdin, args.device, renew_seconds=30):
        print(f"{result[0]}  (cosine {result[1]:.3f})" if result else "no matching term", flush=True)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ComputeError, ValueError) as error:
        sys.exit(f"faq_search: {error}")
