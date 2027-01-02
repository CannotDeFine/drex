"""Data goes straight to the Agent, and control still goes to the Controller."""

import argparse
from contextlib import ExitStack
import json
from pathlib import Path
import random
import signal
import struct
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from scripts.compute_demo import endpoint, service

CARD = "sim-custom:storage-card"
PARITY = "storage.xor-parity"
SLOW = "sim-custom:fixture"


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def eventually(check, message):
    deadline = time.monotonic() + 5
    while not check():
        require(time.monotonic() < deadline, message)
        time.sleep(0.05)


class Pool:
    def __init__(self, build, stack):
        self.build, self.stack = build, stack
        address = endpoint()
        self.target = f"--controller_address={address}"
        self.client = [build / "client/drex", self.target]
        self.controller = stack.enter_context(
            service([build / "controller/drex-controller", f"--listen_address={address}"], b"server.started"))

    def agent(self, node, device, *options, direct=None):
        listen = endpoint()
        if direct is not None:
            options = [*options, f"--direct_address={direct or listen}"]
        command = [self.build / "compute/drex-compute-agent", self.target, f"--node_id={node}", f"--device={device}",
                   f"--listen_address={listen}", *options]
        self.stack.enter_context(service(command, b"compute.ready"))
        return listen

    def run(self, *args, data=b"", code=0):
        result = subprocess.run([*self.client, *args], input=data, capture_output=True, timeout=30)
        require(result.returncode == code, f"{args}: exit {result.returncode}: {result.stderr.decode()}")
        return result

    def json(self, *args):
        return json.loads(self.run(*args, "--output=json").stdout)

    def idle(self):
        return all(int(group.get("reserved_slots", 0)) == 0 for group in self.json("capacity")["groups"])

    def received(self):
        """Bytes the Controller process has read so far, sockets included."""
        text = Path(f"/proc/{self.controller.pid}/io").read_text()
        return int(text.split("rchar:")[1].split()[0])


def check_paths(pool):
    """Same answers and the same account, whichever way the data went."""
    matrix = "2 -1 0 1 0 3\n" + "".join(f"{i} 1\n" for i in range(65))
    answers, accounts = [], []
    for path in ("direct", "relay"):
        result = pool.run("apply", "cpu", "65", "2", "3", "--node=cpu-1", f"--data_path={path}", "--timings",
                          data=matrix.encode())
        text = result.stderr.decode()
        require(f" data={path} " in text, f"wrong path: {text}")
        answers.append(result.stdout)
        progress = pool.json("status", text.split("task=")[1].split()[0])["compute_progress"]
        accounts.append({key: progress[key] for key in ("completed_batches", "input_bytes", "slices", "macs")})
        require(int(progress["compute_ns"]) > 0 and progress["timer"] == "host", f"missing time: {progress}")
    require(answers[0] == answers[1] and len(answers[0]) > 65, "the data path changed a result")
    require(accounts[0] == accounts[1], f"the data path changed the account: {accounts}")
    print(f"paths: identical results and accounting over both: {accounts[0]}")


def check_large(pool, config):
    """Payloads the relay refuses, without passing through the Controller."""
    shards = [random.Random(seed).randbytes(2 << 20) for seed in range(4)]
    data = b"".join(shards)
    call = ("call", CARD, PARITY, f"--config={config}", "--timings")
    before = pool.received()
    result = pool.run(*call, "--node=card-1", data=data)
    carried = pool.received() - before
    require(" data=direct" in result.stderr.decode(), result.stderr)
    parity = result.stdout
    rebuilt = pool.run(*call, "--node=card-1", data=b"".join([parity, *shards[1:]])).stdout
    require(rebuilt == shards[0], "a large call returned wrong data")
    require(carried < 200_000, f"the Controller carried {carried} bytes of a direct call")

    small = data[:800_000]
    before = pool.received()
    pool.run(*call, "--node=card-1", "--data_path=relay", data=small)
    relayed = pool.received() - before
    require(relayed > len(small), f"the byte counter of the Controller does not work: {relayed}")

    failed = pool.run(*call, "--node=card-1", "--data_path=relay", data=data, code=2)
    require(b"exceeds 1048576 bytes, the limit of the relayed data path" in failed.stderr, failed.stderr)
    failed = pool.run(*call, "--node=card-1", data=data + b"1234", code=2)
    require(b"exceeds 8 MiB" in failed.stderr, failed.stderr)
    print(f"large: {len(data) >> 20} MiB in one call, {carried} bytes of it seen by the Controller")


def check_output_limit(pool):
    """A small request can have an answer that is too large for the relay."""
    answer = pool.run("call", SLOW, "test.slow@3", data=bytes([254])).stdout
    require(answer == b"x" * (2 << 20), "wrong large output")
    failed = pool.run("call", SLOW, "test.slow@3", "--data_path=relay", data=bytes([254]), code=1)
    require(b"output exceeds 1 MiB" in failed.stderr, failed.stderr)


