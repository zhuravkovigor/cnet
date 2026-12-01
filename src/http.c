#define _POSIX_C_SOURCE 200809L
#include "http_internal.h"

#include "tcp_internal.h"
#include <errno.h>
#ifdef CNET_HTTP_TIMING
#include <inttypes.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { content_type_capacity = 128, response_header_capacity = 512 };

#ifdef CNET_HTTP_TIMING
enum { trace_capacity = 8192 };

typedef struct {
    uint32_t id;
    uint64_t batch_ns;
    uint64_t recv_ns;
    uint64_t read_ns;
    uint64_t queued_ns;
    uint64_t sent_ns;
} timing_trace;

typedef struct {
    uint64_t buckets[64];
    uint64_t count;
    uint64_t max;
} timing_histogram;

static void record_timing(timing_histogram *histogram, uint64_t start, uint64_t end)
{
    if (start == 0 || end < start) {
        return;
    }
    const uint64_t elapsed = end - start;
    size_t bucket = 0;
    for (uint64_t value = elapsed; value > 1; value >>= 1) {
        ++bucket;
    }
    ++histogram->buckets[bucket];
    ++histogram->count;
    if (elapsed > histogram->max) {
        histogram->max = elapsed;
    }
}

static void print_timing(const char *name, const timing_histogram *histogram)
{
    if (histogram->count == 0) {
        return;
    }
    const uint64_t rank = histogram->count - histogram->count / 100;
    uint64_t cumulative = 0;
    for (size_t bucket = 0; bucket < 64; ++bucket) {
        cumulative += histogram->buckets[bucket];
        if (cumulative >= rank) {
            const uint64_t upper = ((UINT64_C(1) << bucket) - 1) * 2 + 1;
            fprintf(stderr, "CNET_HTTP_TIMING,%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 "\n", name,
                    histogram->count, upper, histogram->max);
            return;
        }
    }
}
#endif

typedef struct http_route http_route;
struct http_route {
    http_route *next;
    cnet_http_method method;
    cnet_http_handler handler;
    void *context;
    char path[];
};

struct cnet_http_server {
    cnet_tcp_server *transport;
    http_route *routes;
    bool listening;
    bool stop;
    cnet_http_timeouts timeouts;
    time_t date_second;
    char date[48];
#ifdef CNET_HTTP_TIMING
    timing_histogram handler_time;
    timing_histogram service_time;
    timing_histogram queue_time;
    timing_histogram batch_to_recv;
    timing_histogram batch_first;
    timing_histogram batch_last;
    timing_trace traces[trace_capacity];
    size_t trace_count;
#endif
};

struct cnet_http_response {
    unsigned status;
    size_t length;
    char content_type[content_type_capacity];
    char body[http_body_limit];
    http_stream stream;
};

static cnet_status error_status(int error)
{
    errno = error;
    return CNET_ERROR;
}

cnet_http_method cnet_http_request_method(const cnet_http_request *request)
{
    return request->method;
}

cnet_http_slice cnet_http_request_path(const cnet_http_request *request) { return request->path; }

cnet_http_slice cnet_http_request_query(const cnet_http_request *request) { return request->query; }

cnet_http_slice cnet_http_request_body(const cnet_http_request *request) { return request->body; }

cnet_http_slice cnet_http_request_header(const cnet_http_request *request, const char *name)
{
    for (size_t index = 0; index < request->field_count; ++index) {
        if (http_slice_equal(request->fields[index].name, name, true)) {
            return request->fields[index].value;
        }
    }
    return (cnet_http_slice){0};
}

