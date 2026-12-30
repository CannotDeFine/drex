"""The CLI must preserve every byte of binary FP32 blocks on pipes."""

import json
from pathlib import Path
import struct
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from compute_pool import local_pool


def pack(*values):
    return struct.pack(f"<{len(values)}f", *values)


def run(build, device):
    with local_pool(build, [device], 2) as (client, _, _):
        def check(cmd, data, expected, code=0, binary=True):
            flags = ["--f32"] if binary else []
            reply = subprocess.run([*client, cmd[0], device, *cmd[1:], *flags], input=data,
                                   capture_output=True, timeout=12)
            if reply.returncode != code or reply.stdout != expected:
                raise RuntimeError(f"{cmd}: {reply.returncode}, output={reply.stdout[:160]}, {reply.stderr}")

        matrix = ["matmul", "2", "3", "2"]
        values = pack(*range(1, 13))
        check(matrix, values, pack(58, 64, 139, 154))
        check(matrix, values + b"\n", b"", 2)
        check(matrix, values[:-1], b"", 2)
        check(matrix, pack(float("nan")) + values[4:], b"", 2)
        check(matrix, pack(float("inf")) + values[4:], b"", 2)
        stream = ["apply", "1", "1", "1"]
        # Trigger every C whitespace byte at a frame boundary.
        frames = b"".join(struct.pack("<I", 0x3f800000 + byte) for byte in b" \r\t\n\v\f\x00")
        check(stream, pack(1) + frames, frames)
        check(stream, pack(1) + frames + b"\x00", frames, 2)
        check(stream, pack(1), b"", 2)
        check([*stream, "--prepare"], pack(1), b"")
        check([*stream, "--prepare"], pack(1) + frames, frames)
        check([*stream, "--prepare"], b"2 3 4", b"6\n8\n", binary=False)
        check([*matrix, "--prepare"], values, b"", 2)
        check(stream, b"2 -1  4.5", b"-2\n9\n", binary=False)
        check(stream, b"2 -1  4.5 \n", b"-2\n9\n", binary=False)
        data = pack(1, 0, 0, 1, 1, 0, 0, 1)
        search = ["search", "2", "2", "1", "--prepare"]
        check(search, data[:16], b"")
        check(search, b"1 0 0 1", b"", binary=False)
        check(search, data[:17], b"", 2)
        check([*search, "--query_batch=2"], data,
              b'[[{"index":0,"score":1}],[{"index":1,"score":1}]]\n')
        reply = subprocess.check_output([*client, "search", device, "2", "2", "1", "--f32"],
                                        input=data, timeout=12)
        if [json.loads(line) for line in reply.splitlines()] != [
                [{"index": 0, "score": 1}], [{"index": 1, "score": 1}]]:
            raise RuntimeError("incorrect binary search results")
        check(["compute"], b"", b"", 2)


if __name__ == "__main__":
    run(Path(sys.argv[1]), sys.argv[2])
