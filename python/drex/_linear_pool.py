"""Ordered, demand-driven distribution of independent linear transforms."""

from array import array
from collections import deque
from concurrent.futures import FIRST_COMPLETED, wait
from dataclasses import dataclass
import math
import sys
import time
from typing import Optional

from ._group import SessionGroup, row_blocks, targets
from ._stream import ComputeError, Linear, NoCapacity, _block, _device, _size


@dataclass(frozen=True)
class BatchInfo:
    """Immutable execution metadata for one result in input order."""

    index: int
    task_id: str
    device: str
    timer: str
    compute_ns: Optional[int]
    yield_hint: Optional[str]


def _idle_target(snapshot, minimum, sessions, deferred):
    """Try other kinds after a refusal, favoring fewer local workers."""
    kinds = {f"COMPUTE_KIND_{d.upper()}": d for d in ("cpu", "gpu", "npu", "fpga", "dpu", "asic")}
    tiers = ("low", "medium", "high")
    eligible = tiers[tiers.index(minimum or "low"):]
    choices = []
    try:
        for group in snapshot["groups"]:
            name = kinds.get(group["kind"])
            if not name or group.get("reference", False) is not False:
                continue
            # The snapshot is advisory: the Controller will check the tier,
            # slots and all other constraints again at immediate admission.
            if (group.get("max_available_weight") == 100
                    and not int(group.get("pending_sessions", 0))
                    and any(int(group.get("ready_" + tier, 0)) > 0 for tier in eligible)):
                choices.append(name)
    except (KeyError, TypeError, AttributeError, ValueError) as exc:
        raise ComputeError("invalid compute capacity response") from exc
    def preference(name):
        return deferred.get(name, 0), sum(s.device == name for s in sessions)

    return min(choices, key=preference, default=None)


def _run(worker, block):
    # The caller may still be reading its next block or consuming an
    # earlier result when this worker actually becomes idle.
    return worker(block), time.monotonic()


class _Burst:
    """One map's optional workers and its demand for extra capacity."""

    def __init__(self, devices, scale_after, initial, cooperative):
        self.discover = isinstance(devices, str) and devices == "auto"
        self.next_scan = 0.0
        self.deferred = {}
        self.candidates = deque()
        if not self.discover:
            self.candidates.extend((_device(name), 0.0) for name in targets(devices, minimum=0))
        self.enabled = self.discover or bool(self.candidates)
        if type(cooperative) is not bool or (cooperative and not self.enabled):
            raise ValueError("cooperative must be a boolean and requires burst workers when enabled")
        self.cooperative = cooperative
        if len(self.candidates) + initial > 6:
            raise ValueError("base and burst workers must total at most six")
        if (type(scale_after) not in (float, int) or not math.isfinite(scale_after)
                or scale_after < 0):
            raise ValueError("scale_after must be a finite nonnegative duration in seconds")
        self.delay = scale_after
        self.adaptive = self.discover and self.delay > 0
        self.waited = 0.0
        self.joined = []

    def charge_wait(self, seconds):
        self.waited += seconds
        if self.adaptive:
            # A long busy period must not lock in a borrowed worker forever.
            self.waited = min(self.waited, 2 * self.delay)

    def account_pause(self, pool, start):
        if not self.adaptive:
            return
        end = time.monotonic()
        for future in pool._running.values():
            if not future.done():
                return
            start = max(start, future.result()[1])
        # Deduct only time with *all* workers idle, never time concurrently
        # spent computing. Negative pressure drains one borrowed session.
        self.waited -= max(0.0, end - start)
        if not self.joined:
            self.waited = max(0.0, self.waited)
        elif self.waited <= -self.delay:
            self._release(pool, self.joined[-1])

    def ready(self, sessions):
        if self.waited < self.delay or len(sessions) >= 6:
            return False
        # A named volunteer can also take the last slot needed by a
        # lazy base worker (especially an "auto" or unpinned one).
        if not all(s.task_id for s in sessions):
            return False
        if self.discover:
            return time.monotonic() >= self.next_scan
        return self.candidates and time.monotonic() >= self.candidates[0][1]

    def _defer(self, name):
        until = time.monotonic() + max(1.0, self.delay)
        if self.discover:
            self.next_scan = until
            # One idle group may lack a required feature. Don't let its
            # position in every fresh snapshot starve compatible kinds.
            self.deferred[name] = until
        else:
            self.candidates.append((name, until))

    def grow(self, pool):
        if self.discover:
            snapshot = pool.sessions[0]._json_command("capacity")
            name = _idle_target(snapshot, pool._options.get("min_tier"), pool.sessions, self.deferred)
            self.next_scan = time.monotonic() + 1.0
            if not name:
                return None
        else:
            name, _ = self.candidates.popleft()
        try:
            worker = pool._add(name, weight=None, try_now=True, cooperative=self.cooperative,
                               idle_only=self.discover)
        except NoCapacity:
            # The allocation was declined before any work was assigned.
            # Keep this input and allow other candidates to be tried first.
            self._defer(name)
            return None
        self.waited = 0.0
        self.deferred.pop(name, None)
        self.joined.append(worker)
        return worker

    def consider_release(self, pool, worker):
        if self.cooperative and worker in self.joined and worker.yield_hint is not None:
            self._release(pool, worker)

    def _release(self, pool, worker):
        pool._remove(worker)
        self.joined.remove(worker)
        self.waited = 0.0
        # A volunteer may have been explicitly pinned. Never widen a
        # subsequent admission to the same kind on an arbitrary node.
        self._defer(worker._requested)


