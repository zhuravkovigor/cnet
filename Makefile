GCC ?= gcc-15
CLANG ?= clang-22
CLANG_FORMAT ?= clang-format-22
PYTHON ?= python3
GO ?= go
RUSTC ?= rustc
CARGO ?= cargo
ifeq ($(origin CC),default)
CC := $(GCC)
endif

PROFILE_FLAGS ?= -O2 -g
IO_URING ?= 0
URING_CPPFLAGS ?=
URING_LIBS ?= -luring
ifeq ($(IO_URING),1)
BUILD_DIR ?= build/uring/release
BACKEND_CPPFLAGS := -DCNET_IO_URING_ENABLED $(URING_CPPFLAGS)
BACKEND_LIBS := $(URING_LIBS)
else
BUILD_DIR ?= build/release
endif
C23_FLAGS := -std=c23 -pedantic-errors
WARNINGS := -Wall -Wextra -Werror -Wformat=2 -Wformat-security -Wconversion \
	-Wsign-conversion -Wshadow -Wstrict-prototypes -Wmissing-prototypes \
	-Wcast-qual -Wcast-align -Wwrite-strings -Wundef -Wvla -Wswitch-enum \
	-Wdouble-promotion -Wpointer-arith -Wbad-function-cast
COMPILE_FLAGS = $(CPPFLAGS) $(BACKEND_CPPFLAGS) -Iinclude $(CFLAGS) $(C23_FLAGS) $(WARNINGS) $(PROFILE_FLAGS)
SANITIZER_FLAGS := -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined \
	-fno-sanitize-recover=all
SANITIZER_ENV := ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:quarantine_size_mb=16 \
	UBSAN_OPTIONS=halt_on_error=1
