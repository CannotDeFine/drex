#!/usr/bin/env python3

from __future__ import annotations

import os
import pathlib
import subprocess
import sys


ROOT = pathlib.Path(__file__).resolve().parent.parent
FORBIDDEN_TOKEN = "g" + "rpc"


def repository_files() -> list[pathlib.Path]:
    command = ["git", "ls-files", "-co", "--exclude-standard", "-z"]
    output = subprocess.check_output(command, cwd=ROOT)
    return [
        ROOT / pathlib.Path(os.fsdecode(path))
        for path in output.split(b"\0")
        if path
    ]


def main() -> int:
    errors: list[str] = []
    token = FORBIDDEN_TOKEN.encode()
    for path in repository_files():
        if not path.is_file():
            continue

        relative = path.relative_to(ROOT)
        if FORBIDDEN_TOKEN in str(relative).lower():
            errors.append(f"forbidden alternate RPC stack path: {relative}")
            continue

        try:
            data = path.read_bytes()
        except OSError as error:
            errors.append(f"cannot read repository file {relative}: {error}")
            continue
        if token not in data.lower():
            continue
        for line_number, line in enumerate(data.splitlines(), start=1):
            if token in line.lower():
                errors.append(
                    f"forbidden alternate RPC stack reference: {relative}:{line_number}"
                )

    if errors:
        for error in errors:
            print(f"ERROR: {error}", file=sys.stderr)
        return 1

    print("RPC stack policy: bRPC-only source tree passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