def check_fallback(pool, config):
    """An address that does not work costs a moment, not the session."""
    for node, reason in (("card-closed", b""), ("card-wrong", b"does not hold the compute session"),
                         ("card-relay", b"offers no direct address")):
        call = ("call", CARD, PARITY, f"--config={config}", "--timings", f"--node={node}")
        result = pool.run(*call, data=b"12345678")
        require(result.stdout == bytes(a ^ b ^ c ^ d for a, b, c, d in zip(b"12", b"34", b"56", b"78")), result.stdout)
        require(b" data=relay" in result.stderr, f"{node}: {result.stderr}")
        failed = pool.run(*call, "--data_path=direct", data=b"12345678", code=1)
        require(b"no direct data path to " + node.encode() in failed.stderr and reason in failed.stderr, failed.stderr)
    eventually(pool.idle, "a refused path kept its device")
    print("fallback: closed, wrong and missing addresses use the relay, or fail when direct is required")


def check_cancel(pool):
    """The Controller still ends a session whose data it does not see."""
    command = [*pool.client, "call", SLOW, "test.slow@3", "--weight=50", "--print_task_id", "--data_path=direct"]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as slow:
        try:
            slow.stdin.write(bytes([250]))
            slow.stdin.close()
            task = slow.stderr.readline().decode().strip().partition("=")[2]
            eventually(lambda: pool.json("status", task)["state"] == "TASK_STATE_RUNNING", "the session did not start")
            time.sleep(0.2)
            pool.run("cancel", task)
            require(slow.wait(timeout=3) == 1, "cancellation did not reach a direct call")
        finally:
            slow.kill()
    eventually(pool.idle, "a canceled session kept its device")
    print("cancel: ends a direct call that is already running")


def check_renewal(pool):
    """A short lease outlives its first window because the Controller extends it."""
    command = [*pool.client, "apply", "cpu", "1", "1", "1", "--node=cpu-1", "--weight=50", "--renew_seconds=3",
               "--data_path=direct", "--timings"]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          text=True, bufsize=1) as client:
        try:
            client.stdin.write("3\n")
            for value in range(1, 12):
                client.stdin.write(f"{value}\n")
                client.stdin.flush()
                require(client.stdout.readline().split() == [str(3 * value)], "wrong result on a renewed lease")
                time.sleep(0.4)
            client.stdin.close()
            require(client.wait(timeout=5) == 0, "the renewed session failed")
        finally:
            client.kill()
    print("renewal: a 3 s lease served direct calls for more than 4 s")


def check_rejections(pool):
    agent = [pool.build / "compute/drex-compute-agent", pool.target, "--node_id=bad", f"--listen_address={endpoint()}"]
    for options, message in ((["--direct_address=0.0.0.0:9"], "clients can reach"),
                             (["--direct_address=nowhere"], "must be HOST:PORT"),
                             (["--device=sim-npu", "--direct_address=10.0.0.1:9"], "private loopback pool")):
        result = subprocess.run([*agent, *options], text=True, capture_output=True, timeout=10)
        require(result.returncode == 1 and message in result.stderr, f"{options}: {result.stderr}")
    failed = pool.run("apply", "cpu", "1", "1", "1", "--data_path=fast", data=b"1 1", code=2)
    require(b"auto, direct or relay" in failed.stderr, failed.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("--compiler", default="cc")
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    with tempfile.TemporaryDirectory(prefix="drex-direct-") as directory, ExitStack() as stack:
        work = Path(directory)
        library = work / "xor_parity.so"
        subprocess.run([args.compiler, "-std=c11", "-O2", "-shared", "-fPIC", f"-I{ROOT / 'compute'}", "-o", library,
                        ROOT / "examples/operators/xor_parity.c"], check=True, timeout=60)
        config = work / "parity.cfg"
        config.write_bytes(struct.pack("<I", 4))
        pool = Pool(args.build.resolve(), stack)
        cpu = pool.agent("cpu-1", "cpu", "--max_sessions=2", direct="")
        card = f"--operators={library}"
        pool.agent("card-1", CARD, card, direct="")
        pool.agent("card-closed", CARD, card, direct="127.0.0.1:1")
        pool.agent("card-wrong", CARD, card, direct=cpu)
        pool.agent("card-relay", CARD, card)
        pool.agent("slow-1", SLOW, f"--operators={args.fixture.resolve()}", "--max_sessions=2", direct="")
        check_paths(pool)
        check_large(pool, config)
        check_output_limit(pool)
        check_fallback(pool, config)
        check_cancel(pool)
        check_renewal(pool)
        check_rejections(pool)
        require(pool.idle(), "sessions left behind")


if __name__ == "__main__":
    main()
