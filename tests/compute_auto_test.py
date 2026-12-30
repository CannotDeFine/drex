"""A single automatic target uses native capacity only, never an execution retry."""

from contextlib import nullcontext
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(root / "python"), str(root / "scripts")]
from compute_demo import service, endpoint
from compute_pool import local_pool
from compute_scenario import request
from drex import Linear, VectorIndex, NoCapacity
from python_compute_test import expect


def run(build, gpu):
    with local_pool(build, ["cpu", "sim-npu"], 1) as (cli, addr, _):
        opts = dict(controller=addr, executable=cli[0], renew_seconds=15)

        def run_cli(*args, text="", code=0):
            result = subprocess.run([*cli[:1], *args, cli[1]], input=text, text=True,
                                    timeout=10, capture_output=True)
            if result.returncode != code:
                raise RuntimeError(f"unexpected exit {result.returncode} for {args}: {result.stderr}")
            return result

        expect(ValueError, lambda: Linear("auto", [1], inputs=1, outputs=1, queue_seconds=3))
        run_cli("compute", "auto", "--queue_seconds=1", code=2)
        run_cli("compute", "auto", "--idle_only")
        run_cli("compute", "auto", "--min_tier=high", code=6)
        with Linear("auto", [3], inputs=1, outputs=1, **opts) as base:
            if base.device != "auto" or base([5])[0] != 15 or base.device != "cpu":
                raise RuntimeError("a lazy stream should report its actual target only after admission")
            with VectorIndex("auto", [1, 0], dimensions=2, **opts) as blocked:
                expect(NoCapacity, lambda: blocked([1, 0]))
            run_cli("compute", "auto", code=6)
        agent = [build / "compute/drex-compute-agent", cli[1], "--device=gpu", "--node_id=local-gpu",
                 "--max_sessions=2", f"--listen_address={endpoint()}"]
        with service(agent, b"compute.ready") if gpu else nullcontext():
            # Both devices advertise a full free share, but the first
            # candidate (exclusive CPU) cannot honor weight=50.
            weighted = run_cli("apply", "auto", "1", "1", "1", "--weight=50", "--print_task_id",
                               "--timings", text="2 7 8\n", code=0 if gpu else 6)
            if gpu:
                if (weighted.stdout.split() != ["14", "16"] or " device=gpu " not in weighted.stderr
                        or weighted.stderr.count("submitted=") != 1):
                    raise RuntimeError(f"unexpected automatic admission result: {weighted}")
            elif weighted.stdout or "submitted=" in weighted.stderr:
                raise RuntimeError("a refused candidate must not be reported as an active worker")
            history = request(cli, "tasks")["tasks"]
            refusals = [t for t in history if t["state"] == "TASK_STATE_CANCELED"]
            if (len(refusals) != 1 or "placement" in refusals[0] or "allocation" in refusals[0]
                    or refusals[0].get("compute_progress", {}).get("completed_batches")):
                raise RuntimeError(f"unexpected state after refusal: {refusals}")
            if gpu:
                for busy, available in [("cpu", "gpu"), ("gpu", "cpu")]:
                    with (Linear(busy, [1], inputs=1, outputs=1, prepare=True, **opts),
                          VectorIndex("auto", [1, 0], dimensions=2, prepare=True, **opts) as index):
                        if index.device != available or index([1, 0])[0]["index"] != 0:
                            raise RuntimeError("automatically selected the wrong kind")
                        run_cli("compute", "auto", code=6)
            for node in ("", "a" * 256, "\u8ba1" * 86):
                run_cli("compute", "auto", f"--node={node}", code=2)
                expect(ValueError, lambda: Linear("cpu", [1], node=node, inputs=1, outputs=1))
            run_cli("status", "--node=local-cpu", code=2)
            run_cli("compute", "auto", "--node=local-sim-npu", code=6)
            run_cli("compute", "cpu", "--try_now", "--node=not-registered", code=6)
            selected = "gpu" if gpu else "cpu"
            with VectorIndex("auto", [1, 0], dimensions=2, node="local-" + selected, **opts) as index:
                if index([1, 0])[0]["index"] != 0 or index.device != selected:
                    raise RuntimeError("node selection did not constrain native discovery")
                run_cli("compute", "auto", "--node=local-" + selected, code=6)
            if any(g.get("reserved_slots") or g.get("pending_sessions") for g in request(cli, "capacity")["groups"]):
                raise RuntimeError("leaked active or pending work")
            print(f"native-only selection, tier, occupied and declined cases verified; CUDA={gpu}")


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve(), sys.argv[2] == "gpu")
