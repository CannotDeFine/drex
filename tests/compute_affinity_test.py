"""Dedicated Agents must account for CPUs from their own permitted set."""

from contextlib import ExitStack, contextmanager
import os
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(root / "python"), str(root / "scripts")]
from compute_demo import endpoint, service
from compute_scenario import request
from drex import Linear


@contextmanager
def restricted(cpus):
    previous = os.sched_getaffinity(0)
    os.sched_setaffinity(0, cpus)
    try:
        yield
    finally:
        os.sched_setaffinity(0, previous)


def run(build):
    address = endpoint()
    target = f"--controller_address={address}"
    cli = [build / "client/drex", target]
    controller = [build / "controller/drex-controller", f"--listen_address={address}"]
    cpus = sorted(os.sched_getaffinity(0))
    selected = cpus[-1:] if len(cpus) < 3 else [cpus[-3], cpus[-1]]
    with service(controller, b"server.started"), ExitStack() as stack:
        agent = [build / "compute/drex-compute-agent", target, "--device=cpu", "--node_id=restricted"]
        # Only change the child Agent's inherited mask, not the Controller
        # or any clients. Use non-contiguous IDs when the host permits.
        with restricted(selected):
            stack.enter_context(service([*agent, f"--max_sessions={len(selected)}",
                                         f"--listen_address={endpoint()}"], b"compute.ready"))
        node, = request(cli, "nodes")["nodes"]
        if node["node"].get("cpu_core_ids") != selected:
            raise RuntimeError(f"expected explicit permitted CPU IDs {selected}")
        for i, cpu in enumerate(selected):
            worker = stack.enter_context(Linear("cpu", [3], inputs=1, outputs=1, executable=cli[0],
                                                controller=address, weight=100 // len(selected)))
            if worker([i + 1])[0] != (i + 1) * 3 or worker.status()["allocation"]["cpu_core_ids"] != [cpu]:
                raise RuntimeError(f"unexpected session allocation, wanted CPU {cpu}")
        with restricted(cpus[-1:]):
            over = subprocess.run([*agent, "--max_sessions=2", f"--listen_address={endpoint()}"],
                                  capture_output=True, text=True, timeout=7)
        if not over.returncode or "exceeds the compute Agent CPU affinity" not in over.stderr:
            raise RuntimeError("Agent must reject too many host slots for its allowed CPU mask")
        print(f"CPU placement {selected}; oversubscription rejected")


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve())
