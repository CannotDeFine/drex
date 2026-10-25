#!/usr/bin/env python3
"""Delegate a new two-core CPU acceptance scope and return to its ordinary owner."""

import argparse
import os
from pathlib import Path
import pwd
import signal
import sys

from experiment import parse_cpus


def prepare(uid, gid, memory_bytes):
    """Touch only the new systemd scope containing this preparation process."""
    user = pwd.getpwuid(uid)
    if os.geteuid() != 0 or uid <= 0 or gid != user.pw_gid:
        raise ValueError("root preparation requires a non-root user and its primary group")
    if not 32 * 1024**2 <= memory_bytes <= 2 * 1024**3:
        raise ValueError("pool memory must be 32 MiB..2 GiB")
    lines = [line.split(":", 2) for line in Path("/proc/self/cgroup").read_text().splitlines()]
    groups = [line[2] for line in lines if len(line) == 3 and line[:2] == ["0", ""]]
    if len(groups) != 1:
        raise ValueError("one cgroup v2 scope is required")
    scope = Path("/sys/fs/cgroup") / groups[0].lstrip("/")
    if (scope.parent != Path("/sys/fs/cgroup/system.slice") or
            not scope.name.startswith("drex-cpu-experiment-") or not scope.name.endswith(".scope") or
            set((scope / "cgroup.procs").read_text().split()) != {str(os.getpid())} or
            any(path.is_dir() for path in scope.iterdir())):
        raise ValueError("use a new, otherwise empty drex-cpu-experiment-*.scope")
    if not {"cpu", "cpuset", "memory", "pids"} <= set((scope / "cgroup.controllers").read_text().split()):
        raise ValueError("delegate cpu, cpuset, memory, and pids")
    available = parse_cpus((scope / "cpuset.cpus.effective").read_text())
    # Select different physical cores where topology is available, avoiding SMT contention.
    selected, identities = [], set()
    for cpu in reversed(available):
        topology = Path("/sys/devices/system/cpu") / f"cpu{cpu}" / "topology"
        identity = tuple((topology / key).read_text().strip()
                         for key in ("physical_package_id", "core_id"))
        if identity not in identities:
            selected.append(cpu)
            identities.add(identity)
        if len(selected) == 2:
            break
    if len(selected) != 2:
        raise ValueError("two distinct physical CPU cores are required")
    supervisor, tasks = scope / "supervisor", scope / "tasks"
    supervisor.mkdir()
    (supervisor / "cgroup.procs").write_text("0")
    (scope / "cgroup.subtree_control").write_text("+cpu +cpuset +memory +pids")
    tasks.mkdir()
    (tasks / "cpuset.mems").write_text((scope / "cpuset.mems.effective").read_text())
    (tasks / "cpuset.cpus").write_text(",".join(map(str, sorted(selected))))
    (tasks / "memory.max").write_text(str(memory_bytes))
    for group in (scope, supervisor, tasks):
        os.chown(group, uid, gid)
        for name in ("cgroup.procs", "cgroup.threads", "cgroup.subtree_control"):
            os.chown(group / name, uid, gid)
    os.initgroups(user.pw_name, gid)
    os.setgid(gid)
    os.setuid(uid)
    print(f"Delegated temporary CPU acceptance scope to {user.pw_name}; CPU IDs {sorted(selected)}", flush=True)
    return tasks


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--uid", type=int, required=True)
    parser.add_argument("--gid", type=int, required=True)
    parser.add_argument("--memory-bytes", type=int, default=128 * 1024**2,
                        help="total pool memory, twice the configured per-task budget")
    parser.add_argument("--prepare-only", action="store_true")
    parser.add_argument("arguments", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    try:
        remaining = args.arguments[1:] if args.arguments[:1] == ["--"] else args.arguments
        if args.prepare_only and remaining:
            raise ValueError("--prepare-only does not accept runner arguments")
        if any(value.startswith("--cgroup-root") or value == "--inside-control" for value in remaining):
            raise ValueError("scope preparation owns the cgroup path and namespace startup")
        tasks = prepare(args.uid, args.gid, args.memory_bytes)
        if args.prepare_only:
            print(f"Prepared device CPU cgroup: {tasks}\nKeep this terminal open; Ctrl+C releases the scope.", flush=True)
            while True:
                signal.pause()
        os.execv(sys.executable, [sys.executable, "-B", str(Path(__file__).resolve().parent.parent / "topology.py"),
                                  "cpu-e2e", "--cgroup-root=" + str(tasks), *remaining])
    except (OSError, ValueError, KeyError) as error:
        parser.exit(2, f"CPU acceptance scope preparation failed: {error}\n")


if __name__ == "__main__":
    raise SystemExit(main())
