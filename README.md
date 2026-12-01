# CNet

CNet is an ISO C23 networking library for Linux. The public headers [cnet/tcp.h](include/cnet/tcp.h) and [cnet/http.h](include/cnet/http.h) define the nonblocking TCP and HTTP/1.1 server APIs and document how long data passed to callbacks remains valid.

## Build

Install GNU Make, GCC 15 or later, Clang 22 with the sanitizer runtimes, clang-format 22, and Python 3. The Makefile defaults to `gcc-15`, `clang-22`, and `clang-format-22`. Override those paths with `GCC`, `CLANG`, and `CLANG_FORMAT`.

```sh
make hooks
make
./build/release/http-server 8080
```

The HTTP example listens on `127.0.0.1`. `GET /hello` returns a greeting, and `POST /echo` returns the request body. Run `./build/release/tcp-echo 8080` to try the TCP echo server. Both examples accept port `0` to select an available port, print the bound port, and handle `SIGINT` and `SIGTERM`.

### Optional io_uring backend

Both backends use the Linux TCP stack and the same HTTP implementation. The default build uses epoll. To enable io_uring, install the liburing development package and build with `IO_URING=1`. The io_uring example build selects epoll unless you set `CNET_IO_BACKEND=io_uring`.

```sh
make IO_URING=1
CNET_IO_BACKEND=io_uring ./build/uring/release/http-server 8080
make test-io-uring
```

Applications can select a backend through `cnet_tcp_server_create_with_backend` or `cnet_http_server_create_with_backend`. An explicit io_uring request returns an error when the build or kernel cannot support it. The backend requires kernel support for extended ring arguments and lossless completion queues. It submits asynchronous accept, receive, and send operations. Each connection has at most one active operation, and its buffers remain valid until completion.

Compare both backends in the same binary with the same load settings:

```sh
make bench-http-backends BENCH_ARGS='--rates 15000 25000 30000 --seconds 3 --trials 3 --p99-budget-ms 20 --max-missed-pct 1'
```

On the local Linux 6.12 test host with liburing 2.9, both backends completed about 29,996 JSON requests/s at the 30,000 requests/s step. Median p99 was 6.06 ms for epoll and 45.78 ms for io_uring. Epoll met the budget in all trials at 30,000 requests/s, while io_uring passed through 25,000. Epoll remains the default.

HTTP routes match by method and exact path. A `GET` route also handles `HEAD` when no explicit `HEAD` route exists. The server reads `Content-Length` and chunked request bodies incrementally. The request header section and decoded request body each have an 8 KiB limit. Handlers build responses with up to 8 KiB of buffered body data. Each TCP or HTTP server uses a single event loop.

Both transport backends read HTTP input directly into the available part of the connection's parser buffer. The HTTP layer still compacts unconsumed bytes after a request and decodes chunked bodies into a separate buffer.

HTTP closes connections after 10 seconds for request headers, 30 seconds for the request body, or 15 seconds waiting for the next request or for a response to drain. These are elapsed-time limits. Receiving another fragment does not extend a deadline. Set the limits with `cnet_http_set_timeouts` before listening. The example accepts an optional second argument in milliseconds to set all three limits.

Use `cnet_http_response_stream` to send a chunked HTTP/1.1 response larger than the buffered body limit. CNet requests up to 8 KiB from the producer after the previous chunk drains from the send queue. The producer runs on the event loop and must return promptly. A successful read of zero bytes ends the stream. A producer error closes the connection. CNet calls the optional release callback once when it finishes with the context. The example endpoint `GET /stream` sends 8 MiB.

## Checks

| Command | Purpose |
| --- | --- |
| `make format` | Format C source files |
| `make check` | Check formatting, build with strict GCC and Clang diagnostics, run static analysis, and run TCP and HTTP integration tests |
| `make stress-smoke` | Run a short TCP stress test and the HTTP tests with ASan, UBSan, and LSan |
| `make verify` | Run `make check` and `make stress-smoke` |
| `make stress` | Run the extended local TCP and HTTP stress tests for 300 seconds each |
| `make stress-tcp` / `make stress-http` | Run one extended test locally |

Run `make stress-http STRESS_SECONDS=60` to try the extended HTTP test. Four concurrent workers send pipelined keep-alive requests, upload chunked bodies, and read or interrupt streamed responses. The TCP test covers slow readers and connection resets. Both tests check that open file descriptors return to baseline after each wave. They fail if the server's RSS varies by more than 32 MiB after warm-up or a sanitizer reports an error on shutdown. GitHub Actions runs the short checks through `make verify`.

