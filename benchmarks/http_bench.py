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


def round_trip(connection, scenario, trace_id=0):
    method, path, body, content_type, expected = SCENARIOS[scenario]
    headers = {"Content-Type": content_type} if body is not None else {}
    if trace_id:
        headers["X-CNet-Trace"] = str(trace_id)
    connection.request(method, path, body=body, headers=headers)
    response = connection.getresponse()
    data = response.read()
    if (response.status != 200 or response.version != 11 or response.will_close or
            response.getheader("Content-Type") != content_type or data != expected):
        raise RuntimeError(f"{scenario}: unexpected HTTP response with status {response.status}")


def measure_http(port, workload, start, end, affinity):
    scenario, rate, slot, stride, diagnostics, trace = workload
    trace_connection = trace and slot == 0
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
            trace_id = slot // stride + 1 if trace_connection else 0
            round_trip(connection, scenario, trace_id)
            completed = time.monotonic_ns()
            if completed <= end:
                elapsed = completed - scheduled
                if diagnostics:
                    samples.append((elapsed, dispatched - scheduled, completed - dispatched,
                                    trace_id, dispatched))
                else:
                    samples.append(elapsed)
            slot += stride
    finally:
        connection.close()
    return samples


def report_timing(samples, stderr):
    total, dispatch, round_trip, _, _ = zip(*samples)
    tail_start = len(samples) * 99 // 100
    tail_dispatch = [sample[1] * 100 / sample[0] for sample in samples[tail_start:]]
    print("timing_stage,count,p99_us,max_us", flush=True)
    for name, values in (("client_dispatch", dispatch), ("client_round_trip", round_trip)):
        values = sorted(values)
        p99 = values[(len(values) - 1) * 99 // 100]
        print(f"{name},{len(values)},{p99 / 1000:.2f},{values[-1] / 1000:.2f}", flush=True)
    stages = set()
    traces = {}
    for line in stderr.splitlines():
        if line.startswith("CNET_HTTP_TIMING,"):
            _, name, count, p99, maximum = line.split(",")
            stages.add(name)
            print(f"server_{name},{count},{int(p99) / 1000:.2f},{int(maximum) / 1000:.2f}",
                  flush=True)
        elif line.startswith("CNET_HTTP_TRACE,"):
            trace_id, *timestamps = map(int, line.split(",")[1:])
            if len(timestamps) == 3:
                timestamps = [0, 0, *timestamps]
            traces[trace_id] = timestamps
    if not {"handler", "service_to_queue", "queue_to_socket"}.issubset(stages):
        raise RuntimeError("server did not provide complete diagnostics")
    print(f"Median dispatch share within slowest 1%: {statistics.median(tail_dispatch):.1f}%",
          flush=True)
    traced_samples = {sample[3]: sample for sample in samples if sample[3] in traces}
    if any(sample[3] for sample in samples):
        report_trace(traced_samples, traces)
    return total


def report_trace(samples, traces):
    if not samples:
        raise RuntimeError("server and client traces did not match")
    worst = max(samples, key=lambda trace_id: samples[trace_id][0])
    previous = [trace_id for trace_id in range(max(1, worst - 32), worst) if trace_id in samples]
    selected = {worst, *previous[-2:]}
    if previous:
        selected.add(max(previous, key=lambda trace_id: samples[trace_id][2]))
    print("trace_id,dispatch_delay_us,dispatch_to_read_us,epoll_batch_to_recv_us,"
          "recv_to_read_us,read_to_queue_us,"
          "queue_to_socket_us,socket_to_completion_us", flush=True)
    for trace_id in sorted(selected):
        _, delay, round_trip, _, dispatch = samples[trace_id]
        batch, recv, read, queued, sent = traces[trace_id]
        stages = (delay, read - dispatch, recv - batch if batch and recv else None,
                  read - recv if recv else None, queued - read, sent - queued,
                  dispatch + round_trip - sent)
        print(f"{trace_id}," + ",".join("n/a" if value is None else f"{value / 1000:.2f}"
                                      for value in stages), flush=True)


def run(args):
    server_cpu, clients = benchmark_cpus()
    servers = [("CNet", [args.cnet, "0"])]
    if args.compare_backends:
        servers = [(backend, ["env", f"CNET_IO_BACKEND={backend}", args.cnet, "0"])
                   for backend in ("epoll", "io_uring")]
    elif not args.diagnostics:
        servers.extend([("Go", [args.go]), ("axum", [args.axum])])
    print(f"Server CPU {server_cpu}, client CPUs {clients}, {args.connections} connections",
          flush=True)
    print("scenario,target_req/s,implementation,req/s,p50_us,p95_us,p99_us,"
          "server_cpu_pct,rss_KiB,missed_pct", flush=True)
    for scenario in args.scenarios:
        passing = {name: [] for name, _ in servers}
        for rate in args.rates:
            workloads = [(scenario, rate, slot, args.connections, args.diagnostics, args.trace)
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
                if args.p99_budget_ms is not None and all(
                    sample[3] <= args.p99_budget_ms * 1000 and sample[-1] <= args.max_missed_pct
                    for sample in results[name]
                ):
                    passing[name].append(rate)
        if args.p99_budget_ms is not None:
            for name, _ in servers:
                best = max(passing[name], default=0)
                print(f"budget,{scenario},{name},{best},"
                      f"passing_rates={'/'.join(map(str, passing[name]))}", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("cnet")
    parser.add_argument("go", nargs="?")
    parser.add_argument("axum", nargs="?")
    parser.add_argument("--diagnostics", action="store_true")
    parser.add_argument("--compare-backends", action="store_true")
    parser.add_argument("--trace", action="store_true", help="trace one connection in diagnostic mode")
    parser.add_argument("--p99-budget-ms", type=float)
    parser.add_argument("--max-missed-pct", type=float, default=1.0)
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
    if args.diagnostics and args.compare_backends:
        parser.error("--compare-backends requires a regular build")
    if not (args.diagnostics or args.compare_backends) and (args.go is None or args.axum is None):
        parser.error("provide Go and axum binaries for a comparison")
    if args.trace and not args.diagnostics:
        parser.error("--trace requires --diagnostics")
    if args.p99_budget_ms is not None and not 0 < args.p99_budget_ms < math.inf:
        parser.error("--p99-budget-ms must be finite and positive")
    if not 0 <= args.max_missed_pct <= 100:
        parser.error("--max-missed-pct must be between 0 and 100")
    run(args)
