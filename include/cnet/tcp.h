#ifndef CNET_TCP_H
#define CNET_TCP_H

#if !defined(__STDC_VERSION__) || __STDC_VERSION__ < 202311L
#error "CNet requires ISO C23"
#endif

#include <stddef.h>
#include <stdint.h>

typedef struct cnet_tcp_server cnet_tcp_server;
typedef struct cnet_tcp_connection cnet_tcp_connection;

typedef enum { CNET_IO_EPOLL, CNET_IO_URING } cnet_io_backend;

/* Callbacks run on the thread that polls the server. Returning false closes the connection.
 * Data is valid until the callback returns. The connection is valid through on_close. */
typedef struct {
    bool (*on_open)(cnet_tcp_connection *connection, void *context);
    bool (*on_data)(cnet_tcp_connection *connection, const void *data, size_t length,
                    void *context);
    void (*on_close)(cnet_tcp_connection *connection, void *context);
    bool (*on_drain)(cnet_tcp_connection *connection, void *context);
} cnet_tcp_handlers;

/* A server is owned by a single thread. Connection functions may be used from callbacks.
 * Creation requires on_data. Functions returning int report errors as -1 with errno set. */
[[nodiscard]] cnet_tcp_server *cnet_tcp_server_create(cnet_tcp_handlers handlers, void *context);
/* An explicit io_uring request fails with ENOTSUP if the build omits the backend. */
[[nodiscard]] cnet_tcp_server *cnet_tcp_server_create_with_backend(cnet_tcp_handlers handlers,
                                                                   void *context,
                                                                   cnet_io_backend backend);
void cnet_tcp_server_destroy(cnet_tcp_server *server);

/* address is a numeric IPv4 address. Port zero selects a free port. */
[[nodiscard]] int cnet_tcp_listen(cnet_tcp_server *server, const char *address, uint16_t port);
[[nodiscard]] int cnet_tcp_bound_port(const cnet_tcp_server *server, uint16_t *port);
[[nodiscard]] int cnet_tcp_poll(cnet_tcp_server *server, int timeout_ms);

/* Copies data into the bounded send queue. Call from on_open, on_data or on_drain.
 * EAGAIN leaves the queue intact. Reads pause while queued data is being sent.
 * on_drain runs after a previously nonempty queue has been fully sent. */
[[nodiscard]] int cnet_tcp_send(cnet_tcp_connection *connection, const void *data, size_t length);

/* Close after the current send queue drains. No further data or drain callbacks will run. */
void cnet_tcp_close_after_send(cnet_tcp_connection *connection);

/* The application owns this pointer. It is initially null. */
void cnet_tcp_connection_set_context(cnet_tcp_connection *connection, void *context);
void *cnet_tcp_connection_context(const cnet_tcp_connection *connection);

#endif
