"""Higher priority wins admission without changing an active owner's share."""

from contextlib import ExitStack
import json
from pathlib import Path
import select
import signal
import subprocess
import sys
import time

from compute_sharing_test import Stream, read_line

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from compute_pool import local_pool
from compute_scenario import request


def interrupt_submission(client, controller):
    # Delay a real SubmitTask response until *after* SIGTERM. The first
    # input is larger than a pipe so that the CLI has installed its signal
    # handlers and started reading before we interrupt it.
    command = [*client, "apply", "cpu", "512", "512", "1", "--f32", "--print_task_id"]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as child:
        try:
            controller.send_signal(signal.SIGSTOP)
            try:
                child.stdin.write(bytes(4 * 512 * 513))
                child.stdin.flush()
                time.sleep(0.08)
                child.terminate()
                time.sleep(0.04)
            finally:
                controller.send_signal(signal.SIGCONT)
            output, log = child.communicate(timeout=4)
            if child.returncode != 143 or output or not log.startswith(b"submitted=compute-"):
                raise RuntimeError(f"missed acknowledgement during shutdown: {child.returncode}, {log}")
            task = log.splitlines()[0].split(b"=", 1)[1].decode()
            # The Agent confirms cancellation asynchronously after the client exits.
            until = time.monotonic() + 3
            while (state := request(client, "status", task)["state"]) == "TASK_STATE_CANCELING":
                if time.monotonic() >= until:
                    break
                time.sleep(0.025)
            if state != "TASK_STATE_CANCELED":
                raise RuntimeError("interrupted submission retained a reservation")
        finally:
            if child.poll() is None:
                child.kill()


def run(build, device):
    with local_pool(build, [device], 1) as (client, _, services), ExitStack() as stack:
        if device == "cpu":
            interrupt_submission(client, services[0])

        def start(priority, value, *flags):
            s = Stream(client, device, 100, f"local-{device}", f"--priority={priority}", *flags)
            stack.callback(s.close)
            s.send(f"1 0 {value} 0")
            return s

        def waiting(count, priority):
            until = time.monotonic() + 3
            while time.monotonic() < until:
                row, = json.loads(subprocess.check_output(
                    [*client, "capacity", "--output=json"], timeout=5))["groups"]
                if (int(row.get("pending_sessions", 0)) == count
                        and row.get("highest_pending_priority", 0) == priority):
                    return
                time.sleep(0.025)
            raise RuntimeError(f"unexpected queue: {row}")

        owner = start(0, 5)
        owner.check(5)
        for args in (["compute", device], ["matmul", device, "1", "1", "1"],
                     ["apply", device, "1", "1", "1"], ["search", device, "1", "1", "1"]):
            busy = subprocess.run([*client, *args, "--try_now"], input="1 1", timeout=4,
                                  capture_output=True, text=True)
            if busy.returncode != 6 or busy.stdout or "free slot" not in busy.stderr:
                raise RuntimeError(f"could not distinguish busy capacity: {busy}")
        waiting(0, 0)
        interrupted = start(9, 4, "--print_task_id", "--queue_seconds=300")
        waiting(1, 9)
        notice = read_line(interrupted.process.stderr)
        if not notice.startswith("submitted=compute-"):
            raise RuntimeError(f"missing submission ID while queued: {notice}")
        query = [*client, "status", notice.split("=", 1)[1], "--output=json"]
        queued = json.loads(subprocess.check_output(query, timeout=5))
        if (queued["state"] != "TASK_STATE_PENDING" or "free slot" not in queued["status_message"]
                or queued["spec"]["compute_queue_seconds"] != 300):
            raise RuntimeError(f"wrong task or missing queue diagnosis: {queued}")
        interrupted.process.terminate()
        if interrupted.process.wait(timeout=4) != 143:
            raise RuntimeError("queued client failed to handle termination")
        waiting(0, 0)
        if json.loads(subprocess.check_output(query, timeout=5))["state"] != "TASK_STATE_CANCELED":
            raise RuntimeError("interruption did not cancel the reported task")
        background = start(1, 6, "--queue_seconds=20")
        waiting(1, 1)
        if device == "cpu":
            # The original request must stay live beyond the legacy 5s
            # limit. Its ordinary-priority peer still times out at 5s.
            before = time.monotonic()
            brief = subprocess.run([*client, "compute", device], timeout=10,
                                   text=True, capture_output=True)
            if (brief.returncode == 0 or brief.stdout or time.monotonic() - before < 4.8 or
                    ("after 5s" not in brief.stderr and "timed out" not in brief.stderr)):
                raise RuntimeError(f"incorrect default queue timeout: {brief}")
            waiting(1, 1)
            if background.process.poll() is not None:
                raise RuntimeError("extended acquisition ended at default timeout")
        interactive = start(8, 7)
        waiting(2, 8)
        owner.send("8 0")
        owner.check(8)
        owner.finish()
        ready, _, _ = select.select([background.process.stdout, interactive.process.stdout], [], [], 5)
        if ready != [interactive.process.stdout]:
            raise RuntimeError("first waiting task ran ahead of the higher priority task")
        interactive.check(7)
        waiting(1, 1)
        interactive.finish()
        background.check(6)
        background.finish()
        waiting(0, 0)
        subprocess.check_output([*client, "compute", device, "--try_now"], timeout=6)
        invalid = subprocess.run([*client, "compute", device, "--priority=10"],
                                 text=True, capture_output=True, timeout=5)
        if invalid.returncode != 2 or invalid.stdout:
            raise RuntimeError("invalid priority was not rejected")
        for options in (["--queue_seconds=301"], ["--queue_seconds=1", "--try_now"]):
            invalid = subprocess.run([*client, "compute", device, *options], timeout=5, capture_output=True)
            if invalid.returncode != 2 or invalid.stdout:
                raise RuntimeError("invalid queue options were not rejected")


if __name__ == "__main__":
    run(Path(sys.argv[1]), sys.argv[2])
