#!/usr/bin/env python3
"""Join an experiment-owned cgroup before replacing this process with its workload."""

import os
from pathlib import Path
import sys


def launch(group: Path, argv: list[str]):
    if not argv or not Path(argv[0]).is_absolute():
        raise ValueError("an absolute workload executable is required")
    (group / "cgroup.procs").write_text("0")
    os.execv(argv[0], argv)


if __name__ == "__main__":
    try:
        if len(sys.argv) < 3:
            raise ValueError("usage: launch.py CGROUP EXECUTABLE [ARGUMENTS...]")
        launch(Path(sys.argv[1]), sys.argv[2:])
    except (OSError, ValueError) as error:
        print(f"workload launch failed: {error}", file=sys.stderr)
        raise SystemExit(2)
