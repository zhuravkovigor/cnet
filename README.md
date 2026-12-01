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

HTTP routes match by method and exact path. A `GET` route also handles `HEAD` when no explicit `HEAD` route exists. The server reads `Content-Length` and chunked request bodies incrementally. The request header section and decoded request body each have an 8 KiB limit. Handlers build responses with up to 8 KiB of buffered body data. Each TCP or HTTP server uses a single event loop.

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

`make bench` builds optimized CNet, Go, and Rust echo servers and benchmarks them locally. It requires `go`, `rustc`, `taskset`, and at least two available logical CPUs. Each server runs on one logical CPU, while the load generator uses other CPUs. The Go implementation uses one goroutine per connection, and the Rust implementation uses one standard-library thread per connection. The client verifies each response, measures latency, and counts completed round trips. The CSV reports medians across trials for throughput, latency, server CPU usage, and RSS.

```sh
make bench BENCH_ARGS='--connections 1 16 --size 64 --seconds 2 --trials 3'
```

The first local run used an Intel Core i7-13620H with GCC 15.3, Go 1.27.4, and Rust 1.85.1. Each result is the median of three trials.

| Connections | CNet, round trips/s | Go, round trips/s | Rust, round trips/s |
| ---: | ---: | ---: | ---: |
| 1 | 49,517 | 46,620 | 45,442 |
| 16 | 136,400 | 117,497 | 102,893 |

The benchmark measures TCP round trips over loopback with one request in flight per connection. Measuring HTTP latency and throughput at a fixed request rate requires a separate benchmark.