`make hooks` enables the versioned `pre-push` hook in the current clone. The hook runs `make verify` in a separate worktree for each distinct commit being pushed. GitHub Actions runs `make verify` on pull requests and pushes to `main`. To enforce checks on GitHub, protect `main` and require pull requests and a passing `Verify C23` check.

## TCP echo benchmark

`make bench` builds optimized CNet, Go, and Rust echo servers and benchmarks them locally. It requires `go`, `rustc`, `taskset`, and available CPUs on at least two physical cores. Each server runs on one logical CPU. The load generator uses one logical CPU on each of up to four separate physical cores. The Go implementation uses one goroutine per connection, and the Rust implementation uses one standard-library thread per connection. The client verifies each response, measures latency, and counts completed round trips. The CSV reports medians across trials for throughput, latency, server CPU usage, and RSS.

```sh
make bench BENCH_ARGS='--connections 1 16 --size 64 --seconds 2 --trials 3'
```

The first local run used an Intel Core i7-13620H with GCC 15.3, Go 1.27.4, and Rust 1.85.1. Each result is the median of three trials.

| Connections | CNet, round trips/s | Go, round trips/s | Rust, round trips/s |
| ---: | ---: | ---: | ---: |
| 1 | 49,517 | 46,620 | 45,442 |
| 16 | 136,400 | 117,497 | 102,893 |

The benchmark measures TCP round trips over loopback with one request in flight per connection.

## HTTP benchmark

Run the fixed-rate HTTP/1.1 benchmark with GNU Make, Go 1.22 or later, Cargo with Rust 1.85 or later, Python 3, and taskset.

~~~sh
make bench-http BENCH_ARGS='--connections 16 --rates 5000 15000 --seconds 2 --trials 3'
~~~

CNet, Go net/http, and Rust axum serve the same plaintext response, serialize the same JSON object, and echo the same 1 KiB POST body. Each server gets one logical CPU. The loopback client uses separate physical cores and maintains persistent connections with one request in flight per connection. Cargo.lock pins the axum benchmark dependencies.

The results show median completed requests per second, p50/p95/p99 latency, server CPU usage, RSS, and the percentage of scheduled requests unfinished at the end of the measurement window. Latency includes time spent waiting behind earlier requests on the same connection and is reported for completed requests. Unexpected HTTP responses fail the run. The default rates measure latency at equal load. To estimate sustainable throughput, increase the rates until requests are missed or the latency budget is exceeded, and confirm that the load generator has spare capacity.

The first run on an Intel Core i7-13620H used GCC 15.3, Go 1.27.4, and Rust 1.85.1 with axum 0.8.9. At 15,000 scheduled requests/s, all implementations completed about 14,995 requests/s. The table shows the median p99 across three two-second trials per scenario.

| Scenario | CNet p99 (ms) | Go p99 (ms) | axum p99 (ms) |
| --- | ---: | ---: | ---: |
| Plaintext | 2.47 | 10.44 | 15.79 |
| JSON | 14.95 | 11.80 | 7.22 |
| POST | 10.37 | 14.72 | 14.44 |

At 5,000 requests/s, Go had the lowest plaintext p99 and axum had the lowest JSON and POST p99. The original TCP and HTTP baselines predate physical-core isolation. On the test host, one load-generator CPU shared the server's physical core through simultaneous multithreading.

A JSON follow-up at 15,000 requests/s used three five-second trials per implementation. All three completed about 14,998 requests/s in both configurations. The ranking changed between runs, so use repeated runs on a quiet host before attributing the p99 differences to JSON serialization.

| CPU placement | CNet p99 (ms) | Go p99 (ms) | axum p99 (ms) |
| --- | ---: | ---: | ---: |
| Original placement | 10.96 | 8.92 | 26.16 |
| Separate physical cores | 29.31 | 11.92 | 24.00 |

### HTTP latency diagnostics

`make bench-http-timing` builds an instrumented CNet server and runs three five-second JSON trials at 15,000 requests/s by default. Set `BENCH_ARGS` to override the rate, duration, or trial count.

