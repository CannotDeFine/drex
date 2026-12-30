"""Local Python arrays on a DReX compute Agent via one persistent CLI process."""

from array import array
import json
import math
import os
import re
import selectors
import shutil
import subprocess
import sys
import time


class ComputeError(RuntimeError):
    """The stream failed or rejected a request. Its operations are never replayed."""


class NoCapacity(ComputeError):
    """One immediate acquisition attempt did not find an available slot."""


def _block(values, count=None):
    try:
        data = memoryview(values)
    except TypeError:
        data = memoryview(array("f", values))
    if (not data.c_contiguous or data.itemsize != 4 or data.format not in ("f", "<f", "=f")
            or sys.byteorder != "little"):
        raise ValueError("expected contiguous little-endian float32 data or a flat sequence")
    if count is not None and data.nbytes != 4 * count:
        raise ValueError(f"expected {count} floats, received {data.nbytes // 4}")
    return data.cast("B")


def _size(value, name, maximum):
    if type(value) is not int or value < 1 or value > maximum:
        raise ValueError(f"{name} must be 1..{maximum}")
    return value


def _check_node(node):
    if not isinstance(node, str) or "\0" in node or not 1 <= len(node.encode("utf-8")) <= 255:
        raise ValueError("node must contain 1..255 UTF-8 bytes and no NUL")


def _device(name):
    if not isinstance(name, str):
        raise ValueError("unknown compute device")
    kind, separator, node = name.partition("@")
    if kind not in ("cpu", "gpu", "fpga", "npu", "dpu", "asic",
                    "sim-fpga", "sim-npu", "sim-dpu", "sim-asic"):
        raise ValueError("unknown compute device")
    if separator:
        _check_node(node)
    return name


