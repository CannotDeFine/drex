"""Test-only role transport over inherited pipes or SSH; never a DReX RPC service."""

from __future__ import annotations

import base64
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import selectors
import time


MAX_MESSAGE = 2 * 1024 * 1024
MAX_BYTES = 128 * 1024 * 1024
MAX_FILES = 2048
RESERVED = {"control", "topology.json", "transport-error.txt"}


class Channel:
    """Bounded JSON framing over experiment-owned streams, not a runtime RPC."""
    def __init__(self, reader, writer, timeout=90):
        self.reader, self.writer, self.timeout = reader, writer, timeout
        self.pending = bytearray()

    def send(self, value):
        """Flush one bounded JSON frame; never serialize non-finite measurements."""
        data = json.dumps(value, allow_nan=False, ensure_ascii=True).encode() + b"\n"
        if len(data) > MAX_MESSAGE:
            raise ValueError("role message exceeds the size limit")
        self.writer.write(data)
        self.writer.flush()

    def receive(self):
        """Read one frame before the deadline, retaining bytes for the next frame."""
        deadline = time.monotonic() + self.timeout
        with selectors.DefaultSelector() as selector:
            selector.register(self.reader, selectors.EVENT_READ)
            while b"\n" not in self.pending:
                remaining = deadline - time.monotonic()
                if remaining <= 0 or not selector.select(remaining):
                    raise TimeoutError("experiment role connection timed out")
                block = os.read(self.reader.fileno(), 65536)
                if not block:
                    raise ConnectionError("experiment role connection closed before completion")
                self.pending.extend(block)
                if len(self.pending) > MAX_MESSAGE and b"\n" not in self.pending:
                    raise ValueError("role message exceeds the size limit")
        line, _, remainder = self.pending.partition(b"\n")
        self.pending = bytearray(remainder)
        if len(line) >= MAX_MESSAGE:
            raise ValueError("role message exceeds the size limit")
        value = json.loads(line)
        if not isinstance(value, dict) or not isinstance(value.get("kind"), str):
            raise ValueError("invalid experiment role message")
        return value


class DeviceSession:
    """Device-side experiment helper that delegates task APIs to control."""
    def __init__(self, channel, plan):
        self.channel, self.plan, self.run = channel, plan, None
        self.results = Path(plan["device_results"])

    def record_run(self, path):
        self.run = path

    def heartbeat(self):
        self.channel.send({"kind": "heartbeat"})

    def client(self, action, args, table=False):
        """Ask control to run a public Client command; propagate its failure."""
        self.channel.send({"kind": "client", "action": action, "args": list(args), "table": table})
        response = self.channel.receive()
        if response.get("kind") != "client-result":
            raise ValueError("unexpected control-side Client response")
        if response.get("error"):
            raise RuntimeError(response["error"])
        return response["value"]

    def publish(self):
        """Stream bounded regular-file evidence, rejecting symlinks and excess data."""
        if self.run is None:
            return
        total, count = 0, 0
        for path in sorted(self.run.rglob("*")):
            if path.is_symlink():
                raise ValueError("device evidence must not contain symbolic links")
            if path.is_dir():
                continue
            if not path.is_file():
                raise ValueError("device evidence must contain only regular files")
            count += 1
            if count > MAX_FILES:
                raise ValueError("too many device evidence files")
            name = path.relative_to(self.run).as_posix()
            self.channel.send({"kind": "file", "name": name})
            digest, size = hashlib.sha256(), 0
            with path.open("rb") as stream:
                for block in iter(lambda: stream.read(49152), b""):
                    total += len(block)
                    size += len(block)
                    if total > MAX_BYTES:
                        raise ValueError("device evidence exceeds the size limit")
                    digest.update(block)
                    self.channel.send({"kind": "chunk", "data": base64.b64encode(block).decode()})
            self.channel.send({"kind": "file-end", "size": size, "sha256": digest.hexdigest()})


class EvidenceReceiver:
    """Receive bounded regular files into a fresh control-owned run directory."""

    def __init__(self, destination):
        self.destination = destination
        self.active = None
        self.names = set()
        self.total = 0
        self.manifest = {}

    def close(self):
        if self.active is not None:
            self.active.close()
            self.active = None

    def accept(self, message):
        kind = message["kind"]
        if kind == "file":
            name = message["name"]
            if not isinstance(name, str):
                raise ValueError("unsafe device evidence path")
            path = PurePosixPath(name)
            if (not name or path.is_absolute() or
                    ".." in path.parts or not path.parts or path.parts[0] in RESERVED or
                    path.as_posix() != name or "\\" in name or "\0" in name):
                raise ValueError("unsafe device evidence path")
            if self.active is not None or name in self.names or len(self.names) >= MAX_FILES:
                raise ValueError("duplicate, nested, or excessive evidence file")
            target = self.destination.joinpath(*path.parts)
            target.parent.mkdir(parents=True, exist_ok=True)
            self.active = target.open("xb")
            self.name = name
            self.names.add(name)
            self.digest, self.size = hashlib.sha256(), 0
        elif kind == "chunk":
            if self.active is None:
                raise ValueError("evidence chunk without a file")
            data = base64.b64decode(message["data"], validate=True)
            self.total += len(data)
            self.size += len(data)
            if self.total > MAX_BYTES:
                raise ValueError("device evidence exceeds the size limit")
            self.digest.update(data)
            self.active.write(data)
        elif kind == "file-end":
            if (self.active is None or message["size"] != self.size or
                    message["sha256"] != self.digest.hexdigest()):
                raise ValueError("device evidence checksum or size mismatch")
            self.manifest[self.name] = {"size": self.size, "sha256": self.digest.hexdigest()}
            self.close()
        else:
            raise ValueError("unexpected evidence message")


def validate_collected(directory):
    """Refuse incomplete transported evidence; historical local runs stay valid."""
    path = directory / "topology.json"
    if path.exists():
        topology = json.loads(path.read_text())
        if (not isinstance(topology, dict) or topology.get("status") != "completed" or
                topology.get("roles_separated") is not True):
            raise ValueError("two-node execution or evidence collection did not complete; inspect topology.json")
        manifest = topology.get("evidence")
        if not isinstance(manifest, dict) or not 0 < len(manifest) <= MAX_FILES:
            raise ValueError("missing or invalid collected evidence manifest")
        for name, expected in manifest.items():
            if not isinstance(name, str) or not isinstance(expected, dict):
                raise ValueError("invalid collected evidence manifest")
            relative = PurePosixPath(name)
            if relative.is_absolute() or ".." in relative.parts or not relative.parts:
                raise ValueError("unsafe collected evidence manifest")
            file = directory.joinpath(*relative.parts)
            if (not file.is_file() or file.is_symlink() or file.stat().st_size != expected["size"] or
                    hashlib.sha256(file.read_bytes()).hexdigest() != expected["sha256"]):
                raise ValueError(f"collected evidence changed or is incomplete: {name}")
