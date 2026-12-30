"""Run and verify an expanding numerical job on an isolated pool."""

from array import array
from concurrent.futures import ThreadPoolExecutor
import time

from compute_scenario import request
from compute_sdk import load_sdk


def request_search(thread, index_type, device, client, address):
    width, row = 128, 37
    bank = array("f", (float(i == j) for i in range(width) for j in range(width)))
    query = bank[row * width:(row + 1) * width]

    def lookup():
        with index_type(device, bank, dimensions=width, controller=address, executable=client[0],
                        priority=8, queue_seconds=8) as index:
            hit, = index(query)
            if hit["index"] != row or abs(hit["score"] - 1.0) > 1e-6:
                raise RuntimeError("incorrect interactive nearest neighbor")
            return row

    future = thread.submit(lookup)
    # The producer is at a result boundary. Observe real demand before
    # feeding the next blocks; never synthesize a queue or task event.
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        groups = request(client, "capacity")["groups"]
        if any(g.get("highest_pending_priority") == 8 for g in groups):
            print(f"           search queued on {device}  |  priority 8", flush=True)
            return future
        if future.done():
            future.result()
            break
        time.sleep(0.02)
    raise RuntimeError("did not observe the interactive request waiting for capacity")


def demonstrate_elastic(client, address, devices):
    # A reflection about each row's mean: y = 2 * mean(x) - x. This dense
    # matrix has exactly representable FP32 coefficients. For a ramp input
    # it reverses values even when row-specific cyclic offsets change.
    batch, width, blocks = 64, 128, 96
    weights = array("f", (2 / width - (i == j) for i in range(width) for j in range(width)))
    inputs = array("f", range(width))
    expected = inputs[::-1]

    def data(number, ramp):
        return array("f", (number + ramp[(i + j) % width] for i in range(batch) for j in range(width)))

    print(f"Elastic compute  |  {blocks * batch:,} rows × {width}  |  private loopback", flush=True)
    if any(name.startswith("sim-") for name in devices):
        print("sim-* = CPU reference, not accelerator hardware", flush=True)
    sdk = load_sdk()
    pool_type, index_type = sdk.LinearPool, sdk.VectorIndex
    with ThreadPoolExecutor(max_workers=1) as thread, pool_type(
                   ["cpu"], weights, inputs=width, outputs=width, rows=batch, prepare=True,
                   controller=address, executable=client[0], renew_seconds=30) as pool:
        base, = pool.sessions
        first = base.status()["allocation"]["allocation_id"]
        print("1 active   cpu", flush=True)
        workers = [base]
        start = time.monotonic()
        source = (data(i, inputs) for i in range(blocks))
        verified = 0
        search = borrower = None
        handed_off = False
        for i, result in enumerate(pool.map(source, burst=devices[1:], scale_after=0, cooperative=True)):
            if result != data(i, expected):
                raise RuntimeError(f"wrong result or batch order at {i}")
            verified += 1
            joined = [w for w in pool.sessions if w not in workers]
            if joined:
                workers.extend(joined)
                print(f"{len(pool.sessions)} active   + {', '.join(w.device for w in joined)}", flush=True)
            if verified == blocks // 4:
                if [w.device for w in workers] != devices:
                    raise RuntimeError("not all supplemental workers joined the job")
                borrower = workers[1]
                search = request_search(thread, index_type, borrower.device, client, address)
            if search is not None and borrower not in pool.sessions:
                if borrower.yield_hint != "priority":
                    raise RuntimeError("unexpected early session release")
                print(f"{len(pool.sessions)} active   - {borrower.device} to search  |  batch {verified}/{blocks}", flush=True)
                match = search.result(timeout=10)
                print(f"           search verified  |  nearest row {match}", flush=True)
                search = None
                handed_off = True
        elapsed = time.monotonic() - start
        if verified != blocks or not handed_off or pool.sessions != (base,):
            raise RuntimeError("did not use and release all requested supplemental workers")
        if base.status()["allocation"]["allocation_id"] != first:
            raise RuntimeError("the original CPU session changed during scaling")
        print("1 active   cpu allocation unchanged", flush=True)

    print("\nTarget       Batches    Service     Timer")
    completed = 0
    for worker in workers:
        task = worker.status()
        stats = task["compute_progress"]
        count = int(stats["completed_batches"])
        if (task["state"] != "TASK_STATE_SUCCEEDED" or "allocation" in task or count < 1 or
                int(stats["input_bytes"]) != 4 * width * (width + batch * count)):
            raise RuntimeError(f"incorrect final state or accounting on {worker.device}")
        completed += count
        service = int(stats["compute_ns"]) / 1e6
        print(f"{worker.device:<12} {count:>7}  {service:>8.2f} ms  {stats['timer']}")
    capacity = request(client, "capacity")["groups"]
    total = sum(int(group["completed_batches_total"]) for group in capacity)
    if completed != blocks or total != blocks + 1 or any(g.get("reserved_slots") or g.get("pending_sessions")
                                                        for g in capacity):
        raise RuntimeError("incorrect totals or remaining reservations")
    print(f"\n{completed} ordered batches verified in {elapsed:.2f}s  |  all sessions released", flush=True)
