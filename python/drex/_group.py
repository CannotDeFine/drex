"""Lifecycle shared by a fixed set of independent DReX sessions."""

from array import array
from concurrent.futures import FIRST_EXCEPTION, ThreadPoolExecutor, wait
from contextlib import ExitStack

from ._stream import ComputeError, _block, _size


def row_blocks(rows, width, batch):
    """Pack input rows once. Zero padding never mixes with other rows."""
    data = array("f")
    elements = width * batch
    for row in rows:
        data.frombytes(_block(row, width))
        if len(data) == elements:
            yield batch, data
            data = array("f")
    if data:
        count = len(data) // width
        data.extend(array("f", [0]) * (elements - len(data)))
        yield count, data


def targets(devices, minimum=2):
    if isinstance(devices, str):
        raise ValueError("expected a sequence of compute targets")
    names = tuple(devices)
    if not minimum <= len(names) <= 6:
        raise ValueError(f"expected {minimum}..6 compute targets")
    return names


def weights_for(count, weights):
    if weights is None:
        weights = (1,) * count
    elif not isinstance(weights, (list, tuple)) or len(weights) != count:
        raise ValueError("expected one shard weight per target")
    return tuple(_size(w, "shard weight", 10000) for w in weights)


def partition(rows, capacity, weights):
    """Scale positive integer weights, with every part bounded by 1..capacity."""
    count = len(weights)
    if not count <= rows <= count * capacity:
        raise ValueError("size outside aggregate shard capacity")
    pending = dict(enumerate(weights))
    sizes = [0] * count
    while pending:
        scale = sum(pending.values())
        # Keep quotas in units of 1/scale rows. If clipping overshoots
        # the total we must lower the factor, so minimum shards are final.
        # Conversely, on undershoot only the full shards are final.
        quotas = {i: max(scale, min(capacity * scale, rows * w)) for i, w in pending.items()}
        excess = sum(quotas.values()) - rows * scale
        if not excess:
            # Round cumulative boundaries so equal weights retain the old split.
            boundary = 0
            for i, quota in quotas.items():
                sizes[i] = (boundary + quota) // scale - boundary // scale
                boundary += quota
            break
        fixed = 1 if excess > 0 else capacity
        for i, quota in quotas.items():
            if quota == fixed * scale:
                sizes[i] = fixed
                rows -= fixed
                del pending[i]
    return tuple(sizes)


class SessionGroup:
    def __init__(self, members):
        self._members = members
        self._stack = None
        self._executor = None
        self._running = {}
        self._closed = False

    def __enter__(self):
        if self._closed or self._stack is not None:
            raise ComputeError("session group cannot be reopened")
        with ExitStack() as stack:
            stack.push(self._close_members)
            for member in self._members:
                member.__enter__()
            # Enter last so outstanding calls finish before closing any pipe.
            self._executor = stack.enter_context(ThreadPoolExecutor(max_workers=6))
            self._stack = stack.pop_all()
        return self

    def _gather(self, futures):
        """Observe failures immediately, but return results in member order."""
        self._running.update(zip(self._members, futures))
        done, pending = wait(futures, return_when=FIRST_EXCEPTION)
        if pending:
            for future in futures:
                if future in done:
                    future.result()  # Surface the error before joining queued peers.
        self._running.clear()
        return [future.result() for future in futures]

    def _interrupt_active(self):
        # The calling thread owns the futures; only their workers may
        # close pipes. Ask each unfinished CLI to cancel its own task.
        active = {future: worker for worker, future in self._running.items() if not future.done()}
        for worker in active.values():
            worker._interrupt()
        if active:
            _, pending = wait(active, timeout=1)
            for future in pending:
                active[future]._interrupt(force=True)

    def _close_members(self, kind, value, traceback):
        # Membership may change while the executor is running. Register only
        # current members; retired sessions should not remain reachable.
        clients = ExitStack()
        for member in self._members:
            clients.push(member)
        return clients.__exit__(kind, value, traceback)

    def __exit__(self, kind, value, traceback):
        self._closed = True
        if self._stack is not None:
            stack, self._stack = self._stack, None
            try:
                if kind is not None:
                    self._interrupt_active()
            finally:
                stack.__exit__(kind, value, traceback)
                self._running.clear()

    def close(self):
        self.__exit__(None, None, None)
