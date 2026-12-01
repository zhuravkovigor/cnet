import argparse
import contextlib
import time

from tcp_echo import connect, exercise_waves, fd_count, running_server, wait_for_baseline


HELLO = b"GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n"
STREAM = b"GET /stream HTTP/1.1\r\nHost: localhost\r\n\r\n"
GREETING = b"Hello, CNet!\n"
POST = b"POST /echo HTTP/1.1\r\nHost: localhost\r\n"


def response(stream, head=False):
    status_line = stream.readline().split(maxsplit=2)
    assert len(status_line) >= 2 and status_line[0] == b"HTTP/1.1", status_line
    headers = {}
    while (line := stream.readline()) != b"\r\n":
        assert line.endswith(b"\r\n"), line
        field, value = line.split(b":", 1)
        headers[field.lower()] = value.strip()
    size = 0 if head else int(headers.get(b"content-length", b"0"))
    body = stream.read(size)
    assert len(body) == size
    return int(status_line[1]), headers, body


def check_pipeline(port):
    with connect(port) as client, client.makefile("rb") as stream:
        head = b"HEAD /hello?q=1 HTTP/1.1\r\nHost: localhost\r\n\r\n"
        absolute = b"GET http://localhost/hello?term=C%32%33 HTTP/1.1\r\nHost: localhost\r\n\r\n"
        client.sendall(head + absolute + HELLO * 220)
        status, headers, body = response(stream, head=True)
        assert status == 200 and int(headers[b"content-length"]) == len(GREETING) and body == b""
        assert headers[b"date"].endswith(b" GMT")
        for _ in range(221):
            assert response(stream)[::2] == (200, GREETING)
        client.sendall(b"GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: ClOsE\r\n\r\n")
        status, headers, body = response(stream)
        assert status == 200 and body == GREETING and headers[b"connection"] == b"close"
        assert stream.read(1) == b""


def check_bodies(port):
    with connect(port) as client, client.makefile("rb") as stream:
        payload = bytes(range(256)) * 32
        client.sendall(POST + b"Content-Length: 8192\r\nExpect: 100-continue\r\n\r\n")
        assert response(stream)[0] == 100
        client.sendall(payload[:1700])
        client.sendall(payload[1700:] + HELLO)
        assert response(stream)[::2] == (200, payload)
        assert response(stream)[::2] == (200, GREETING)

        chunks = (POST + b"Transfer-Encoding: Chunked\r\n\r\n",
                  b"4; charset=\"a\\\"b\"\r", b"\n\x00a\xffb\r\n3\r\n", b"cat\r\n0\r\n",
                  b"X-Trailer: done\r", b"\n\r\n" + HELLO)
        for chunk in chunks:
            client.sendall(chunk)
            time.sleep(0.003)
        assert response(stream)[::2] == (200, b"\x00a\xffbcat")
        assert response(stream)[::2] == (200, GREETING)


def check_errors(port):
    with connect(port) as client, client.makefile("rb") as stream:
        client.sendall(b"GET /missing HTTP/1.1\r\nHost: localhost\r\n\r\n" + POST + b"\r\n")
        assert response(stream)[0] == 404
        assert response(stream)[0] == 200
        client.sendall(b"POST /hello HTTP/1.1\r\nHost: localhost\r\n\r\n")
        status, headers, _ = response(stream)
        assert status == 405 and headers[b"allow"] == b"GET, HEAD"

    cases = (
        (b"GET /hello HTTP/1.1\r\n\r\n", 400),
        (b"GET /hello HTTP/1.0\r\n\r\n", 505),
        (b"GET /hello HTTP/1.1\r\nHost: localhost\r\nX-Large: " + b"x" * 8200 + b"\r\n\r\n", 431),
        (POST + b"Content-Length: 8193\r\n\r\n", 413),
        (POST + b"Content-Length: 0\r\nContent-Length: 1\r\n\r\n", 400),
        (POST + b"Transfer-Encoding: chunked\r\nContent-Length: 0\r\n\r\n", 400),
        (POST + b"Transfer-Encoding: chunked\r\n\r\n1\r\nx!\r\n", 400),
        (POST + b"Expect: something-else\r\n\r\n", 417),
    )
    for request, expected in cases:
        with connect(port) as client, client.makefile("rb") as stream:
            client.sendall(request)
            status, headers, _ = response(stream)
            assert status == expected and headers[b"connection"] == b"close", (status, expected)


def check_json(port):
    with connect(port) as client, client.makefile("rb") as wire:
        client.sendall(b"GET /json HTTP/1.1\r\nHost: localhost\r\n\r\n")
        status, headers, body = response(wire)
        assert status == 200 and headers[b"content-type"] == b"application/json"
        assert body == b'{"message":"Hello, CNet!","id":23}'


def read_stream(wire):
    total = 0
    while True:
        count = int(wire.readline(), 16)
        if count == 0:
            assert wire.read(2) == b"\r\n"
            break
        assert 0 < count <= 8192
        assert wire.read(count) == b"x" * count
        assert wire.read(2) == b"\r\n"
        total += count
    assert total == 8 * 1024 * 1024