class LinearPool(SessionGroup):
    """Keep one matrix per target. Dispatch the next input to an idle session."""

    def __init__(self, devices, weights, *, inputs, outputs, rows=1, steps=1, prefetch=2, **options):
        names = targets(devices, minimum=1)
        # Reserve room to read a real input for a provisional worker
        # even with a single base session already processing a batch.
        if type(prefetch) is not int or not 2 <= prefetch <= 8:
            raise ValueError("prefetch must be 2..8")
        self._prefetch = prefetch
        self._elements = _size(rows, "rows", 512) * _size(inputs, "inputs", 512)
        self._matrix = memoryview(bytes(_block(weights, inputs * _size(outputs, "outputs", 512)))).cast("f")
        self._options = dict(inputs=inputs, outputs=outputs, rows=rows, steps=steps, **options)
        self._active = False
        self._automatic = False
        self._last_batch = None
        super().__init__(tuple(Linear(name, self._matrix, **self._options) for name in names))

    @property
    def sessions(self):
        return self._members

    @property
    def last_batch(self) -> Optional[BatchInfo]:
        """Metadata for the last yielded block, shared by all its output rows."""
        return self._last_batch

    def __enter__(self):
        super().__enter__()
        # Future joins must not follow changes to cwd, PATH or DREX_CONTROLLER_ADDRESS,
        # even if the original worker is later removed.
        self._options.update(self.sessions[0]._connection)
        return self

    def add(self, device, *, weight=None, try_now=True):
        """Prepare and admit an additional session before dispatching to it."""
        if self._automatic:
            raise ComputeError("cannot change membership manually during automatic scaling")
        return self._add(device, weight=weight, try_now=try_now)

    def _add(self, device, *, weight, try_now, cooperative=False, idle_only=False):
        if self._stack is None or len(self.sessions) >= 6:
            raise ComputeError("expected an open pool with fewer than six workers")
        options = dict(self._options, prepare=True, try_now=try_now)
        if idle_only:
            options["idle_only"] = True
        if cooperative:
            options["yield_hints"] = True
        if try_now:
            options.pop("queue_seconds", None)
        if weight is not None:
            options["weight"] = weight
        worker = Linear(device, self._matrix, **options)
        worker.__enter__()
        self._members += (worker,)
        return worker

    def remove(self, worker):
        """Drain one worker; an already dispatched result stays in sequence."""
        if self._automatic:
            raise ComputeError("cannot change membership manually during automatic scaling")
        self._remove(worker)

    def _remove(self, worker):
        if self._stack is None or worker not in self.sessions or len(self.sessions) == 1:
            raise ComputeError("expected a current worker and at least one remaining session")
        try:
            if worker in self._running:
                self._running[worker].result()
            worker.close()
        except BaseException:
            self.__exit__(*sys.exc_info())
            raise
        self._members = tuple(item for item in self.sessions if item is not worker)

    def map(self, batches, *, burst=(), scale_after=0.5, cooperative=False):
        """Yield results in source order. Use only one active iterator per pool."""
        if self._stack is None or self._active:
            raise ComputeError("expected an open, idle LinearPool")
        growth = _Burst(burst, scale_after, len(self.sessions), cooperative)
        self._last_batch = None
        self._automatic = growth.enabled
        self._active = True
        try:
            yield from self._dispatch(iter(batches), growth)
            for worker in reversed(growth.joined):
                self._remove(worker)
        except BaseException:
            # Do not silently replay a failed call or recycle a stream with
            # an outstanding response after a partially consumed iterator.
            self.__exit__(*sys.exc_info())
            raise
        finally:
            self._running.clear()
            self._active = False
            self._automatic = False

    def map_rows(self, rows, *, burst=(), scale_after=0.5, cooperative=False):
        """Pack one row at a time, returning exactly one result per input."""
        counts = deque()
        width = self._options["inputs"]
        outputs = self._options["outputs"]

        def batches():
            for count, data in row_blocks(rows, width, self._options["rows"]):
                counts.append(count)
                yield data

        blocks = self.map(batches(), burst=burst, scale_after=scale_after, cooperative=cooperative)
        try:
            for result in blocks:
                for index in range(counts.popleft()):
                    yield result[index * outputs:(index + 1) * outputs]
        finally:
            blocks.close()

    def _dispatch(self, source, growth):
        pending = {}
        ready = {}
        held = None
        exhausted = False
        submitted = emitted = 0
        # A straggler can delay emission, but never cause unbounded lookahead.
        while self._stack is not None:
            # One provisional slot, only after sustained demand. Read its
            # input *before* admission so an exhausted source never expands.
            while not exhausted and submitted - emitted < self._prefetch * len(self.sessions):
                if len(self.sessions) == 1 and not growth.enabled and emitted in ready:
                    # A fixed stream may need this result to produce another input.
                    break
                worker = next((s for s in self.sessions if s not in self._running), None)
                if worker is None and not growth.ready(self.sessions):
                    break
                if held is None:
                    start = time.monotonic()
                    try:
                        item = next(source)
                    except StopIteration:
                        exhausted = True
                        break
                    # Iterators may reuse a mutable input buffer between yields.
                    held = array("f")
                    held.frombytes(_block(item, self._elements))
                    if growth.adaptive:
                        # A slow producer can change the window or membership.
                        growth.account_pause(self, start)
                        continue
                joining = worker is None
                if joining:
                    worker = growth.grow(self)
                    if worker is None:
                        break
                # Cold placement and the initial matrix upload are not
                # evidence that a steady stream needs another worker.
                starting = growth.adaptive and not worker.task_id
                future = self._executor.submit(_run, worker, held)
                held = None
                pending[future] = (submitted, worker, starting)
                self._running[worker] = future
                submitted += 1
                if joining:
                    break
            if emitted in ready:
                result, self._last_batch = ready.pop(emitted)
                emitted += 1
                start = time.monotonic()
                yield result
                growth.account_pause(self, start)
                continue
            if not pending:
                return
            start = time.monotonic()
            done, _ = wait(pending, return_when=FIRST_COMPLETED)
            if len(pending) == len(self.sessions) and not any(starting for _, _, starting in pending.values()):
                growth.charge_wait(time.monotonic() - start)
            for future in done:
                index, worker, _ = pending.pop(future)
                del self._running[worker]
                result, _ = future.result()
                # A faster worker may start another call or leave the pool
                # before the consumer reaches this block. Save scalar data,
                # never a live worker or its mutable most recent timings.
                info = BatchInfo(index, worker.task_id, worker.device, worker.timer,
                                 worker.compute_ns, worker.yield_hint)
                ready[index] = result, info
                # Keep the previous response in sequence before draining. No
                # submitted batch is reassigned, retried or read twice.
                growth.consider_release(self, worker)
        raise ComputeError("pool closed during iteration")
