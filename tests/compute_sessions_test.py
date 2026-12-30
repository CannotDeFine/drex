"""Visibility of live primitive sessions with historical and pending tasks."""

import fcntl
import json
import os
from pathlib import Path
import pty
import re
import select
import struct
import subprocess
import sys
import termios

root = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(root / "python"), str(root / "scripts")]
from compute_pool import local_pool
from compute_scenario import request
from compute_sharing_test import read_line
from drex import Linear


def terminal(cli, tasks):
    env = dict(os.environ, TERM="xterm")
    env.pop("NO_COLOR", None)
    for height, width in ((6, 80), (4, 45)):
        reader, writer = pty.openpty()
        try:
            fcntl.ioctl(writer, termios.TIOCSWINSZ, struct.pack("HHHH", height, width, 0, 0))
            subprocess.run([*cli, "sessions", "--follow", "--poll_interval_ms=100", "--wait_timeout_ms=80"],
                           stdout=writer, env=env, timeout=6, check=True)
            data = bytearray()
            while select.select([reader], [], [], 0)[0]:
                data.extend(os.read(reader, 8192))
        finally:
            os.close(reader)
            os.close(writer)
        plain = re.sub(r"\x1b\[[\d;]*m", "", data.decode()).replace("\r", "")
        frames = re.split(r"\x1b\[\d+A\x1b\[J", plain)
        for frame in frames:
            lines = frame.splitlines()
            if not lines or len(lines) >= height or any(len(line) > width for line in lines):
                raise RuntimeError(f"wrapped or scrolling live frame: {frame!r}")
            if width == 80 and ("C-MS/S" not in frame or "MAC/S" not in frame
                                or any(task not in frame for task in tasks)):
                raise RuntimeError("dropped task IDs or rates with room for all sessions")
            if width == 45 and "+ 2 more" not in frame:
                raise RuntimeError("small terminal must indicate hidden sessions")


def verify_page(cli, tasks):
    expected = sorted(tasks)
    token = ""
    for i, task in enumerate(expected):
        page = request(cli, "sessions", "--page_size=1", f"--page_token={token}")
        item, = page["tasks"]
        token = page.get("next_page_token", "")
        if not page.get("active_compute_only") or item["spec"]["task_id"] != task or bool(token) != (i + 1 < len(tasks)):
            raise RuntimeError(f"incorrect filtered pagination: {page}")
    frame = subprocess.check_output([*cli, "sessions", "--output=table"], text=True, timeout=6)
    print(frame)
    if (max(map(len, frame.splitlines())) > 80 or "local-sim-npu" not in frame or "pending" not in frame or
            any(frame.count(task) != 1 for task in expected)):
        raise RuntimeError("session table should include complete task IDs, state and reference label")
    lines = subprocess.check_output([*cli, "sessions", "--follow", "--output=json",
                                     "--poll_interval_ms=50", "--wait_timeout_ms=300"], text=True, timeout=6)
    frames = [json.loads(line) for line in lines.splitlines()]
    if len(frames) < 2 or any([t["spec"]["task_id"] for t in f["tasks"]] != expected for f in frames):
        raise RuntimeError("follow output must contain one complete filtered page per line")
    if (len({f["controller_started_unix_ms"] for f in frames}) != 1 or
            int(frames[-1]["sample_elapsed_ms"]) <= int(frames[0]["sample_elapsed_ms"]) or
            "sample_elapsed_ms" in request(cli, "tasks")):
        raise RuntimeError("only active compute pages should include the sampling clock")
    terminal(cli, expected)


def run(build):
    with local_pool(build, ["cpu", "sim-npu"], 2) as (cli, addr, _):
        opts = dict(controller=addr, executable=cli[0], inputs=1, outputs=1, prepare=True)
        with Linear("cpu", [1], **opts) as old:
            old([7])
        with (Linear("cpu", [3], weight=70, **opts) as base,
              Linear("sim-npu", [2], weight=40, priority=2, **opts) as peer):
            if base([2])[0] != 6 or peer([3])[0] != 6:
                raise RuntimeError("wrong session product")
            base.set_weight(65)
            command = [*cli, "compute", "cpu", "--priority=8", "--queue_seconds=20", "--print_task_id"]
            with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as pending:
                try:
                    task = read_line(pending.stderr).split("=", 1)[1]
                    verify_page(cli, [base.task_id, peer.task_id, task])
                finally:
                    if pending.poll() is None:
                        pending.terminate()
                    pending.wait(timeout=6)
            live = {t["spec"]["task_id"]: t for t in request(cli, "sessions")["tasks"]}
            if (set(live) != {base.task_id, peer.task_id}
                    or live[base.task_id]["allocation"]["compute_resources"][0]["utilization_percent"] != 65
                    or int(live[peer.task_id]["compute_progress"]["completed_batches"]) != 1):
                raise RuntimeError("wrong live set, share or progress")
        if request(cli, "sessions").get("tasks") or len(request(cli, "tasks")["tasks"]) != 4:
            raise RuntimeError("active view and history must remain separate")


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve())