def check_stream(port):
    with connect(port) as client, client.makefile("rb") as wire:
        client.sendall(STREAM + HELLO)
        status, headers, _ = response(wire, head=True)
        assert status == 200 and headers[b"transfer-encoding"] == b"chunked"
        assert b"content-length" not in headers
        # The first stream remains unread while another client completes a request.
        with connect(port) as other, other.makefile("rb") as other_wire:
            other.sendall(HELLO)
            assert response(other_wire)[::2] == (200, GREETING)
        read_stream(wire)
        assert response(wire)[::2] == (200, GREETING)
        client.sendall(STREAM.replace(b"GET ", b"HEAD ", 1) + HELLO)
        assert response(wire, head=True)[0] == 200
        assert response(wire)[::2] == (200, GREETING)
        client.sendall(STREAM)
        assert response(wire, head=True)[0] == 200
        # Closing while a producer is active must release its context.
    with connect(port) as client, client.makefile("rb") as wire:
        client.sendall(STREAM[:-2] + b"Connection: close\r\n\r\n")
        status, headers, _ = response(wire, head=True)
        assert status == 200 and headers[b"connection"] == b"close"
        read_stream(wire)
        assert wire.read(1) == b""


def run(binary):
    with running_server(binary) as (server, port):
        baseline = fd_count(server.pid)
        check_pipeline(port)
        check_bodies(port)
        check_errors(port)
        check_json(port)
        check_stream(port)
        for _ in range(64):
            with connect(port) as client:
                client.sendall(POST + b"Content-Length: 8192\r\n\r\naborted")
        wait_for_baseline(server.pid, baseline)
        with contextlib.ExitStack() as clients:
            for _ in range(8):
                clients.enter_context(connect(port)).sendall(POST)
            server.terminate()
            server.wait(timeout=5)
        print("HTTP/1.1: routing, pipelining, body framing and shutdown passed")

    with running_server(binary, "500") as (server, port):
        baseline = fd_count(server.pid)
        with contextlib.ExitStack() as clients:
            headers = clients.enter_context(connect(port))
            headers.sendall(b"GET /hello HTTP/1.1\r\nHost: local")
            fixed = clients.enter_context(connect(port))
            fixed.sendall(POST + b"Content-Length: 4\r\n\r\na")
            chunked = clients.enter_context(connect(port))
            chunked.sendall(POST + b"Transfer-Encoding: chunked\r\n\r\n4\r\na")
            idle = clients.enter_context(connect(port))
            with idle.makefile("rb") as stream:
                idle.sendall(HELLO)
                assert response(stream)[::2] == (200, GREETING)
                for client in (fixed, chunked):
                    client.settimeout(1.5)
                idle.settimeout(1.5)
                for _ in range(4):
                    time.sleep(0.09)
                    headers.sendall(b"x")
                headers.settimeout(0.30)
                assert headers.recv(1) == b"", "partial headers kept the connection alive"
                assert fixed.recv(1) == b"", "partial fixed body kept the connection alive"
                assert chunked.recv(1) == b"", "partial chunk kept the connection alive"
                assert stream.read(1) == b"", "keep-alive connection did not expire"
            wait_for_baseline(server.pid, baseline)
        with connect(port) as client, client.makefile("rb") as stream:
            client.sendall(HELLO)
            assert response(stream)[::2] == (200, GREETING)
        print("HTTP/1.1: header, body and keep-alive deadlines released connections")


def stress_wave(port, deadline):
    cycles = 0
    while time.monotonic() < deadline:
        started = time.monotonic()
        with connect(port) as client, client.makefile("rb") as wire:
            post = POST + b"Transfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n"
            client.sendall(HELLO + post + STREAM)
            assert response(wire)[::2] == (200, GREETING)
            assert response(wire)[::2] == (200, b"abc")
            status, headers, _ = response(wire, head=True)
            assert status == 200 and headers[b"transfer-encoding"] == b"chunked"
            if cycles % 8 == 0:
                read_stream(wire)
                client.sendall(HELLO)
                assert response(wire)[::2] == (200, GREETING)
            else:
                count = int(wire.readline(), 16)
                assert 0 < count <= 8192 and wire.read(1) == b"x"
        cycles += 1
        pause = min(started + 0.05, deadline) - time.monotonic()
        if pause > 0:
            time.sleep(pause)
    return cycles


def stress(binary, seconds):
    with running_server(binary) as (server, port):
        baseline = fd_count(server.pid)
        exercise_waves(server, port, seconds, baseline, stress_wave, "HTTP keep-alive/stream")
        with connect(port) as client, client.makefile("rb") as wire:
            client.sendall(STREAM)
            assert response(wire, head=True)[0] == 200
            server.terminate()
            server.wait(timeout=5)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("--stress-seconds", type=int, default=0)
    args = parser.parse_args()
    if args.stress_seconds < 0:
        parser.error("--stress-seconds must be nonnegative")
    if args.stress_seconds:
        stress(args.binary, args.stress_seconds)
    else:
        run(args.binary)