The client records dispatch delay from the planned send time to the start of the HTTP call, then records round-trip time through response validation. For the slowest 1% of completed requests, it reports the median share of latency spent before dispatch. The server records handler time, final parsing and response construction through enqueue, and the time from enqueue until the response is handed to the TCP socket. Server percentiles are upper bounds from power-of-two histogram buckets and include warm-up. They do not include time waiting for the initial socket read or delivery to the client. Instrumentation is compiled out of the regular build.

Run `make bench-http-timing BENCH_ARGS='--trace --seconds 3'` to correlate client and server timestamps on one connection. The trace shows its slowest completed request, the two immediately preceding requests, and the longest round trip among up to 32 preceding requests. The server keeps the most recent 8,192 tagged responses. Dispatch-to-read includes client-side request preparation, socket delivery, and any time before the server reads the request. Socket-to-completion includes client delivery and validation.

For epoll, the trace also splits out time from the return of `epoll_wait` to the start of `recv`, and from `recv` to delivery of the bytes to HTTP. The first interval measures dispatch inside a ready-event batch. It excludes any wait before `epoll_wait` returned. The report separates successful reads at the first and last event positions in multi-event batches. Other backends report these epoll-specific fields as unavailable.

In an alternating local comparison of direct HTTP reads on epoll, each row is the median of three three-second runs with 16 connections. Both versions completed about 14,998 and 29,996 requests/s at the respective rates.

| Scheduled JSON req/s | Previous p99 (ms) | Direct-read p99 (ms) | Previous server CPU | Direct-read server CPU |
| ---: | ---: | ---: | ---: | ---: |
| 15,000 | 2.50 | 2.87 | 16.0% | 15.0% |
| 30,000 | 7.75 | 5.13 | 29.3% | 28.7% |

In three instrumented trials at 30,000 requests/s, the p99 upper bound for epoll dispatch was 16–66 microseconds across all reads, 0.51–1.02 microseconds at the first event position, and 262 microseconds at the last position. In the slowest traced request on the tagged connection from each trial, this step took 0.06–22.11 microseconds, while client dispatch delay was 8.30–9.66 milliseconds.

#### Compare at a latency budget

```sh
make bench-http BENCH_ARGS='--scenarios json --rates 10000 15000 25000 30000 35000 40000 --seconds 3 --trials 3 --p99-budget-ms 20 --max-missed-pct 1'
```

The benchmark reports the highest tested rate that met both limits in every trial, together with the passing rates. A zero denotes that no tested rate passed. This reports a result on the specified rate grid. A server that passes the highest rate still needs higher-rate trials to establish its limit.

In the local JSON comparison with 16 connections, CNet and axum met a 20 ms p99 and 1% unfinished-request budget in every trial at all tested rates through 25,000 requests/s. Go also passed at 30,000. At 35,000, CNet's median p99 was 12.19 ms, but at least one trial exceeded the budget. The 30,000 and 35,000 steps were measured in a separate session with the same configuration.

A separate alternating comparison at 15,000 requests/s measured a median p99 of 3.30 ms before the CNet `sendmsg` change and 3.24 ms after it. These short trials did not establish a repeatable speedup from that change alone.

In the first instrumented JSON run, the three trials showed a median dispatch share of 98.1% to 99.6% within the slowest 1% of requests. Server-side p99 was at most 2.05 microseconds in the handler, 16.38 microseconds from final parsing through enqueue, and 65.53 microseconds from enqueue through socket write. Dispatch includes waiting for an earlier response on the same connection, so this measurement alone cannot identify what started the backlog.

#### Effect of connection count

An instrumented JSON sweep held the target at 15,000 requests/s and rotated the connection counts across nine five-second trials. The server used one physical core and the client used four other physical cores. Values below are medians across three trials per connection count.

| Connections | Completed req/s | End-to-end p99 (ms) | Dispatch p99 (ms) | Unfinished (%) |
| ---: | ---: | ---: | ---: | ---: |
| 16 | 14,997.6 | 4.13 | 3.20 | 0.02 |
| 32 | 14,995.2 | 52.18 | 50.06 | 0.03 |
| 64 | 14,991.2 | 31.78 | 27.53 | 0.06 |

Across the nine trials, the handler p99 upper bound stayed at or below 4.10 microseconds. The load generator uses one Python process per connection, so this sweep increases both the number of connections and the number of client processes. A follow-up with a fixed number of client workers is needed to isolate the effect of connection count.

```sh
for connections in 16 32 64 32 64 16 64 16 32; do
    make bench-http-timing BENCH_ARGS="--connections $connections --trials 1" || break
done
```