SOURCES := $(sort $(wildcard src/*.c) $(wildcard examples/*.c))
HEADERS := $(sort $(wildcard include/cnet/*.h src/*.h examples/*.h))
LIBRARY := $(BUILD_DIR)/libcnet.a
ECHO := $(BUILD_DIR)/tcp-echo
HTTP := $(BUILD_DIR)/http-server
LIB_OBJECTS := $(BUILD_DIR)/src/tcp.o $(BUILD_DIR)/src/http.o $(BUILD_DIR)/src/http_parser.o
OBJECTS := $(LIB_OBJECTS) $(BUILD_DIR)/examples/tcp_echo.o $(BUILD_DIR)/examples/http_server.o

.PHONY: all test format format-check check check-gcc check-clang verify hooks \
	stress-smoke stress stress-tcp stress-http sanitizer-build bench bench-cnet bench-http bench-http-cnet bench-http-timing \
	test-io-uring bench-http-backends

all: $(ECHO) $(HTTP)

$(BUILD_DIR)/%.o: %.c Makefile
	@mkdir -p "$(@D)"
	$(CC) $(COMPILE_FLAGS) -MMD -MP -c "$<" -o "$@"

$(LIBRARY): $(LIB_OBJECTS)
	$(AR) rcs "$@" $^

$(ECHO): $(BUILD_DIR)/examples/tcp_echo.o $(LIBRARY)
	$(CC) $(PROFILE_FLAGS) $(LDFLAGS) $^ $(LDLIBS) $(BACKEND_LIBS) -o "$@"

$(HTTP): $(BUILD_DIR)/examples/http_server.o $(LIBRARY)
	$(CC) $(PROFILE_FLAGS) $(LDFLAGS) $^ $(LDLIBS) $(BACKEND_LIBS) -o "$@"

test: $(ECHO) $(HTTP)
	$(PYTHON) tests/tcp_echo.py "$(ECHO)"
	$(PYTHON) tests/http_server.py "$(HTTP)"

test-io-uring:
	CNET_IO_BACKEND=io_uring $(MAKE) IO_URING=1 BUILD_DIR=build/uring/test test

format:
	$(CLANG_FORMAT) -i $(SOURCES) $(HEADERS)

format-check:
	$(CLANG_FORMAT) --dry-run --Werror $(SOURCES) $(HEADERS)

check-gcc:
	$(MAKE) CC="$(GCC)" BUILD_DIR=build/check-gcc \
		PROFILE_FLAGS='-O2 -g -fanalyzer -Wcast-align=strict -Warray-bounds=2 -Wstrict-overflow=2 -Wduplicated-cond -Wduplicated-branches -Wlogical-op -Wformat-overflow=2 -Wformat-truncation=2' test

check-clang:
	$(MAKE) CC="$(CLANG)" BUILD_DIR=build/check-clang \
		PROFILE_FLAGS='-O2 -g -Warray-bounds -Wconditional-uninitialized -Wimplicit-fallthrough -Wextra-semi' test
	@set -e; for source in $(SOURCES); do \
		$(CLANG) $(COMPILE_FLAGS) --analyze -Xanalyzer -analyzer-werror -o /dev/null "$$source"; \
	done

check: format-check check-gcc check-clang

sanitizer-build:
	$(MAKE) CC="$(CLANG)" BUILD_DIR=build/sanitized PROFILE_FLAGS='$(SANITIZER_FLAGS)' all

stress-smoke: sanitizer-build
	$(SANITIZER_ENV) $(PYTHON) tests/tcp_echo.py build/sanitized/tcp-echo --stress-seconds 2
	$(SANITIZER_ENV) $(PYTHON) tests/http_server.py build/sanitized/http-server

STRESS_SECONDS ?= 300
stress: stress-tcp stress-http

stress-tcp: sanitizer-build
	$(SANITIZER_ENV) $(PYTHON) tests/tcp_echo.py build/sanitized/tcp-echo --stress-seconds "$(STRESS_SECONDS)"

stress-http: sanitizer-build
	$(SANITIZER_ENV) $(PYTHON) tests/http_server.py build/sanitized/http-server --stress-seconds "$(STRESS_SECONDS)"

verify: check stress-smoke

build/bench/go-echo: benchmarks/echo.go
	@mkdir -p "$(@D)"
	$(GO) build -o "$@" "$<"

build/bench/rust-echo: benchmarks/echo.rs
	@mkdir -p "$(@D)"
	$(RUSTC) -C opt-level=3 -o "$@" "$<"

BENCH_ARGS ?=
bench-cnet:
	$(MAKE) BUILD_DIR=build/bench/cnet PROFILE_FLAGS='-O3 -DNDEBUG' build/bench/cnet/tcp-echo

bench: bench-cnet build/bench/go-echo build/bench/rust-echo
	$(PYTHON) benchmarks/tcp_echo.py build/bench/cnet/tcp-echo build/bench/go-echo build/bench/rust-echo $(BENCH_ARGS)

build/bench/go-http: benchmarks/http.go
	@mkdir -p "$(@D)"
	$(GO) build -o "$@" "$<"

build/bench/axum/release/cnet-axum-bench: benchmarks/axum/Cargo.toml benchmarks/axum/Cargo.lock benchmarks/axum/src/main.rs
	$(CARGO) build --release --locked --manifest-path benchmarks/axum/Cargo.toml --target-dir build/bench/axum

bench-http-cnet:
	$(MAKE) BUILD_DIR=build/bench/cnet PROFILE_FLAGS='-O3 -DNDEBUG' build/bench/cnet/http-server

bench-http: bench-http-cnet build/bench/go-http build/bench/axum/release/cnet-axum-bench
	$(PYTHON) benchmarks/http_bench.py build/bench/cnet/http-server build/bench/go-http \
		build/bench/axum/release/cnet-axum-bench $(BENCH_ARGS)

bench-http-timing:
	$(MAKE) BUILD_DIR=build/bench/timing PROFILE_FLAGS='-O3 -DNDEBUG -DCNET_HTTP_TIMING' build/bench/timing/http-server
	$(PYTHON) benchmarks/http_bench.py build/bench/timing/http-server --diagnostics \
		--scenarios json --rates 15000 --seconds 5 $(BENCH_ARGS)

bench-http-backends:
	$(MAKE) IO_URING=1 BUILD_DIR=build/uring/bench PROFILE_FLAGS='-O3 -DNDEBUG' build/uring/bench/http-server
	$(PYTHON) benchmarks/http_bench.py build/uring/bench/http-server --compare-backends \
		--scenarios json --rates 25000 30000 $(BENCH_ARGS)

hooks:
	git config --local core.hooksPath .githooks

-include $(OBJECTS:.o=.d)
