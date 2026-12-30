"""Read selected local CSV columns as validated FP32 rows."""

from array import array
from collections import deque
import csv
import shlex
import sys
import threading
import time


def add_compute_options(parser):
    parser.add_argument("--controller_address", help="Controller host:port (default: DREX_CONTROLLER_ADDRESS)")
    parser.add_argument("--weight", type=int, default=100, help="scheduling share per worker, 1..100")
    parser.add_argument("--priority", type=int, default=0, help="admission priority, 0..9")
    parser.add_argument("--min_tier", choices=("low", "medium", "high"), help="minimum device tier")
    parser.add_argument("--progress", action="store_true", help="report task IDs and completed rows on stderr")
    parser.add_argument("--idle_only", action="store_true", help="with --try_now or auto, require idle devices")
    wait = parser.add_mutually_exclusive_group()
    wait.add_argument("--try_now", action="store_true", help="exit 6 if a required worker is unavailable")
    wait.add_argument("--queue_seconds", type=int, default=0, help="admission wait limit, 1..300 seconds")


def session_options(args, executable):
    progress = Progress(args.controller_address) if args.progress else None
    return dict(controller=args.controller_address, executable=executable, min_tier=args.min_tier,
                priority=args.priority, weight=args.weight, renew_seconds=30,
                try_now=args.try_now, idle_only=args.idle_only, queue_seconds=args.queue_seconds,
                progress=progress, on_task=progress.announce if progress else None)


class Progress:
    """One line per participating session, then at most one update per second."""

    def __init__(self, controller):
        self.lock = threading.Lock()
        self.service = {}
        self.next_update = 0.0
        self.controller = [f"--controller_address={controller}"] if controller else []

    def announce(self, task_id):
        command = shlex.join(["drex", "watch", task_id, *self.controller])
        # Shards can be admitted concurrently from different threads.
        with self.lock:
            print(f"submitted  |  {command}", file=sys.stderr, flush=True)

    def __call__(self, completed, workers):
        for worker in workers:
            key = worker.device, worker.timer
            calls, ns = self.service.get(key, (0, 0))
            ns = None if ns is None or worker.compute_ns is None else ns + worker.compute_ns
            self.service[key] = calls + 1, ns
        now = time.monotonic()
        if now >= self.next_update:
            with self.lock:
                print(f"completed rows: {completed}", file=sys.stderr, flush=True)
            self.next_update = now + 1.0

    def finish(self, completed):
        for (device, timer), (calls, ns) in self.service.items():
            time_label = "unavailable" if ns is None else f"{ns / 1e6:.3f} ms {timer}"
            print(f"{device}  |  batches: {calls}  |  service: {time_label}", file=sys.stderr)
        print(f"total rows: {completed}", file=sys.stderr, flush=True)


def run(main, program, executable="drex"):
    from drex import ComputeError, NoCapacity

    try:
        main(program, executable)
    except NoCapacity as error:
        print(f"{program}: {error}", file=sys.stderr)
        sys.exit(6)
    except (ComputeError, OSError, ValueError, OverflowError, csv.Error) as error:
        sys.exit(f"{program}: {error}")
    except KeyboardInterrupt:
        sys.exit(130)


def ranked_rows(sink, header, bank, lookup, queries, devices, *, width, k, batch, split, metric, progress, **options):
    """Rank a resident bank and map integer hits back to local labels."""
    from drex import ShardedVectorIndex, VectorIndex

    layout = dict(dimensions=width, k=k, query_batch=batch, metric=metric, **options)
    if len(devices) == 1:
        if split is not None:
            raise ValueError("--split requires multiple devices")
        index = VectorIndex(devices[0], bank, **layout)
        shards = (index,)
    else:
        index = ShardedVectorIndex(devices, bank, shard_weights=split, **layout)
        shards = index.shards

    pending_ids = deque()

    def stream():
        for name, row in queries:
            pending_ids.append(name)
            yield row

    writer = csv.writer(sink, lineterminator="\n")
    writer.writerow(header)
    completed = 0
    with index:
        for completed, hits in enumerate(index.search_many(stream()), 1):
            query_id = pending_ids.popleft()
            for rank, hit in enumerate(hits, 1):
                writer.writerow((query_id, rank, lookup[hit["index"]], hit["score"]))
            if sink is sys.stdout and completed % batch == 0:
                sink.flush()
            if progress and (completed - 1) % batch == 0:
                progress(completed, shards)
    if progress:
        progress.finish(completed)
    return [shard.task_id for shard in shards if shard.task_id]


def number(value):
    return type(value) in (int, float) and abs(value) <= 3.4028234663852886e38


def read_table(source, features, id_column=None):
    reader = csv.reader(source, strict=True)
    header = next(reader, [])
    if header:
        if header[0].startswith("\ufeff"):
            header[0] = header[0][1:]
    columns = {name: i for i, name in enumerate(header)}
    if not header or len(columns) != len(header):
        raise ValueError("expected a CSV header with unique names")
    if not all(name in columns for name in features):
        raise ValueError("CSV header is missing a required feature")
    indices = [columns[name] for name in features]
    if id_column is not None and (id_column not in columns or id_column in features):
        raise ValueError("expected an ID column separate from features")
    id_index = columns.get(id_column)

    def records():
        for row in reader:
            if len(row) != len(header):
                raise ValueError(f"line {reader.line_num}: wrong number of columns")
            try:
                values = [float(row[i]) for i in indices]
            except ValueError:
                raise ValueError(f"line {reader.line_num}: non-numeric feature") from None
            if not all(map(number, values)):
                raise ValueError(f"line {reader.line_num}: feature outside finite FP32 range")
            yield reader.line_num, (row[id_index] if id_index is not None else None), array("f", values)

    return records()
