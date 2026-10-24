#!/usr/bin/env python3
"""Prepare only the caller's new transient scope, then drop to its ordinary user."""

import argparse
import os
from pathlib import Path
import pwd
import signal
import sys

from experiment import parse_cpus, select_cpus


def scope_directory(membership: str) -> Path:
    entries = [line.split(":", 2) for line in membership.splitlines()]
    unified = [entry[2] for entry in entries if len(entry) == 3 and entry[:2] == ["0", ""]]
    if len(unified) != 1:
        raise ValueError("a cgroup v2 scope is required")
    scope = Path("/sys/fs/cgroup") / unified[0].lstrip("/")
    if (scope.parent != Path("/sys/fs/cgroup/system.slice") or
            not scope.name.startswith("drex-cpu-experiment-") or not scope.name.endswith(".scope")):
        raise ValueError("run in a new drex-cpu-experiment-*.scope; no existing cgroup was modified")
    return scope


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--uid", type=int, required=True)
    parser.add_argument("--gid", type=int, required=True)
    parser.add_argument("--prepare-only", action="store_true", help="hold this temporary scope for a separately launched device worker")
    parser.add_argument("arguments", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    try:
        if args.prepare_only and args.arguments:
            raise ValueError("--prepare-only does not accept workload arguments")
        if os.geteuid() != 0 or args.uid <= 0 or args.gid < 0:
            raise ValueError("scope preparation requires root and a non-root target user")
        user = pwd.getpwuid(args.uid)
        if args.gid != user.pw_gid:
            raise ValueError("target gid must be the ordinary user's primary group")
        scope = scope_directory(Path("/proc/self/cgroup").read_text())
        if set((scope / "cgroup.procs").read_text().split()) != {str(os.getpid())}:
            raise ValueError("the new scope must contain only this preparation process")
        if any(path.is_dir() for path in scope.iterdir()):
            raise ValueError("the new scope must not contain existing child cgroups")
        required = {"cpu", "cpuset", "memory", "pids"}
        if not required <= set((scope / "cgroup.controllers").read_text().split()):
            raise ValueError("scope must delegate cpu, cpuset, memory, and pids")
        cpus = select_cpus(parse_cpus((scope / "cpuset.cpus.effective").read_text()))
        supervisor, tasks = scope / "supervisor", scope / "tasks"
        supervisor.mkdir()
        (supervisor / "cgroup.procs").write_text("0")
        (scope / "cgroup.subtree_control").write_text("+cpu +cpuset +memory +pids")
        tasks.mkdir()
        (tasks / "cpuset.mems").write_text((scope / "cpuset.mems.effective").read_text())
        (tasks / "cpuset.cpus").write_text(",".join(map(str, cpus)))
        for group in (scope, supervisor, tasks):
            os.chown(group, args.uid, args.gid)
            for name in ("cgroup.procs", "cgroup.threads", "cgroup.subtree_control"):
                path = group / name
                if path.exists():
                    os.chown(path, args.uid, args.gid)
        os.initgroups(user.pw_name, args.gid)
        os.setgid(args.gid)
        os.setuid(args.uid)
        remaining = args.arguments[1:] if args.arguments[:1] == ["--"] else args.arguments
        if any(value.startswith("--cgroup-root") or value == "--inside-namespace" for value in remaining):
            raise ValueError("scope delegation owns the cgroup path and namespace startup")
        print(f"Delegated temporary CPU scope to {user.pw_name}; selected CPU IDs {cpus}", flush=True)
        if args.prepare_only:
            print(f"Prepared device CPU cgroup: {tasks}\nKeep this terminal open; Ctrl+C releases the temporary scope.", flush=True)
            while True:
                signal.pause()
        argv = [sys.executable, "-B", str(Path(__file__).resolve().parent.parent / "topology.py"),
                "cpu", "--cgroup-root=" + str(tasks), *remaining]
        os.execv(sys.executable, argv)
    except (OSError, ValueError, KeyError) as error:
        parser.exit(2, f"CPU scope preparation failed: {error}\n")


if __name__ == "__main__":
    raise SystemExit(main())