cnet_status cnet_http_response_bytes(cnet_http_response *response, unsigned status,
                                     const char *content_type, const void *body, size_t length)
{
    if (response->stream.read != nullptr) {
        return error_status(EALREADY);
    }
    if (status < 200 || status > 599 || content_type == nullptr ||
        (body == nullptr && length != 0) ||
        ((status == 204 || status == 205 || status == 304) && length != 0)) {
        return error_status(EINVAL);
    }
    const size_t type_length = strlen(content_type);
    if (length > sizeof(response->body) || type_length >= sizeof(response->content_type)) {
        return error_status(EMSGSIZE);
    }
    for (size_t index = 0; index < type_length; ++index) {
        const unsigned char byte = (unsigned char)content_type[index];
        if (byte < ' ' || byte >= 127) {
            return error_status(EINVAL);
        }
    }
    response->status = status;
    response->length = length;
    memcpy(response->content_type, content_type, type_length + 1);
    if (length != 0) {
        memcpy(response->body, body, length);
    }
    return CNET_OK;
}

cnet_status cnet_http_response_text(cnet_http_response *response, unsigned status, const char *text)
{
    if (text == nullptr) {
        return error_status(EINVAL);
    }
    return cnet_http_response_bytes(response, status, "text/plain; charset=utf-8", text,
                                    strlen(text));
}

cnet_status cnet_http_response_stream(cnet_http_response *response, unsigned status,
                                      const char *content_type, cnet_http_stream_read read,
                                      cnet_http_stream_release release, void *context)
{
    if (read == nullptr || status == 204 || status == 205 || status == 304) {
        return error_status(EINVAL);
    }
    const cnet_status result = cnet_http_response_bytes(response, status, content_type, nullptr, 0);
    if (result == CNET_OK) {
        response->stream = (http_stream){.read = read, .release = release, .context = context};
    }
    return result;
}

static void release_stream(http_stream *stream)
{
    const http_stream current = *stream;
    *stream = (http_stream){0};
    if (current.release != nullptr) {
        current.release(current.context);
    }
}

static const char *status_phrase(unsigned status)
{
    switch (status) {
    case 200:
        return "OK";
    case 201:
        return "Created";
    case 204:
        return "No Content";
    case 205:
        return "Reset Content";
    case 304:
        return "Not Modified";
    case 400:
        return "Bad Request";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 413:
        return "Content Too Large";
    case 414:
        return "URI Too Long";
    case 417:
        return "Expectation Failed";
    case 431:
        return "Request Header Fields Too Large";
    case 500:
        return "Internal Server Error";
    case 501:
        return "Not Implemented";
    case 505:
        return "HTTP Version Not Supported";
    default:
        return "";
    }
}

static const char *response_date(cnet_http_server *server)
{
    static const char *const weekdays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char *const months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                         "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const time_t now = time(nullptr);
    if (now == (time_t)-1) {
        return "";
    }
    if (server->date[0] != '\0' && now == server->date_second) {
        return server->date;
    }
    struct tm utc;
    if (gmtime_r(&now, &utc) == nullptr || utc.tm_year < -1900 || utc.tm_year > 8099 ||
        utc.tm_wday < 0 || utc.tm_wday > 6 || utc.tm_mon < 0 || utc.tm_mon > 11) {
        return "";
    }
    const int written = snprintf(server->date, sizeof(server->date),
                                 "Date: %s, %02d %s %04d %02d:%02d:%02d GMT\r\n",
                                 weekdays[utc.tm_wday], utc.tm_mday, months[utc.tm_mon],
                                 utc.tm_year + 1900, utc.tm_hour, utc.tm_min, utc.tm_sec);
    if (written < 0 || (size_t)written >= sizeof(server->date)) {
        server->date[0] = '\0';
    }
    server->date_second = now;
    return server->date;
}

