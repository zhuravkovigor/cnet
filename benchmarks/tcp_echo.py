import argparse
import concurrent.futures
import contextlib
import os
import select
import socket
import statistics
import subprocess
import time
from pathlib import Path


@contextlib.contextmanager
def echo_server(command, cpu, diagnostics=None):
    with subprocess.Popen(
        ["taskset", "-c", str(cpu), *command],
        env=dict(os.environ, GOMAXPROCS="1"),
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    ) as server:
        try:
            if not select.select([server.stdout], [], [], 5)[0]:
                raise RuntimeError("echo server did not report its port")
            line = server.stdout.readline()
            if not line:
                raise RuntimeError(f"echo server failed to start: {server.stderr.read().decode()}")
            yield server.pid, int(line)
        finally:
            if server.poll() is None:
                server.terminate()
            try:
                _, stderr = server.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()
                _, stderr = server.communicate()
            if diagnostics is not None:
                diagnostics.append(stderr.decode(errors="replace"))
                if server.returncode != 0:
                    raise RuntimeError(f"instrumented server exit status {server.returncode}")


def measure_connection(port, size, start, end, affinity):
    os.sched_setaffinity(0, affinity)
    payload = bytes(range(256)) * (size // 256) + bytes(range(size % 256))
    buffer = memoryview(bytearray(size))
    samples = []
    with socket.create_connection(("127.0.0.1", port), timeout=5) as connection:
        while (before := time.monotonic_ns()) < end:
            connection.sendall(payload)
            received = 0
            while received < size:
                count = connection.recv_into(buffer[received:])
                if count == 0:
                    raise RuntimeError("server truncated the echo")
                received += count
            after = time.monotonic_ns()
            if buffer != payload:
                raise RuntimeError("server returned different data")
            if before >= start and after <= end:
                samples.append(after - before)
    return samples


def cpu_ticks(pid):
    with open(f"/proc/{pid}/stat") as status:
        fields = status.read().rsplit(")", 1)[1].split()
    return int(fields[11]) + int(fields[12])


def resident_kib(pid):
    with open(f"/proc/{pid}/status") as status:
        for line in status:
            if line.startswith("VmRSS:"):
                return int(line.split()[1])
    raise RuntimeError("server RSS is unavailable")


def measure(command, workloads, seconds, server_cpu, client_cpus, worker=measure_connection,
            report=None):
    diagnostics = [] if report is not None else None
    with echo_server(command, server_cpu, diagnostics) as (pid, port):
        with concurrent.futures.ProcessPoolExecutor(max_workers=len(workloads)) as pool:
            start = time.monotonic_ns() + 1_000_000_000
            end = start + int(seconds * 1_000_000_000)
            jobs = [pool.submit(worker, port, workload, start, end, client_cpus)
                    for workload in workloads]
            time.sleep(max(0, (start - time.monotonic_ns()) / 1_000_000_000))
            before = cpu_ticks(pid)
            results = [job.result() for job in jobs]
            after = cpu_ticks(pid)
            rss = resident_kib(pid)
    samples = sorted(sample for result in results for sample in result)
    if not samples:
        raise RuntimeError("load generator collected no samples")
    if report is not None:
        samples = report(samples, diagnostics[0])
    p50, p95, p99 = (samples[int((len(samples) - 1) * quantile)] / 1000
                     for quantile in (0.50, 0.95, 0.99))
    cpu_pct = 100 * (after - before) / os.sysconf("SC_CLK_TCK") / seconds
    return len(samples) / seconds, p50, p95, p99, cpu_pct, rss


def benchmark_cpus():
    cores = {}
    for cpu in sorted(os.sched_getaffinity(0)):
        topology = Path(f"/sys/devices/system/cpu/cpu{cpu}/topology")
        package = (topology / "physical_package_id").read_text().strip()
        core = (topology / "core_id").read_text().strip()
        cores.setdefault((package, core), cpu)
    cpus = list(cores.values())
    if len(cpus) < 2:
        raise RuntimeError("benchmark requires available CPUs on at least two physical cores")
    return cpus[0], cpus[1:5]


def run(args):
    server_cpu, client_cpus = benchmark_cpus()
    print(f"Server CPU {server_cpu}, client CPUs {client_cpus}, {args.size} bytes per round trip",
          flush=True)
    servers = [("CNet", [args.cnet, "0"]), ("Go", [args.go]), ("Rust", [args.rust])]
    print("connections,implementation,msg/s,p50_us,p95_us,p99_us,server_cpu_pct,rss_KiB", flush=True)
    for count in args.connections:
        measurements = {name: [] for name, _ in servers}
        for trial in range(args.trials):
            shift = trial % len(servers)
            for name, command in servers[shift:] + servers[:shift]:
                result = measure(command, [args.size] * count, args.seconds, server_cpu, client_cpus)
                measurements[name].append(result)
        for name, _ in servers:
            medians = [statistics.median(values) for values in zip(*measurements[name])]
            print(f"{count},{name}," + ",".join(f"{value:.2f}" for value in medians), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("cnet")
    parser.add_argument("go")
    parser.add_argument("rust")
    parser.add_argument("--seconds", type=float, default=2)
    parser.add_argument("--trials", type=int, default=3)
    parser.add_argument("--connections", type=int, nargs="+", default=[1, 16])
    parser.add_argument("--size", type=int, default=64)
    args = parser.parse_args()
    if args.seconds <= 0 or args.trials <= 0 or args.size <= 0 or any(n <= 0 for n in args.connections):
        parser.error("duration, trials, size and connection counts must be positive")
    run(args)
