"""Concurrent, row-partitioned vector retrieval over explicit compute targets."""

from itertools import accumulate
import sys

from ._group import SessionGroup, partition, targets, weights_for
from ._stream import ComputeError, VectorIndex, _block, _QueryBatches, _size, max_index_rows


def _partition(rows, capacity, count, weights):
    return partition(rows, capacity, weights_for(count, weights))


class ShardedVectorIndex(_QueryBatches, SessionGroup):
    """One logical index across 2..6 sessions. A failed shard invalidates the index."""

    def __init__(self, devices, candidates, *, dimensions, k=1, query_batch=1, shard_weights=None, **options):
        names = targets(devices)
        count = len(names)
        capacity = max_index_rows(dimensions, query_batch=query_batch)
        limit = capacity * count
        self._query_batch = query_batch
        bank = _block(candidates)
        rows, rest = divmod(bank.nbytes, 4 * dimensions)
        if rest or not count <= rows <= limit:
            raise ValueError(f"expected {count}..{limit} complete {dimensions}-dimensional rows")
        self._k = _size(k, "k", min(64, rows))
        self._dimensions = dimensions
        # Contiguous shards. Each returns at most k candidates;
        # ties are broken by the original row number, exactly as on each Agent.
        self._shard_rows = _partition(rows, capacity, count, shard_weights)
        self._offsets = tuple(accumulate((0, *self._shard_rows)))
        indexes = []
        for i, target in enumerate(names):
            start, end = self._offsets[i:i + 2]
            data = bank[start * dimensions * 4:end * dimensions * 4].cast("f")
            indexes.append(VectorIndex(target, data, dimensions=dimensions, k=min(k, end - start),
                                       query_batch=query_batch, **options))
        self.shards = tuple(indexes)
        super().__init__(self.shards)

    @property
    def shard_rows(self):
        """Actual candidate counts, in the original target order."""
        return self._shard_rows

    def _search_group(self, block):
        """Search all partitions in parallel, returning only complete results."""
        if self._stack is None:
            raise ComputeError("use an open 'with' context")
        try:
            replies = [self._executor.submit(shard._search_group, block) for shard in self.shards]
            groups = [[] for _ in range(self._query_batch)]
            for offset, reply in zip(self._offsets, self._gather(replies)):
                for matches, shard_hits in zip(groups, reply):
                    for match in shard_hits:
                        matches.append({"index": offset + match["index"], "score": match["score"]})
            for matches in groups:
                matches.sort(key=lambda item: (-item["score"], item["index"]))
                del matches[self._k:]
            return groups
        except BaseException:
            # Never return a plausible partial answer or transparently replay.
            self.__exit__(*sys.exc_info())
            raise