class _Stream:
    """Single caller, one in-flight request. Paths are never sent to the Agent."""

    def __init__(self, command, device, shape, resident, *, controller=None, weight=100,
                 min_tier=None, renew_seconds=0, priority=0, executable="drex", timeout=20,
                 try_now=False, queue_seconds=0, prepare=False, idle_only=False, node=None, on_task=None):
        self._requested = device
        if device != "auto":
            device, separator, selected = _device(device).partition("@")
            if separator:
                if node is not None:
                    raise ValueError("use either DEVICE@NODE or node=, not both")
                node = selected
        self._device_name = device
        _size(weight, "weight", 100)
        if type(priority) is not int or not 0 <= priority <= 9:
            raise ValueError("priority must be 0..9")
        if type(renew_seconds) is not int or (renew_seconds != 0 and not 3 <= renew_seconds <= 60):
            raise ValueError("renew_seconds must be 0 or 3..60")
        if not math.isfinite(timeout) or timeout <= 0:
            raise ValueError("expected a positive finite timeout")
        self._argv = [executable, command, device, *map(str, shape), "--f32", "--timings",
                      f"--weight={weight}", f"--renew_seconds={renew_seconds}"]
        self._controller = controller
        if node is not None:
            _check_node(node)
            self._argv.append(f"--node={node}")
        if type(try_now) is not bool:
            raise ValueError("try_now must be a boolean")
        if device == "auto":
            if queue_seconds:
                raise ValueError("auto is immediate and cannot be combined with queue_seconds")
            try_now = True
        if type(queue_seconds) is not int or not 0 <= queue_seconds <= 300:
            raise ValueError("queue_seconds must be 0..300")
        if queue_seconds and try_now:
            raise ValueError("queue_seconds and try_now cannot be combined")
        self._queue_seconds = queue_seconds
        if on_task is not None and not callable(on_task):
            raise ValueError("on_task must be callable")
        self._on_task = on_task
        self._announced = None
        if on_task is not None and not try_now:
            self._argv.append("--print_task_id")
        if queue_seconds:
            self._argv.append(f"--queue_seconds={queue_seconds}")
        self._try_now = try_now
        if try_now:
            self._argv.append("--try_now")
        if type(idle_only) is not bool or (idle_only and not try_now):
            raise ValueError("idle_only must be a boolean and requires try_now when enabled")
        if idle_only:
            self._argv.append("--idle_only")
        if type(prepare) is not bool:
            raise ValueError("prepare must be a boolean")
        self._prepare = prepare
        if prepare:
            self._argv.append("--prepare")
        if priority:
            self._argv.append(f"--priority={priority}")
        if min_tier is not None:
            if min_tier not in ("low", "medium", "high"):
                raise ValueError("unknown compute tier")
            self._argv.append(f"--min_tier={min_tier}")
        self._timeout = timeout
        self._resident = bytes(resident)
        self._child = None
        self._closed = False
        self.task_id = None
        self.timer = None
        self.compute_ns = None
        self.yield_hint = None

    @property
    def device(self):
        """The selected target, including any sim- prefix; auto until placement."""
        return self._device_name

    def __enter__(self):
        if self._closed or self._child is not None:
            raise ComputeError("stream cannot be reopened")
        # Follow-up commands must use the same endpoint and executable even
        # after the caller changes its directory or DREX_CONTROLLER_ADDRESS.
        endpoint = self._controller
        if endpoint is None:
            endpoint = os.environ.get("DREX_CONTROLLER_ADDRESS") or "127.0.0.1:8070"
        executable = shutil.which(os.fspath(self._argv[0]))
        if executable is not None:
            self._argv[0] = os.path.abspath(executable)
        self._connection = dict(controller=endpoint, executable=self._argv[0])
        self._control_cli = [self._argv[0], f"--controller_address={endpoint}", "--output=json"]
        self._child = subprocess.Popen([*self._argv, f"--controller_address={endpoint}"],
                                       stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                       stderr=subprocess.PIPE, bufsize=0)
        try:
            for pipe in (self._child.stdin, self._child.stdout, self._child.stderr):
                os.set_blocking(pipe.fileno(), False)
        except BaseException:
            self._abort()
            raise
        if self._prepare:
            self._request(None, 0)
        return self

    def __exit__(self, kind, value, traceback):
        try:
            self.close()
        except ComputeError:
            if kind is None:
                raise

    def _json_command(self, action, *options):
        try:
            result = subprocess.run([*self._control_cli, action, *options], stdin=subprocess.DEVNULL,
                                    capture_output=True, timeout=self._timeout)
        except subprocess.TimeoutExpired as exc:
            raise TimeoutError(f"{action} timed out; check the task status") from exc
        if result.returncode == 4:
            raise TimeoutError(f"{action} timed out; check the task status")
        if result.returncode:
            raise ComputeError(f"{action} failed: {result.stderr[-512:]!r}")
        try:
            return json.loads(result.stdout)
        except ValueError as exc:
            raise ComputeError(f"invalid {action} response") from exc

    def _control(self, action, *options):
        if not self.task_id:
            raise ComputeError("no task yet; complete the first request before using session controls")
        task = self._json_command(action, self.task_id, *options)
        try:
            if task["spec"]["task_id"] != self.task_id:
                raise ComputeError("unexpected task identity")
        except (ValueError, KeyError, TypeError) as exc:
            raise ComputeError("invalid task status") from exc
        return task

    def status(self):
        """Read the Controller task record, including after release while retained."""
        return self._control("status")

    def set_weight(self, weight, *, expected_revision=None):
        """Wait for this update on the running allocation and return its revision."""
        _size(weight, "weight", 100)
        if self._closed:
            raise ComputeError("stream is closed")
        args = [str(weight), "--follow", "--wait_timeout_ms=0"]
        if expected_revision is not None:
            _size(expected_revision, "expected_revision", (1 << 64) - 1)
            args.append(f"--expected_revision={expected_revision}")
        task = self._control("share", *args)
        update = task.get("compute_share_update", {})
        if (update.get("state") != "TASK_COMPUTE_SHARE_UPDATE_STATE_APPLIED"
                or update.get("target_utilization_percent") != weight):
            raise ComputeError("weight not confirmed; check the task status")
        return int(update["revision"])

    def _interrupt(self, *, force=False):
        child = self._child
        if child is not None and child.poll() is None:
            if force:
                child.kill()
            else:
                child.terminate()

    def _abort(self):
        child = self._child
        self._closed = True
        if child is not None:
            if child.poll() is None:
                # Modern CLI clients cancel their submitted task on SIGTERM.
                # Bound cleanup separately; a wedged process cannot hold us
                # indefinitely and the lease still bounds an orphaned task.
                child.terminate()
                try:
                    child.wait(timeout=1)
                except subprocess.TimeoutExpired:
                    child.kill()
            child.wait()
            self._pipes_close()

    def _pipes_close(self):
        for pipe in (self._child.stdin, self._child.stdout, self._child.stderr):
            pipe.close()

    def close(self):
        if self._closed:
            return
        self._closed = True
        if self._child is None:
            return
        # An unused context never allocated a task, so no release is needed.
        if self.task_id is None:
            self._abort()
            return
        try:
            out, err = self._child.communicate(timeout=self._timeout)
        except subprocess.TimeoutExpired as exc:
            self._abort()
            raise ComputeError("release timed out; check the task status") from exc
        except BaseException:
            self._abort()
            raise
        self._pipes_close()
        if self._child.returncode or out:
            raise ComputeError(f"release failed: {err[-512:]!r}")

    def _request(self, data, output_size):
        if self._child is None or self._closed:
            raise ComputeError("use an open 'with' context")
        try:
            return self._exchange(data, output_size)
        except BaseException:
            self._abort()
            raise

    def _announce(self, task_id):
        if self._announced is not None and self._announced != task_id:
            raise ComputeError("task identity changed during admission")
        if self._announced is None and self._on_task is not None:
            self._announced = task_id
            self._on_task(task_id)

    def _exchange(self, data, output_size):
        child = self._child
        # Only the initial exchange can include an opt-in queue wait.
        deadline = time.monotonic() + self._timeout + (self._queue_seconds if self._resident else 0)
        # Write in order, without copying a potentially large transient block.
        # A preparation handshake sends only the resident matrix.
        pending = [data] if data is not None else []
        if self._resident:
            pending.append(memoryview(self._resident))
            self._resident = None
        output = bytearray()
        diagnostics = bytearray()
        with selectors.DefaultSelector() as watcher:
            watcher.register(child.stdin, selectors.EVENT_WRITE)
            watcher.register(child.stdout, selectors.EVENT_READ)
            watcher.register(child.stderr, selectors.EVENT_READ)
            while True:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError("DReX request timed out; session discarded")
                for key, _ in watcher.select(remaining):
                    if key.fileobj is child.stdin:
                        try:
                            sent = os.write(key.fd, pending[-1])
                        except BrokenPipeError:
                            watcher.unregister(child.stdin)
                            continue
                        pending[-1] = pending[-1][sent:]
                        if not pending[-1]:
                            pending.pop()
                        if not pending:
                            watcher.unregister(child.stdin)
                        continue
                    chunk = os.read(key.fd, 65536)
                    if not chunk:
                        watcher.unregister(key.fileobj)
                    elif key.fileobj is child.stdout:
                        output.extend(chunk)
                    else:
                        diagnostics.extend(chunk)
                # A failed input write can be the final event, after both
                # output pipes have reached EOF. Never wait on an empty set.
                if not watcher.get_map():
                    if self._try_now:
                        # Exit status, not diagnostic text from a remote peer,
                        # distinguishes admission refusal from execution failure.
                        try:
                            code = child.wait(timeout=min(remaining, 0.5))
                        except subprocess.TimeoutExpired:
                            code = None
                        if code == 6:
                            raise NoCapacity(f"no immediate capacity: {bytes(diagnostics[-512:])!r}")
                    raise ComputeError(f"DReX client closed: {bytes(diagnostics[-512:])!r}")
                # Up to 32 groups of 64 JSON matches in a search response.
                if len(diagnostics) > 65536 or len(output) > (131072 if output_size is None else output_size):
                    raise ComputeError("oversized client reply")
                # A large input can still be in the pipe while admission
                # is pending. Do not wait for a result or mark it acquired.
                if self._on_task is not None and self._announced is None:
                    notice = re.search(rb"(?m)^submitted=(compute-[0-9a-f]{24})\n", diagnostics)
                    if notice:
                        self._announce(notice[1].decode("ascii"))
                complete = len(output) == output_size if output_size is not None else output.endswith(b"\n")
                if complete and not pending and diagnostics.endswith(b"\n"):
                    for line in bytes(diagnostics).splitlines():
                        if line.startswith(b"task="):
                            self.task_id = line.split()[0][5:].decode("ascii")
                            self._announce(self.task_id)
                            if self._device_name == "auto":
                                chosen = line.rpartition(b" device=")[2].split()
                                if not chosen or chosen[0] not in (b"cpu", b"gpu", b"fpga", b"npu", b"dpu", b"asic"):
                                    raise ComputeError("missing native device for automatic placement")
                                self._device_name = chosen[0].decode("ascii")
                        if output_size == 0 and self.task_id and line == b"ready=" + self.task_id.encode("ascii"):
                            return output
                        if line.startswith((b"batch=", b"query=")) and self.task_id:
                            stats = dict(pair.split(b"=", 1) for pair in line.split() if b"=" in pair)
                            self.timer = stats[b"timer"].decode("ascii")
                            self.compute_ns = int(stats[b"compute_ns"]) if b"compute_ns" in stats else None
                            hint = stats.get(b"yield_hint")
                            self.yield_hint = hint.decode("ascii") if hint in (b"priority", b"drain") else None
                            return output


