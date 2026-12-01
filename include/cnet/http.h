#ifndef CNET_HTTP_H
#define CNET_HTTP_H

#if !defined(__STDC_VERSION__) || __STDC_VERSION__ < 202311L
#error "CNet requires ISO C23"
#endif

#include <cnet/tcp.h>

typedef struct cnet_http_server cnet_http_server;
typedef struct cnet_http_request cnet_http_request;
typedef struct cnet_http_response cnet_http_response;

typedef enum { CNET_OK = 0, CNET_ERROR = -1 } cnet_status;

typedef enum {
    CNET_HTTP_GET,
    CNET_HTTP_HEAD,
    CNET_HTTP_POST,
    CNET_HTTP_PUT,
    CNET_HTTP_PATCH,
    CNET_HTTP_DELETE,
    CNET_HTTP_OPTIONS,
    CNET_HTTP_UNKNOWN,
} cnet_http_method;

/* A slice can contain binary data and is not necessarily null-terminated. */
typedef struct {
    const char *data;
    size_t length;
} cnet_http_slice;

/* The request, response and borrowed slices are valid only during the handler.
 * Returning CNET_ERROR, or leaving the response unset, produces a 500 response. */
typedef cnet_status (*cnet_http_handler)(const cnet_http_request *request,
                                         cnet_http_response *response, void *context);

[[nodiscard]] cnet_http_server *cnet_http_server_create(void);
[[nodiscard]] cnet_http_server *cnet_http_server_create_with_backend(cnet_io_backend backend);
void cnet_http_server_destroy(cnet_http_server *server);

/* Defaults are 10 s for headers, 30 s for the body and 15 s between requests.
 * Set positive values in milliseconds before listen. */
typedef struct {
    int headers_ms;
    int body_ms;
    int keep_alive_ms;
} cnet_http_timeouts;
[[nodiscard]] cnet_status cnet_http_set_timeouts(cnet_http_server *server,
                                                 cnet_http_timeouts timeouts);

/* Routes are registered before listen. The exact path is copied and excludes the query. */
[[nodiscard]] cnet_status cnet_http_route(cnet_http_server *server, cnet_http_method method,
                                          const char *path, cnet_http_handler handler,
                                          void *context);
[[nodiscard]] cnet_status cnet_http_listen(cnet_http_server *server, const char *address,
                                           uint16_t port);
[[nodiscard]] cnet_status cnet_http_bound_port(const cnet_http_server *server, uint16_t *port);
[[nodiscard]] cnet_status cnet_http_poll(cnet_http_server *server, int timeout_ms);
[[nodiscard]] cnet_status cnet_http_run(cnet_http_server *server);
/* Requests that run return. Use from a handler on the server thread. */
void cnet_http_stop(cnet_http_server *server);

cnet_http_method cnet_http_request_method(const cnet_http_request *request);
cnet_http_slice cnet_http_request_path(const cnet_http_request *request);
cnet_http_slice cnet_http_request_query(const cnet_http_request *request);
cnet_http_slice cnet_http_request_body(const cnet_http_request *request);
/* Returns the first field with the given name, comparing names case-insensitively.
 * A missing field has a null data pointer. */
cnet_http_slice cnet_http_request_header(const cnet_http_request *request, const char *name);

/* Copies the content type and up to 8 KiB of body. The status must be between 200 and 599. */
[[nodiscard]] cnet_status cnet_http_response_bytes(cnet_http_response *response, unsigned status,
                                                   const char *content_type, const void *body,
                                                   size_t length);
[[nodiscard]] cnet_status cnet_http_response_text(cnet_http_response *response, unsigned status,
                                                  const char *text);

/* Fill up to capacity bytes and set written. Zero bytes with CNET_OK ends the stream.
 * Runs on the event loop, so the producer must return promptly. */
typedef cnet_status (*cnet_http_stream_read)(void *context, void *buffer, size_t capacity,
                                             size_t *written);
typedef void (*cnet_http_stream_release)(void *context);

/* Sends a chunked response. After success, release (if provided) runs exactly once,
 * including on HEAD, disconnect or producer error. Context must outlive the handler. */
[[nodiscard]] cnet_status cnet_http_response_stream(cnet_http_response *response, unsigned status,
                                                    const char *content_type,
                                                    cnet_http_stream_read read,
                                                    cnet_http_stream_release release,
                                                    void *context);

#endif
