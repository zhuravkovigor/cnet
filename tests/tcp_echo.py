import argparse
import concurrent.futures
import contextlib
import select
import socket
import struct
import subprocess
import time
from pathlib import Path


def connect(port):
    return socket.create_connection(("127.0.0.1", port), timeout=5)


def read_exact(client, size):
    received = bytearray()
    while len(received) < size:
        chunk = client.recv(size - len(received))
        if not chunk:
            raise AssertionError("server closed before the full echo arrived")
        received.extend(chunk)
    return received


def check_echo(port):
    with connect(port) as client:
        for payload in (b"hello", bytes(range(256)) * 256, b"another request"):
            client.sendall(payload)
            assert read_exact(client, len(payload)) == payload
        client.sendall(b"last message")
        client.shutdown(socket.SHUT_WR)
        assert read_exact(client, len(b"last message")) == b"last message"
        assert client.recv(1) == b"", "server did not close after end of input"


def reset_connection(port):
    with connect(port) as client:
        client.sendall(b"discard this connection")
        client.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))


def check_slow_reader(port):
    with connect(port) as client:
        client.setblocking(False)
        block = b"x" * 65536
        sent = 0
        while sent < 16 * 1024 * 1024:
            try:
                sent += client.send(block)
            except BlockingIOError:
                break
        else:
            raise AssertionError("slow client never experienced backpressure")

        # A stalled connection must leave the event loop available to others.
        check_echo(port)
        client.settimeout(5)
        client.shutdown(socket.SHUT_WR)
        remaining = sent
        while remaining:
            chunk = client.recv(min(remaining, len(block)))
            assert chunk and chunk == block[: len(chunk)], "slow connection lost echoed data"
            remaining -= len(chunk)
        assert client.recv(1) == b"", "slow connection did not close"


def fd_count(pid):
    return sum(1 for _ in Path(f"/proc/{pid}/fd").iterdir())


def wait_for_baseline(pid, baseline):
    deadline = time.monotonic() + 5
    while (count := fd_count(pid)) != baseline:
        if time.monotonic() >= deadline:
            raise AssertionError(f"server holds {count} descriptors, expected {baseline}")
        time.sleep(0.01)


def resident_kib(pid):
    for line in Path(f"/proc/{pid}/status").read_text().splitlines():
        if line.startswith("VmRSS:"):
            return int(line.split()[1])
    raise AssertionError("server RSS is unavailable")


def churn(port, deadline):
    cycles = 0
    while time.monotonic() < deadline:
        started = time.monotonic()
        check_echo(port)
        reset_connection(port)
        cycles += 1
        # Bound loopback port churn so the test can run with TCP reuse disabled.
        pause = min(started + 0.02, deadline) - time.monotonic()
        if pause > 0:
            time.sleep(pause)
    return cycles


def exercise(server, port, seconds):
    baseline = fd_count(server.pid)
    check_echo(port)
    reset_connection(port)
    wait_for_baseline(server.pid, baseline)
    if seconds == 0:
        return

    check_slow_reader(port)
    exercise_waves(server, port, seconds, baseline, churn, "TCP echo/reset")


def exercise_waves(server, port, seconds, baseline, workload, name):
    start = time.monotonic()
    deadline = start + seconds
    warmup = min(seconds / 2, max(1, seconds / 10))
    samples = []
    cycles = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
        while (now := time.monotonic()) < deadline:
            next_sample = min(now + 1, deadline)
            jobs = [pool.submit(workload, port, next_sample) for _ in range(4)]
            cycles += sum(job.result() for job in jobs)
            wait_for_baseline(server.pid, baseline)
            if time.monotonic() - start >= warmup:
                samples.append(resident_kib(server.pid))

    # Allow allocator and sanitizer overhead after warmup, while catching sustained growth.
    if cycles == 0 or not samples:
        raise AssertionError("stress run did not complete a workload wave after warm-up")
    low, high = min(samples), max(samples)
    if high - low > 32 * 1024:
        raise AssertionError(f"server RSS varied by more than 32 MiB: {low}–{high} KiB")
    print(f"Stress: {cycles} {name} cycles, descriptors returned to {baseline}, "
          f"RSS KiB {low}–{high} after warm-up")


@contextlib.contextmanager
def running_server(binary, *options):
    server = subprocess.Popen([binary, "0", *options], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        if not select.select([server.stdout], [], [], 5)[0]:
            raise AssertionError("server did not start within 5 seconds")
        line = server.stdout.readline()
        assert line, "server did not report its port"
        yield server, int(line)
    finally:
        if server.poll() is None:
            server.terminate()
        try:
            _, stderr = server.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
            _, stderr = server.communicate()
            raise AssertionError("server did not stop cleanly")
        if server.returncode != 0 or stderr:
            raise AssertionError(f"server exit status {server.returncode}: {stderr.decode(errors='replace')}")


def run(binary, seconds):
    with running_server(binary) as (server, port):
        exercise(server, port, seconds)
        with contextlib.ExitStack() as clients:
            for _ in range(8):
                client = clients.enter_context(connect(port))
                client.sendall(b"open until shutdown")
                read_exact(client, len(b"open until shutdown"))
            server.terminate()
            server.wait(timeout=5)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("--stress-seconds", type=int, default=0)
    args = parser.parse_args()
    if args.stress_seconds < 0:
        parser.error("--stress-seconds must be nonnegative")
    run(args.binary, args.stress_seconds)