class Linear(_Stream):
    """Fixed row-major weights. Apply a rows x inputs block on each call."""

    def __init__(self, device, weights, *, inputs, outputs, rows=1, steps=1, prepare=False,
                 yield_hints=False, **options):
        if type(yield_hints) is not bool:
            raise ValueError("yield_hints must be a boolean")
        self._inputs = _size(inputs, "inputs", 512)
        self._outputs = _size(outputs, "outputs", 512)
        self._rows = _size(rows, "rows", 512)
        _size(steps, "steps", 128)
        if steps > 1 and inputs != outputs:
            raise ValueError("multiple steps require a square weight matrix")
        super().__init__("apply", device, (rows, inputs, outputs), _block(weights, inputs * outputs),
                         prepare=prepare, **options)
        if steps > 1:
            self._argv.append(f"--steps={steps}")
        if yield_hints:
            self._argv.append("--yield_hints")

    def apply(self, values):
        """Return the product as a flat, row-major array('f')."""
        data = _block(values, self._rows * self._inputs)
        result = self._request(data, self._rows * self._outputs * 4)
        floats = array("f")
        floats.frombytes(result)
        return floats

    __call__ = apply


def max_index_rows(dimensions, *, query_batch=1):
    """Maximum resident rows of this width, including query and score buffers."""
    _size(dimensions, "dimensions", 4096)
    _size(query_batch, "query_batch", 32)
    # Mirrors VectorIndex::CheckLayout in compute/vector_index.cc. Each tile
    # uses one bank and one score buffer. Each column part needs one query.
    parts = (dimensions + 511) // 512
    tiles = min(32, (64 - parts) // 2)
    rows_by_buffers = 512 * (tiles // parts)
    rows_by_elements = (1024 * 1024 - dimensions * query_batch) // (dimensions + parts * query_batch)
    return min(rows_by_buffers, rows_by_elements)


class _QueryBatches:
    def search_many(self, queries):
        """Yield complete top-k lists in order. Read ahead by at most one batch."""
        block = array("f")
        size = self._dimensions * self._query_batch
        for query in queries:
            block.frombytes(_block(query, self._dimensions))
            if len(block) == size:
                yield from self._search_group(block)
                block = array("f")
        if block:
            # A zero vector cannot be normalized. Repeat a valid input; the
            # padding never enters another query's top-k.
            used = len(block) // self._dimensions
            block.extend(block[-self._dimensions:] * (self._query_batch - used))
            yield from self._search_group(block)[:used]

    def search(self, query):
        return next(self.search_many((query,)))

    __call__ = search


class VectorIndex(_QueryBatches, _Stream):
    """Exact cosine or raw dot-product search over one resident FP32 matrix."""

    def __init__(self, device, candidates, *, dimensions, k=1, query_batch=1, prepare=False,
                 metric="cosine", **options):
        if metric not in ("cosine", "dot"):
            raise ValueError("metric must be cosine or dot")
        self._dimensions = _size(dimensions, "dimensions", 4096)
        bank = _block(candidates)
        rows, rest = divmod(bank.nbytes, 4 * dimensions)
        self._query_batch = _size(query_batch, "query_batch", 32)
        limit = max_index_rows(dimensions, query_batch=query_batch)
        if rest or not rows or rows > limit:
            raise ValueError(f"expected 1..{limit} complete {dimensions}-dimensional candidate rows")
        self._k = _size(k, "k", min(64, rows))
        super().__init__("search", device, (rows, dimensions, k), bank, prepare=prepare, **options)
        if metric == "dot":
            self._argv.append("--metric=dot")
        if query_batch > 1:
            self._argv.append(f"--query_batch={query_batch}")

    def _search_group(self, block):
        result = json.loads(self._request(memoryview(block).cast("B"), None))
        groups = [result] if self._query_batch == 1 else result
        if (not isinstance(groups, list) or len(groups) != self._query_batch or
                any(not isinstance(hits, list) or len(hits) != self._k for hits in groups)):
            raise ComputeError("incomplete search result")
        return groups
