import argparse
import http.client
import math
import os
import statistics
import time

from tcp_echo import benchmark_cpus, measure


PAYLOAD = bytes(range(256)) * 4
SCENARIOS = {
    "plaintext": ("GET", "/hello", None, "text/plain; charset=utf-8", b"Hello, CNet!\n"),
    "json": ("GET", "/json", None, "application/json", b'{"message":"Hello, CNet!","id":23}'),
    "post": ("POST", "/echo", PAYLOAD, "application/octet-stream", PAYLOAD),
}


def round_trip(connection, scenario):
    method, path, body, content_type, expected = SCENARIOS[scenario]
    headers = {"Content-Type": content_type} if body is not None else {}
    connection.request(method, path, body=body, headers=headers)
    response = connection.getresponse()
    data = response.read()
    if (response.status != 200 or response.version != 11 or response.will_close or
            response.getheader("Content-Type") != content_type or data != expected):
        raise RuntimeError(f"{scenario}: unexpected HTTP response with status {response.status}")


def measure_http(port, workload, start, end, affinity):
    scenario, rate, slot, stride, diagnostics = workload
    os.sched_setaffinity(0, affinity)
    samples = []
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    try:
        # Establish and exercise the same keep-alive connection before measurement.
        while time.monotonic_ns() < start - 10_000_000:
            round_trip(connection, scenario)
            time.sleep(0.01)
        while (scheduled := start + slot * 1_000_000_000 // rate) < end:
            waiting = scheduled - time.monotonic_ns()
            if waiting > 0:
                time.sleep(waiting / 1_000_000_000)
            dispatched = time.monotonic_ns()
            if dispatched >= end:
                break
            round_trip(connection, scenario)
            completed = time.monotonic_ns()
            if completed <= end:
                elapsed = completed - scheduled
                if diagnostics:
                    samples.append((elapsed, dispatched - scheduled, completed - dispatched))
                else:
                    samples.append(elapsed)
            slot += stride
    finally:
        connection.close()
    return samples


def report_timing(samples, stderr):
    total, dispatch, round_trip = zip(*samples)
    tail_start = len(samples) * 99 // 100
    tail_dispatch = [delay * 100 / elapsed for elapsed, delay, _ in samples[tail_start:]]
    print("timing_stage,count,p99_us,max_us", flush=True)
    for name, values in (("client_dispatch", dispatch), ("client_round_trip", round_trip)):
        values = sorted(values)
        p99 = values[(len(values) - 1) * 99 // 100]
        print(f"{name},{len(values)},{p99 / 1000:.2f},{values[-1] / 1000:.2f}", flush=True)
    stages = set()
    for line in stderr.splitlines():
        if line.startswith("CNET_HTTP_TIMING,"):
            _, name, count, p99, maximum = line.split(",")
            stages.add(name)
            print(f"server_{name},{count},{int(p99) / 1000:.2f},{int(maximum) / 1000:.2f}",
                  flush=True)
    if stages != {"handler", "service_to_queue", "queue_to_socket"}:
        raise RuntimeError("server did not provide complete diagnostics")
    print(f"Median dispatch share within slowest 1%: {statistics.median(tail_dispatch):.1f}%",
          flush=True)
    return total


def run(args):
    server_cpu, clients = benchmark_cpus()
    servers = [("CNet", [args.cnet, "0"])]
    if not args.diagnostics:
        servers.extend([("Go", [args.go]), ("axum", [args.axum])])
    print(f"Server CPU {server_cpu}, client CPUs {clients}, {args.connections} connections",
          flush=True)
    print("scenario,target_req/s,implementation,req/s,p50_us,p95_us,p99_us,"
          "server_cpu_pct,rss_KiB,missed_pct", flush=True)
    for scenario in args.scenarios:
        for rate in args.rates:
            workloads = [(scenario, rate, slot, args.connections, args.diagnostics)
                         for slot in range(args.connections)]
            results = {name: [] for name, _ in servers}
            for trial in range(args.trials):
                shift = trial % len(servers)
                for name, command in servers[shift:] + servers[:shift]:
                    metrics = measure(command, workloads, args.seconds, server_cpu, clients,
                                      worker=measure_http,
                                      report=report_timing if args.diagnostics else None)
                    expected = math.ceil(rate * args.seconds)
                    completed = round(metrics[0] * args.seconds)
                    missed = 100 * max(0, expected - completed) / expected
                    results[name].append((*metrics, missed))
            for name, _ in servers:
                medians = (statistics.median(values) for values in zip(*results[name]))
                print(f"{scenario},{rate},{name}," +
                      ",".join(f"{value:.2f}" for value in medians), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("cnet")
    parser.add_argument("go", nargs="?")
    parser.add_argument("axum", nargs="?")
    parser.add_argument("--diagnostics", action="store_true")
    parser.add_argument("--connections", type=int, default=16)
    parser.add_argument("--rates", type=int, nargs="+", default=[5000, 15000])
    parser.add_argument("--scenarios", choices=SCENARIOS, nargs="+", default=list(SCENARIOS))
    parser.add_argument("--seconds", type=float, default=2)
    parser.add_argument("--trials", type=int, default=3)
    args = parser.parse_args()
    if not math.isfinite(args.seconds) or args.seconds < 0.1 or args.connections < 1 or args.trials < 1:
        parser.error("use at least one connection and trial and at least 0.1 seconds per trial")
    if any(rate < 1 or rate > 1_000_000_000 for rate in args.rates):
        parser.error("each rate must be between 1 and 1,000,000,000 requests per second")
    if not args.diagnostics and (args.go is None or args.axum is None):
        parser.error("provide Go and axum binaries for a comparison")
    run(args)