static bool queue_response(cnet_http_server *server, cnet_tcp_connection *connection,
                           cnet_http_response *response, bool head, bool close, const char *allow)
{
    const bool length_allowed = response->status != 204 && response->status != 304;
    char content_length[48] = "";
    const bool streaming = response->stream.read != nullptr;
    if (streaming) {
        memcpy(content_length, "Transfer-Encoding: chunked\r\n",
               sizeof("Transfer-Encoding: chunked\r\n"));
    } else if (length_allowed) {
        const int written = snprintf(content_length, sizeof(content_length),
                                     "Content-Length: %zu\r\n", response->length);
        if (written < 0 || (size_t)written >= sizeof(content_length)) {
            return false;
        }
    }
    const char *date = response_date(server);
    char header[response_header_capacity];
    const bool has_type = response->content_type[0] != '\0';
    const bool has_allow = allow[0] != '\0';
    const int length = snprintf(
        header, sizeof(header), "HTTP/1.1 %u %s\r\n%s%s%s%s%s%s%s%s%s\r\n", response->status,
        status_phrase(response->status), date, content_length, has_type ? "Content-Type: " : "",
        response->content_type, has_type ? "\r\n" : "", has_allow ? "Allow: " : "", allow,
        has_allow ? "\r\n" : "", close ? "Connection: close\r\n" : "");
    if (length < 0 || (size_t)length >= sizeof(header)) {
        return false;
    }
    const size_t body_length = !head && !streaming && length_allowed ? response->length : 0;
#ifdef CNET_HTTP_TIMING
    http_parser *parser = cnet_tcp_connection_context(connection);
    parser->queued_ns = cnet_timing_now();
#endif
    if (cnet_tcp_send_pair(connection, header, (size_t)length, response->body, body_length) == -1) {
        return false;
    }
    if (close && (!streaming || head)) {
        cnet_tcp_close_after_send(connection);
    }
    return true;
}

static void allowed_methods(char *allow, unsigned mask)
{
    size_t offset = 0;
    for (size_t method = 0; method < CNET_HTTP_UNKNOWN; ++method) {
        if ((mask & (1U << method)) == 0) {
            continue;
        }
        if (offset != 0) {
            allow[offset++] = ',';
            allow[offset++] = ' ';
        }
        const char *name = http_method_names[method];
        const size_t length = strlen(name);
        memcpy(allow + offset, name, length);
        offset += length;
    }
    allow[offset] = '\0';
}

static const http_route *match_route(const cnet_http_server *server,
                                     const cnet_http_request *request, unsigned *allowed)
{
    const http_route *head_fallback = nullptr;
    for (const http_route *route = server->routes; route != nullptr; route = route->next) {
        if (!http_slice_equal(request->path, route->path, false)) {
            continue;
        }
        if (route->method == request->method) {
            return route;
        }
        *allowed |= 1U << route->method;
        if (route->method == CNET_HTTP_GET) {
            *allowed |= 1U << CNET_HTTP_HEAD;
            head_fallback = route;
        }
    }
    return request->method == CNET_HTTP_HEAD ? head_fallback : nullptr;
}

#ifdef CNET_HTTP_TIMING
static uint32_t request_trace_id(const cnet_http_request *request)
{
    const cnet_http_slice field = cnet_http_request_header(request, "X-CNet-Trace");
    if (field.length > 9) {
        return 0;
    }
    uint32_t id = 0;
    for (size_t index = 0; index < field.length; ++index) {
        const char digit = field.data[index];
        if (digit < '0' || digit > '9') {
            return 0;
        }
        id = id * 10 + (uint32_t)(digit - '0');
    }
    return id;
}
#endif

