import argparse
import http.client
import math
import os
import statistics
import time

from tcp_echo import measure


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
    scenario, rate, slot, stride = workload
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
            if time.monotonic_ns() >= end:
                break
            round_trip(connection, scenario)
            completed = time.monotonic_ns()
            if completed <= end:
                samples.append(completed - scheduled)
            slot += stride
    finally:
        connection.close()
    return samples


def run(args):
    affinity = sorted(os.sched_getaffinity(0))
    if len(affinity) < 2:
        raise RuntimeError("benchmark requires at least two available logical CPUs")
    server_cpu, clients = affinity[0], affinity[1:5]
    servers = [("CNet", [args.cnet, "0"]), ("Go", [args.go]), ("axum", [args.axum])]
    print(f"Server CPU {server_cpu}, client CPUs {clients}, {args.connections} connections",
          flush=True)
    print("scenario,target_req/s,implementation,req/s,p50_us,p95_us,p99_us,"
          "server_cpu_pct,rss_KiB,missed_pct", flush=True)
    for scenario in args.scenarios:
        for rate in args.rates:
            workloads = [(scenario, rate, slot, args.connections)
                         for slot in range(args.connections)]
            results = {name: [] for name, _ in servers}
            for trial in range(args.trials):
                shift = trial % len(servers)
                for name, command in servers[shift:] + servers[:shift]:
                    metrics = measure(command, workloads, args.seconds, server_cpu, clients,
                                      worker=measure_http)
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
    parser.add_argument("go")
    parser.add_argument("axum")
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
    run(args)
