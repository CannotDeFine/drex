"""Stop only the launcher and verify that it reaps its own service processes."""

import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time


def check(client, sig, ready):
    with tempfile.TemporaryFile() as log, subprocess.Popen(
            [client, "pool", "--reference"], stdout=log, stderr=log, start_new_session=True) as pool:
        children = Path(f"/proc/{pool.pid}/task/{pool.pid}/children")
        deadline = time.monotonic() + 20
        try:
            while time.monotonic() < deadline and pool.poll() is None:
                pids = children.read_text().split()
                running = b"export DREX_CONTROLLER_ADDRESS=" in os.pread(log.fileno(), 65536, 0)
                if (ready and running and len(pids) == 6) or (not ready and pids and not running):
                    break
                time.sleep(0.01)
            else:
                raise RuntimeError("did not reach expected pool startup stage")
            # Start a fresh session so no child receives the launcher's signal directly.
            pool.send_signal(sig)
            if pool.wait(timeout=12) != 0:
                raise RuntimeError(f"unexpected launcher status {pool.returncode}")
            if any(Path("/proc", pid).exists() for pid in pids):
                raise RuntimeError(f"unreaped service after {sig.name}: {pids}")
            print(f"{sig.name} ready={ready} reaped={len(pids)}")
        except BaseException:
            print(os.pread(log.fileno(), 65536, 0).decode(errors="replace"), file=sys.stderr)
            # Only this test's isolated session, including any surviving children.
            try:
                os.killpg(pool.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            raise


if __name__ == "__main__":
    for operation, stage in [(signal.SIGTERM, False), (signal.SIGTERM, True),
                             (signal.SIGHUP, True), (signal.SIGINT, True)]:
        check(Path(sys.argv[1]), operation, stage)