static bool advance(cnet_tcp_connection *connection, cnet_http_server *server)
{
    http_parser *parser = cnet_tcp_connection_context(connection);
    if (parser->length == 0) {
        return true;
    }
#ifdef CNET_HTTP_TIMING
    const uint64_t service_started = cnet_timing_now();
#endif
    const bool reading_headers =
        parser->phase == http_request_line || parser->phase == http_headers;
    const unsigned status = http_parse(parser);
    const bool reading_body = parser->phase != http_request_line && parser->phase != http_headers;
    if ((status == 0 || status == 100) && reading_headers && reading_body &&
        !cnet_tcp_set_deadline(connection, server->timeouts.body_ms)) {
        return false;
    }
    if (status == 0) {
        return true;
    }
    if (status == 100) {
        const char message[] = "HTTP/1.1 100 Continue\r\n\r\n";
        return cnet_tcp_send(connection, message, sizeof(message) - 1) == 0;
    }
    cnet_http_response response;
    response.status = status;
    response.length = 0;
    response.content_type[0] = '\0';
    response.stream = (http_stream){0};
    char allow[CNET_HTTP_UNKNOWN * 10] = "";
    const bool head = parser->request.method == CNET_HTTP_HEAD;
    const bool close = status != 200 || parser->request.close;
    if (status == 200) {
        unsigned allowed = 0;
        const http_route *route = match_route(server, &parser->request, &allowed);
        if (parser->request.method == CNET_HTTP_UNKNOWN) {
            response.status = 501;
        } else if (route != nullptr) {
            response.status = 0;
#ifdef CNET_HTTP_TIMING
            const uint64_t handler_started = cnet_timing_now();
#endif
            const cnet_status result = route->handler(&parser->request, &response, route->context);
#ifdef CNET_HTTP_TIMING
            record_timing(&server->handler_time, handler_started, cnet_timing_now());
#endif
            if (result != CNET_OK || response.status == 0) {
                release_stream(&response.stream);
                response.status = 500;
                response.length = 0;
                response.content_type[0] = '\0';
            }
        } else {
            response.status = allowed == 0 ? 404U : 405U;
            allowed_methods(allow, allowed);
        }
    }
#ifdef CNET_HTTP_TIMING
    parser->trace_id = status == 200 ? request_trace_id(&parser->request) : 0;
#endif
    const bool queued = queue_response(server, connection, &response, head, close, allow);
#ifdef CNET_HTTP_TIMING
    if (queued) {
        record_timing(&server->service_time, service_started, parser->queued_ns);
    }
#endif
    if (queued && !head && response.stream.read != nullptr) {
        parser->stream = response.stream;
        parser->stream.close = close;
    } else {
        release_stream(&response.stream);
    }
    if (queued && !close) {
        http_parser_consume(parser);
    }
    return queued && cnet_tcp_set_deadline(connection, server->timeouts.keep_alive_ms);
}

static bool http_open(cnet_tcp_connection *connection, void *context)
{
    const cnet_http_server *server = context;
    http_parser *parser = calloc(1, sizeof(*parser));
    cnet_tcp_connection_set_context(connection, parser);
    return parser != nullptr && cnet_tcp_set_deadline(connection, server->timeouts.headers_ms);
}

static void http_close(cnet_tcp_connection *connection, void *context)
{
    (void)context;
    http_parser *parser = cnet_tcp_connection_context(connection);
    if (parser != nullptr) {
        release_stream(&parser->stream);
        free(parser);
    }
}

static void *http_read_buffer(cnet_tcp_connection *connection, size_t *capacity)
{
    http_parser *parser = cnet_tcp_connection_context(connection);
    const size_t available = sizeof(parser->input) - parser->length;
    if (*capacity > available) {
        *capacity = available;
    }
    return parser->input + parser->length;
}

