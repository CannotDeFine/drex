"""One logical FP32 transform distributed across resident weight tiles."""

from array import array
from itertools import accumulate
import math
import sys

from ._group import SessionGroup, partition, row_blocks, targets, weights_for
from ._stream import ComputeError, Linear, _block, _size

try:
    from . import fp32 as _native
except ImportError:
    _native = None


def _finite(part):
    return _native.finite(part.tobytes()) if _native is not None else all(map(math.isfinite, part))


def _reduce(results, p, q):
    if p == 2 and _native is not None:
        try:
            return [array("f", _native.add(left.tobytes(), right.tobytes()))
                    for left, right in zip(results[:q], results[q:])]
        except OverflowError as exc:
            raise ComputeError(str(exc)) from exc
    # Reject the entire block before yielding any rows. This also
    # catches opposite infinities before fsum can raise ValueError.
    if not all(map(_finite, results)):
        raise ComputeError("non-finite score on a model shard")
    if p > 1:
        # Reduce in device-list order and round only once to FP32.
        results = [array("f", map(math.fsum, zip(*results[i::q]))) for i in range(q)]
        if not all(map(_finite, results)):
            raise ComputeError("non-finite sum of partial scores")
    return results


def _grid(inputs, outputs, workers):
    # p input parts, q output parts: q copies of each input block and p
    # partial result blocks. Prefer fewer local sums when traffic ties.
    plans = []
    for p in range(1, workers + 1):
        q, extra = divmod(workers, p)
        if not extra and p <= inputs <= 512 * p and q <= outputs <= 512 * q:
            plans.append((inputs * q + outputs * p, p, q))
    if not plans:
        raise ValueError(f"cannot split {inputs}x{outputs} weights into {workers} rectangular tiles of at most 512x512")
    _, p, q = min(plans)
    return p, q


def _parts(width, weights):
    ends = tuple(accumulate(partition(width, 512, weights), initial=0))
    return tuple(zip(ends, ends[1:]))


def _columns(data, width, first, end):
    """Extract a contiguous set of columns from a row-major byte view."""
    if first == 0 and end == width:
        return data.cast("f")
    block = array("f")
    for row in range(0, data.nbytes, width * 4):
        block.frombytes(data[row + first * 4:row + end * 4])
    return block


class ShardedLinear(SessionGroup):
    """Apply one large linear model on 2..6 required compute sessions."""

    def __init__(self, devices, weights, *, inputs, outputs, rows=1, steps=1, shard_weights=None, **options):
        names = targets(devices)
        self._inputs = _size(inputs, "inputs", 512 * len(names))
        self._outputs = _size(outputs, "outputs", 512 * len(names))
        self._rows = _size(rows, "rows", 512)
        # A second step would require a complete cross-shard reduction first.
        _size(steps, "steps", 1)
        p, q = _grid(inputs, outputs, len(names))
        # An output stripe is shared by p workers. Allocate output width by
        # their combined weight, then divide its input features independently.
        shares = weights_for(len(names), shard_weights)
        stripes = [shares[j::q] for j in range(q)]
        self._scores = _parts(outputs, tuple(map(sum, stripes)))
        bands = [_parts(inputs, group) for group in stripes]
        self._features = tuple(group[i] for i in range(p) for group in bands)
        matrix = _block(weights, inputs * outputs)
        streams = []
        for index, (lo, hi) in enumerate(self._features):
            stripe = matrix[lo * outputs * 4:hi * outputs * 4]
            first, end = self._scores[index % q]
            part = _columns(stripe, outputs, first, end)
            streams.append(Linear(names[index], part, rows=rows, inputs=hi - lo, outputs=end - first, **options))
        self.shards = tuple(streams)
        super().__init__(self.shards)

    @property
    def grid(self):
        """(input parts, output parts); output parts vary fastest."""
        return len(self._features) // len(self._scores), len(self._scores)

    @property
    def shard_shapes(self):
        """Resident (inputs, outputs) on each target, in supplied order."""
        p, _ = self.grid
        return tuple((hi - lo, end - first) for (lo, hi), (first, end) in zip(self._features, self._scores * p))

    def _combine(self, results):
        p, q = self.grid
        results = _reduce(results, p, q)
        if q == 1:
            return results[0]
        data = array("f")
        for row in range(self._rows):
            for part, (first, end) in zip(results, self._scores):
                width = end - first
                data.extend(part[row * width:(row + 1) * width])
        return data

    def apply(self, values):
        """Compute one block; never publish incomplete or replayed rows."""
        if self._stack is None:
            raise ComputeError("use an open 'with' context")
        block = _block(values, self._rows * self._inputs)
        try:
            pending = []
            features = {}
            for shard, bounds in zip(self.shards, self._features):
                if bounds not in features:
                    features[bounds] = _columns(block, self._inputs, *bounds)
                pending.append(self._executor.submit(shard, features[bounds]))
            return self._combine(self._gather(pending))
        except BaseException:
            self.__exit__(*sys.exc_info())
            raise

    __call__ = apply

    def map_rows(self, rows):
        """Pack rows into independent blocks. Yield no output for the padded tail."""
        if self._stack is None:
            raise ComputeError("use an open 'with' context")
        for count, data in row_blocks(rows, self._inputs, self._rows):
            result = self.apply(data)
            for i in range(count):
                yield result[i * self._outputs:(i + 1) * self._outputs]
