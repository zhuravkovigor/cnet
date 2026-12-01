#define _POSIX_C_SOURCE 200809L
#include "server_options.h"
#include <cnet/http.h>
#include <limits.h>
#include <string.h>

static cnet_status hello(const cnet_http_request *request, cnet_http_response *response,
                         void *context)
{
    (void)request;
    return cnet_http_response_text(response, 200, context);
}

static cnet_status echo(const cnet_http_request *request, cnet_http_response *response,
                        void *context)
{
    (void)context;
    const cnet_http_slice body = cnet_http_request_body(request);
    return cnet_http_response_bytes(response, 200, "application/octet-stream", body.data,
                                    body.length);
}

static cnet_status read_stream(void *context, void *buffer, size_t capacity, size_t *written)
{
    size_t *remaining = context;
    *written = *remaining < capacity ? *remaining : capacity;
    memset(buffer, 'x', *written);
    *remaining -= *written;
    return CNET_OK;
}

static cnet_status stream(const cnet_http_request *request, cnet_http_response *response,
                          void *context)
{
    (void)request;
    (void)context;
    size_t *remaining = malloc(sizeof(*remaining));
    if (remaining == nullptr) {
        return CNET_ERROR;
    }
    *remaining = 8 * 1024 * 1024;
    const cnet_status result = cnet_http_response_stream(response, 200, "application/octet-stream",
                                                         read_stream, free, remaining);
    if (result != CNET_OK) {
        free(remaining);
    }
    return result;
}

static cnet_status json(const cnet_http_request *request, cnet_http_response *response,
                        void *context)
{
    (void)request;
    const int *id = context;
    char body[64];
    const int length =
        snprintf(body, sizeof(body), "{\"message\":\"Hello, CNet!\",\"id\":%d}", *id);
    if (length < 0 || (size_t)length >= sizeof(body)) {
        return CNET_ERROR;
    }
    return cnet_http_response_bytes(response, 200, "application/json", body, (size_t)length);
}

static cnet_status serve(cnet_http_server *server, uint16_t port)
{
    static char greeting[] = "Hello, CNet!\n";
    static int id = 23;
    if (cnet_http_route(server, CNET_HTTP_GET, "/hello", hello, greeting) != CNET_OK ||
        cnet_http_route(server, CNET_HTTP_POST, "/echo", echo, nullptr) != CNET_OK ||
        cnet_http_route(server, CNET_HTTP_GET, "/stream", stream, nullptr) != CNET_OK ||
        cnet_http_route(server, CNET_HTTP_GET, "/json", json, &id) != CNET_OK ||
        cnet_http_listen(server, "127.0.0.1", port) != CNET_OK ||
        cnet_http_bound_port(server, &port) != CNET_OK || !publish_port(port)) {
        return CNET_ERROR;
    }
    while (stopping == 0) {
        if (cnet_http_poll(server, 100) != CNET_OK) {
            return CNET_ERROR;
        }
    }
    return CNET_OK;
}

int main(int argc, char *argv[])
{
    int timeout_ms = 0;
    if (argc == 3) {
        char *end;
        errno = 0;
        const long value = strtol(argv[2], &end, 10);
        if (errno != 0 || end == argv[2] || *end != '\0' || value <= 0 || value > INT_MAX) {
            fputs("TIMEOUT_MS must be a positive integer\n", stderr);
            return EXIT_FAILURE;
        }
        timeout_ms = (int)value;
        --argc;
    }
    uint16_t port;
    cnet_io_backend backend;
    if (!server_options(argc, argv, &port) || !server_backend(&backend)) {
        return EXIT_FAILURE;
    }
    cnet_http_server *server = cnet_http_server_create_with_backend(backend);
    if (server == nullptr) {
        perror("HTTP server creation");
        return EXIT_FAILURE;
    }
    const cnet_http_timeouts timeouts = {timeout_ms, timeout_ms, timeout_ms};
    cnet_status result = CNET_OK;
    if (timeout_ms != 0) {
        result = cnet_http_set_timeouts(server, timeouts);
    }
    if (result == CNET_OK) {
        result = serve(server, port);
    }
    if (result != CNET_OK) {
        perror("HTTP server");
    }
    cnet_http_server_destroy(server);
    return result == CNET_OK ? EXIT_SUCCESS : EXIT_FAILURE;
}