static bool http_data(cnet_tcp_connection *connection, const void *data, size_t length,
                      void *context)
{
    (void)data;
    cnet_http_server *server = context;
    http_parser *parser = cnet_tcp_connection_context(connection);
#ifdef CNET_HTTP_TIMING
    parser->read_ns = cnet_timing_now();
    const cnet_tcp_read_timing stamps = cnet_tcp_read_timestamps(connection);
    parser->batch_ns = stamps.batch_ns;
    parser->recv_ns = stamps.recv_ns;
    record_timing(&server->batch_to_recv, stamps.batch_ns, stamps.recv_ns);
    if (stamps.batch_count > 1) {
        if (stamps.batch_index == 0) {
            record_timing(&server->batch_first, stamps.batch_ns, stamps.recv_ns);
        } else if (stamps.batch_index + 1 == stamps.batch_count) {
            record_timing(&server->batch_last, stamps.batch_ns, stamps.recv_ns);
        }
    }
#endif
    if (parser->idle) {
        parser->idle = false;
        if (!cnet_tcp_set_deadline(connection, server->timeouts.headers_ms)) {
            return false;
        }
    }
    if (length > sizeof(parser->input) - parser->length) {
        cnet_http_response response = {.status = 413};
        return queue_response(server, connection, &response, false, true, "");
    }
    parser->length += length;
    return advance(connection, context);
}

static bool stream_next(cnet_tcp_connection *connection, http_stream *stream)
{
    char body[http_body_limit];
    size_t length = 0;
    if (stream->read(stream->context, body, sizeof(body), &length) != CNET_OK ||
        length > sizeof(body)) {
        return false;
    }
    if (length == 0) {
        const bool close = stream->close;
        release_stream(stream);
        if (cnet_tcp_send(connection, "0\r\n\r\n", 5) == -1) {
            return false;
        }
        if (close) {
            cnet_tcp_close_after_send(connection);
        }
        return true;
    }
    char prefix[24];
    const int count = snprintf(prefix, sizeof(prefix), "%zx\r\n", length);
    return count > 0 && (size_t)count < sizeof(prefix) &&
           cnet_tcp_send(connection, prefix, (size_t)count) == 0 &&
           cnet_tcp_send(connection, body, length) == 0 &&
           cnet_tcp_send(connection, "\r\n", 2) == 0;
}

static bool http_drain(cnet_tcp_connection *connection, void *context)
{
    cnet_http_server *server = context;
    http_parser *parser = cnet_tcp_connection_context(connection);
#ifdef CNET_HTTP_TIMING
    if (parser->queued_ns != 0) {
        const uint64_t now = cnet_timing_now();
        record_timing(&server->queue_time, parser->queued_ns, now);
        if (parser->trace_id != 0) {
            server->traces[server->trace_count % trace_capacity] = (timing_trace){
                parser->trace_id, parser->batch_ns,  parser->recv_ns,
                parser->read_ns,  parser->queued_ns, now,
            };
            ++server->trace_count;
            parser->trace_id = 0;
        }
        parser->queued_ns = 0;
    }
#endif
    if (parser->stream.read != nullptr) {
        return stream_next(connection, &parser->stream) &&
               cnet_tcp_set_deadline(connection, server->timeouts.keep_alive_ms);
    }
    if (parser->phase != http_request_line) {
        return advance(connection, server);
    }
    parser->idle = parser->length == 0;
    const int timeout = parser->idle ? server->timeouts.keep_alive_ms : server->timeouts.headers_ms;
    return cnet_tcp_set_deadline(connection, timeout) && advance(connection, server);
}

cnet_http_server *cnet_http_server_create(void)
{
    return cnet_http_server_create_with_backend(CNET_IO_EPOLL);
}

cnet_http_server *cnet_http_server_create_with_backend(cnet_io_backend backend)
{
    cnet_http_server *server = calloc(1, sizeof(*server));
    if (server == nullptr) {
        return nullptr;
    }
    const cnet_tcp_handlers handlers = {
        .on_open = http_open,
        .on_data = http_data,
        .on_close = http_close,
        .on_drain = http_drain,
    };
    server->transport = cnet_tcp_server_create_with_backend(handlers, server, backend);
    if (server->transport == nullptr) {
        const int error = errno;
        free(server);
        errno = error;
        return nullptr;
    }
    cnet_tcp_set_read_buffer(server->transport, http_read_buffer);
    cnet_tcp_enable_deadlines(server->transport);
    server->timeouts =
        (cnet_http_timeouts){.headers_ms = 10000, .body_ms = 30000, .keep_alive_ms = 15000};
    return server;
}

cnet_status cnet_http_set_timeouts(cnet_http_server *server, cnet_http_timeouts timeouts)
{
    if (server->listening || timeouts.headers_ms <= 0 || timeouts.body_ms <= 0 ||
        timeouts.keep_alive_ms <= 0) {
        return error_status(EINVAL);
    }
    server->timeouts = timeouts;
    return CNET_OK;
}

void cnet_http_server_destroy(cnet_http_server *server)
{
    if (server == nullptr) {
        return;
    }
#ifdef CNET_HTTP_TIMING
    print_timing("handler", &server->handler_time);
    print_timing("service_to_queue", &server->service_time);
    print_timing("queue_to_socket", &server->queue_time);
    print_timing("epoll_batch_to_recv", &server->batch_to_recv);
    print_timing("epoll_first_in_batch", &server->batch_first);
    print_timing("epoll_last_in_batch", &server->batch_last);
    const size_t first =
        server->trace_count > trace_capacity ? server->trace_count - trace_capacity : 0;
    for (size_t index = first; index < server->trace_count; ++index) {
        const timing_trace *trace = &server->traces[index % trace_capacity];
        fprintf(stderr,
                "CNET_HTTP_TRACE,%" PRIu32 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64
                ",%" PRIu64 "\n",
                trace->id, trace->batch_ns, trace->recv_ns, trace->read_ns, trace->queued_ns,
                trace->sent_ns);
    }
#endif
    cnet_tcp_server_destroy(server->transport);
    while (server->routes != nullptr) {
        http_route *route = server->routes;
        server->routes = route->next;
        free(route);
    }
    free(server);
}

cnet_status cnet_http_route(cnet_http_server *server, cnet_http_method method, const char *path,
                            cnet_http_handler handler, void *context)
{
    if (server->listening || (unsigned)method >= CNET_HTTP_UNKNOWN || path == nullptr ||
        handler == nullptr ||
        (path[0] != '/' && !(method == CNET_HTTP_OPTIONS && strcmp(path, "*") == 0)) ||
        strchr(path, '?') != nullptr || strchr(path, '#') != nullptr) {
        return error_status(EINVAL);
    }
    const size_t length = strlen(path);
    if (length > http_header_limit) {
        return error_status(EMSGSIZE);
    }
    for (const http_route *route = server->routes; route != nullptr; route = route->next) {
        if (route->method == method && strcmp(route->path, path) == 0) {
            return error_status(EEXIST);
        }
    }
    http_route *route = malloc(sizeof(*route) + length + 1);
    if (route == nullptr) {
        return CNET_ERROR;
    }
    *route = (http_route){
        .next = server->routes, .method = method, .handler = handler, .context = context};
    memcpy(route->path, path, length + 1);
    server->routes = route;
    return CNET_OK;
}

cnet_status cnet_http_listen(cnet_http_server *server, const char *address, uint16_t port)
{
    if (cnet_tcp_listen(server->transport, address, port) != 0) {
        return CNET_ERROR;
    }
    server->listening = true;
    return CNET_OK;
}

cnet_status cnet_http_bound_port(const cnet_http_server *server, uint16_t *port)
{
    return cnet_tcp_bound_port(server->transport, port) == 0 ? CNET_OK : CNET_ERROR;
}

cnet_status cnet_http_poll(cnet_http_server *server, int timeout_ms)
{
    return cnet_tcp_poll(server->transport, timeout_ms) == 0 ? CNET_OK : CNET_ERROR;
}

cnet_status cnet_http_run(cnet_http_server *server)
{
    server->stop = false;
    while (!server->stop) {
        if (cnet_http_poll(server, -1) != CNET_OK) {
            return CNET_ERROR;
        }
    }
    return CNET_OK;
}

void cnet_http_stop(cnet_http_server *server) { server->stop = true; }
