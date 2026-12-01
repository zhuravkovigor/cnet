#define _GNU_SOURCE
#include "tcp_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifdef CNET_IO_URING_ENABLED
#include <liburing.h>
#endif

enum {
    read_capacity = 8192,
    write_capacity = 16384,
    max_connections = 1024,
    event_batch = 64,
    accept_batch = 32,
};

static_assert(EAGAIN == EWOULDBLOCK, "Linux uses one error code for would-block");

struct cnet_tcp_connection {
    int fd;
    cnet_tcp_connection *next;
    cnet_tcp_connection *previous;
    void *context;
    bool closing;
    bool reading;
    bool inline_attempted;
    int64_t deadline;
    cnet_tcp_server *server;
    size_t written;
    size_t queued;
    unsigned char output[write_capacity];
#ifdef CNET_HTTP_TIMING
    uint64_t recv_ns;
#endif
#ifdef CNET_IO_URING_ENABLED
    bool pending;
    bool retired;
    void *input_target;
    unsigned char input[];
#endif
};

struct cnet_tcp_server {
    int epoll_fd;
    int listener;
    bool deadlines;
    int64_t earliest_deadline;
    size_t connection_count;
    cnet_tcp_connection *connections;
    cnet_tcp_handlers handlers;
    void *context;
    cnet_tcp_read_buffer read_buffer;
#ifdef CNET_HTTP_TIMING
    uint64_t batch_ns;
    unsigned batch_index;
    unsigned batch_count;
#endif
#ifdef CNET_IO_URING_ENABLED
    struct io_uring *ring;
    size_t pending;
#endif
};

#ifdef CNET_IO_URING_ENABLED
static int ring_accept(cnet_tcp_server *server);
static int ring_arm(cnet_tcp_server *server, cnet_tcp_connection *connection);
static int ring_poll(cnet_tcp_server *server, int timeout_ms);
static void ring_destroy(cnet_tcp_server *server);
#endif

static void close_on_error(int fd)
{
    const int error = errno;
    close(fd);
    errno = error;
}

static void disconnect(cnet_tcp_server *server, cnet_tcp_connection *connection)
{
    if (server->connections == connection) {
        server->connections = connection->next;
    } else {
        connection->previous->next = connection->next;
    }
    if (connection->next != nullptr) {
        connection->next->previous = connection->previous;
    }
    --server->connection_count;
    close(connection->fd);
    if (server->handlers.on_close != nullptr) {
        server->handlers.on_close(connection, server->context);
    }
    free(connection);
}

cnet_tcp_server *cnet_tcp_server_create(cnet_tcp_handlers handlers, void *context)
{
    return cnet_tcp_server_create_with_backend(handlers, context, CNET_IO_EPOLL);
}

cnet_tcp_server *cnet_tcp_server_create_with_backend(cnet_tcp_handlers handlers, void *context,
                                                     cnet_io_backend backend)
{
    if (handlers.on_data == nullptr) {
        errno = EINVAL;
        return nullptr;
    }
    cnet_tcp_server *server = malloc(sizeof(*server));
    if (server == nullptr) {
        return nullptr;
    }
    *server = (cnet_tcp_server){
        .epoll_fd = -1,
        .listener = -1,
        .handlers = handlers,
        .context = context,
    };
    int error;
    switch (backend) {
    case CNET_IO_EPOLL:
        server->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
        if (server->epoll_fd != -1) {
            return server;
        }
        error = errno;
        break;
    case CNET_IO_URING:
#ifdef CNET_IO_URING_ENABLED
        server->ring = malloc(sizeof(*server->ring));
        if (server->ring == nullptr) {
            error = errno;
            break;
        }
        struct io_uring_params parameters = {0};
        const int result = io_uring_queue_init_params(2048, server->ring, &parameters);
        if (result == 0) {
            const unsigned required = IORING_FEAT_EXT_ARG | IORING_FEAT_NODROP;
            if ((parameters.features & required) == required) {
                return server;
            }
            io_uring_queue_exit(server->ring);
        }
        free(server->ring);
        error = result == 0 ? ENOTSUP : -result;
#else
        error = ENOTSUP;
#endif
        break;
    default:
        error = EINVAL;
        break;
    }
    free(server);
    errno = error;
    return nullptr;
}

void cnet_tcp_server_destroy(cnet_tcp_server *server)
{
    if (server == nullptr) {
        return;
    }
#ifdef CNET_IO_URING_ENABLED
    if (server->ring != nullptr) {
        ring_destroy(server);
    }
#endif
    if (server->listener != -1) {
        close(server->listener);
    }
    while (server->connections != nullptr) {
        disconnect(server, server->connections);
    }
    if (server->epoll_fd != -1) {
        close(server->epoll_fd);
    }
    free(server);
}

int cnet_tcp_listen(cnet_tcp_server *server, const char *address, uint16_t port)
{
    if (server->listener != -1) {
        errno = EALREADY;
        return -1;
    }
    struct sockaddr_in binding = {.sin_family = AF_INET, .sin_port = htons(port)};
    if (inet_pton(AF_INET, address, &binding.sin_addr) != 1) {
        errno = EINVAL;
        return -1;
    }
    const int flags = SOCK_STREAM | SOCK_CLOEXEC | (server->epoll_fd != -1 ? SOCK_NONBLOCK : 0);
    const int listener = socket(AF_INET, flags, IPPROTO_TCP);
    if (listener == -1) {
        return -1;
    }
    const int reuse = 1;
    struct epoll_event event = {.events = EPOLLIN, .data.ptr = nullptr};
    if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == -1 ||
        bind(listener, (const struct sockaddr *)&binding, sizeof(binding)) == -1 ||
        listen(listener, SOMAXCONN) == -1 ||
        (server->epoll_fd != -1 &&
         epoll_ctl(server->epoll_fd, EPOLL_CTL_ADD, listener, &event) == -1)) {
        close_on_error(listener);
        return -1;
    }
    server->listener = listener;
#ifdef CNET_IO_URING_ENABLED
    if (server->ring != nullptr && ring_accept(server) == -1) {
        close_on_error(listener);
        server->listener = -1;
        return -1;
    }
#endif
    return 0;
}

int cnet_tcp_bound_port(const cnet_tcp_server *server, uint16_t *port)
{
    struct sockaddr_in address = {0};
    socklen_t length = sizeof(address);
    if (getsockname(server->listener, (struct sockaddr *)&address, &length) == -1) {
        return -1;
    }
    *port = ntohs(address.sin_port);
    return 0;
}

int cnet_tcp_send(cnet_tcp_connection *connection, const void *data, size_t length)
{
    if (connection->closing) {
        errno = EPIPE;
        return -1;
    }
    if (length > sizeof(connection->output) - connection->queued) {
        errno = EAGAIN;
        return -1;
    }
    if (length != 0) {
        memcpy(connection->output + connection->queued, data, length);
        connection->queued += length;
    }
    return 0;
}

int cnet_tcp_send_pair(cnet_tcp_connection *connection, void *first, size_t first_length,
                       void *second, size_t second_length)
{
    const size_t available = sizeof(connection->output) - connection->queued;
    if (connection->closing || first_length > available ||
        second_length > available - first_length) {
        errno = connection->closing ? EPIPE : EAGAIN;
        return -1;
    }
    size_t sent = 0;
    if (connection->reading && !connection->inline_attempted && connection->queued == 0) {
        struct iovec buffers[] = {{first, first_length}, {second, second_length}};
        const struct msghdr message = {.msg_iov = buffers,
                                       .msg_iovlen = second_length == 0 ? 1U : 2U};
        connection->inline_attempted = true;
        const ssize_t result = sendmsg(connection->fd, &message, MSG_NOSIGNAL);
        if (result < 0 && errno != EAGAIN && errno != EINTR) {
            return -1;
        }
        if (result > 0) {
            sent = (size_t)result;
        }
    }
    if (sent < first_length) {
        if (cnet_tcp_send(connection, (char *)first + sent, first_length - sent) == -1) {
            return -1;
        }
        sent = first_length;
    }
    const size_t body_sent = sent - first_length;
    return body_sent == second_length
               ? 0
               : cnet_tcp_send(connection, (char *)second + body_sent, second_length - body_sent);
}

void cnet_tcp_close_after_send(cnet_tcp_connection *connection) { connection->closing = true; }

void cnet_tcp_connection_set_context(cnet_tcp_connection *connection, void *context)
{
    connection->context = context;
}

void *cnet_tcp_connection_context(const cnet_tcp_connection *connection)
{
    return connection->context;
}

static uint32_t connection_interest(const cnet_tcp_connection *connection)
{
    return connection->queued == 0 ? EPOLLIN | EPOLLRDHUP : EPOLLOUT;
}

static int add_connection(cnet_tcp_server *server, int fd)
{
    if (server->connection_count == max_connections) {
        close(fd);
        return 0;
    }
    size_t extra = 0;
#ifdef CNET_IO_URING_ENABLED
    if (server->ring != nullptr && server->read_buffer == nullptr) {
        extra = read_capacity;
    }
#endif
    cnet_tcp_connection *connection = malloc(sizeof(*connection) + extra);
    if (connection == nullptr) {
        close_on_error(fd);
        return -1;
    }
    connection->fd = fd;
    connection->context = nullptr;
    connection->closing = false;
    connection->reading = false;
    connection->inline_attempted = false;
    connection->deadline = 0;
    connection->server = server;
    connection->written = 0;
    connection->queued = 0;
    connection->next = server->connections;
    connection->previous = nullptr;
#ifdef CNET_HTTP_TIMING
    connection->recv_ns = 0;
#endif
#ifdef CNET_IO_URING_ENABLED
    connection->pending = false;
    connection->retired = false;
    connection->input_target = nullptr;
#endif
    if (server->connections != nullptr) {
        server->connections->previous = connection;
    }
    server->connections = connection;
    ++server->connection_count;

    if ((server->handlers.on_open != nullptr &&
         !server->handlers.on_open(connection, server->context)) ||
        (connection->closing && connection->queued == 0)) {
        disconnect(server, connection);
        return 0;
    }
    struct epoll_event event = {.events = connection_interest(connection), .data.ptr = connection};
#ifdef CNET_IO_URING_ENABLED
    if (server->ring != nullptr) {
        if (ring_arm(server, connection) == 0) {
            return 0;
        }
        const int error = errno;
        disconnect(server, connection);
        errno = error;
        return -1;
    }
#endif
    if (epoll_ctl(server->epoll_fd, EPOLL_CTL_ADD, fd, &event) == -1) {
        const int error = errno;
        disconnect(server, connection);
        errno = error;
        return -1;
    }
    return 0;
}

static int accept_connections(cnet_tcp_server *server)
{
    for (int attempt = 0; attempt < accept_batch; ++attempt) {
        const int fd = accept4(server->listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd != -1) {
            if (add_connection(server, fd) == -1) {
                return -1;
            }
        } else if (errno == EAGAIN) {
            break;
        } else if (errno != EINTR && errno != ECONNABORTED) {
            return -1;
        }
    }
    return 0;
}

void cnet_tcp_set_read_buffer(cnet_tcp_server *server, cnet_tcp_read_buffer buffer)
{
    server->read_buffer = buffer;
}

#ifdef CNET_HTTP_TIMING
uint64_t cnet_timing_now(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1) {
        return 0;
    }
    return (uint64_t)now.tv_sec * 1000000000 + (uint64_t)now.tv_nsec;
}

cnet_tcp_read_timing cnet_tcp_read_timestamps(const cnet_tcp_connection *connection)
{
    const cnet_tcp_server *server = connection->server;
    return (cnet_tcp_read_timing){server->batch_ns, connection->recv_ns, server->batch_index,
                                  server->batch_count};
}
#endif

static bool read_data(const cnet_tcp_server *server, cnet_tcp_connection *connection)
{
    unsigned char buffer[read_capacity];
    size_t capacity = sizeof(buffer);
    void *target =
        server->read_buffer == nullptr ? buffer : server->read_buffer(connection, &capacity);
    if (target == nullptr || capacity == 0) {
        return false;
    }
#ifdef CNET_HTTP_TIMING
    connection->recv_ns = cnet_timing_now();
#endif
    const ssize_t received = recv(connection->fd, target, capacity, 0);
    if (received > 0) {
        connection->reading = true;
        const bool accepted =
            server->handlers.on_data(connection, target, (size_t)received, server->context);
        connection->reading = false;
        return accepted;
    }
    return received == -1 && (errno == EAGAIN || errno == EINTR);
}

static bool write_data(cnet_tcp_connection *connection)
{
    const ssize_t sent = send(connection->fd, connection->output + connection->written,
                              connection->queued - connection->written, MSG_NOSIGNAL);
    if (sent <= 0) {
        return sent == -1 && (errno == EAGAIN || errno == EINTR);
    }
    connection->written += (size_t)sent;
    if (connection->written == connection->queued) {
        connection->written = 0;
        connection->queued = 0;
    }
    return true;
}

static bool process_connection(const cnet_tcp_server *server, cnet_tcp_connection *connection,
                               uint32_t events)
{
    const uint32_t before = connection_interest(connection);
    connection->inline_attempted = false;
    if ((events & (EPOLLERR | EPOLLHUP)) != 0) {
        return false;
    }
    if (connection->queued == 0 && (events & (EPOLLIN | EPOLLRDHUP)) != 0 &&
        !read_data(server, connection)) {
        return false;
    }
    if (connection->queued != 0 || connection->inline_attempted) {
        if (!connection->inline_attempted && !write_data(connection)) {
            return false;
        }
        if (connection->queued == 0 && !connection->closing &&
            server->handlers.on_drain != nullptr &&
            !server->handlers.on_drain(connection, server->context)) {
            return false;
        }
    }
    if (connection->closing && connection->queued == 0) {
        return false;
    }
    struct epoll_event event = {.events = connection_interest(connection), .data.ptr = connection};
    return before == event.events ||
           epoll_ctl(server->epoll_fd, EPOLL_CTL_MOD, connection->fd, &event) == 0;
}

static int64_t monotonic_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1) {
        return -1;
    }
    return (int64_t)now.tv_sec * 1000 + (int64_t)now.tv_nsec / 1000000;
}

#ifdef CNET_IO_URING_ENABLED
static struct io_uring_sqe *ring_entry(cnet_tcp_server *server, cnet_tcp_connection *connection)
{
    struct io_uring_sqe *entry = io_uring_get_sqe(server->ring);
    if (entry == nullptr) {
        errno = ENOBUFS;
        return nullptr;
    }
    io_uring_sqe_set_data(entry, connection);
    ++server->pending;
    return entry;
}

static int ring_accept(cnet_tcp_server *server)
{
    struct io_uring_sqe *entry = ring_entry(server, nullptr);
    if (entry == nullptr) {
        return -1;
    }
    io_uring_prep_accept(entry, server->listener, nullptr, nullptr, SOCK_CLOEXEC);
    return 0;
}

static int ring_arm(cnet_tcp_server *server, cnet_tcp_connection *connection)
{
    size_t capacity = read_capacity;
    if (connection->queued == 0) {
        connection->input_target = server->read_buffer == nullptr
                                       ? connection->input
                                       : server->read_buffer(connection, &capacity);
        if (connection->input_target == nullptr || capacity == 0) {
            errno = ENOBUFS;
            return -1;
        }
    }
    struct io_uring_sqe *entry = ring_entry(server, connection);
    if (entry == nullptr) {
        return -1;
    }
    if (connection->queued == 0) {
        io_uring_prep_recv(entry, connection->fd, connection->input_target, capacity, 0);
    } else {
        io_uring_prep_send(entry, connection->fd, connection->output + connection->written,
                           connection->queued - connection->written, MSG_NOSIGNAL);
    }
    connection->pending = true;
    return 0;
}

static bool ring_dispatch(cnet_tcp_server *server, cnet_tcp_connection *connection, int result)
{
    if (result <= 0) {
        return result == -EAGAIN || result == -EINTR;
    }
    if (connection->queued == 0) {
        return server->handlers.on_data(connection, connection->input_target, (size_t)result,
                                        server->context);
    }
    connection->written += (size_t)result;
    if (connection->written != connection->queued) {
        return true;
    }
    connection->written = 0;
    connection->queued = 0;
    return !connection->closing && (server->handlers.on_drain == nullptr ||
                                    server->handlers.on_drain(connection, server->context));
}

static int ring_complete(cnet_tcp_server *server, cnet_tcp_connection *connection, int result,
                         int64_t now)
{
    if (connection == nullptr) {
        if (result < 0 && result != -EAGAIN && result != -EINTR && result != -ECONNABORTED) {
            errno = -result;
            return -1;
        }
        if (ring_accept(server) == -1) {
            if (result >= 0) {
                close_on_error(result);
            }
            return -1;
        }
        return result < 0 ? 0 : add_connection(server, result);
    }
    connection->pending = false;
    if (connection->retired || (connection->deadline != 0 && connection->deadline <= now) ||
        !ring_dispatch(server, connection, result) ||
        (connection->closing && connection->queued == 0)) {
        disconnect(server, connection);
        return 0;
    }
    return ring_arm(server, connection);
}

static int ring_poll(cnet_tcp_server *server, int timeout_ms)
{
    struct io_uring_cqe *completion = nullptr;
    struct __kernel_timespec timeout = {
        .tv_sec = timeout_ms / 1000,
        .tv_nsec = (timeout_ms % 1000) * 1000000LL,
    };
    const int result =
        timeout_ms == 0
            ? io_uring_submit(server->ring)
            : io_uring_submit_and_wait_timeout(server->ring, &completion, 1,
                                               timeout_ms < 0 ? nullptr : &timeout, nullptr);
    if (result < 0 && result != -ETIME && result != -EINTR) {
        errno = -result;
        return -1;
    }
    const int64_t now = server->deadlines ? monotonic_ms() : 0;
    if (now < 0) {
        return -1;
    }
    struct io_uring_cqe *batch[event_batch];
    const unsigned count = io_uring_peek_batch_cqe(server->ring, batch, event_batch);
    for (unsigned index = 0; index < count; ++index) {
        cnet_tcp_connection *connection = io_uring_cqe_get_data(batch[index]);
        const int status = batch[index]->res;
        io_uring_cqe_seen(server->ring, batch[index]);
        --server->pending;
        if (ring_complete(server, connection, status, now) == -1) {
            return -1;
        }
    }
    return 0;
}

static void ring_retire(cnet_tcp_connection *connection)
{
    /* The completion still owns the socket and its associated I/O buffer. */
    connection->retired = true;
    connection->deadline = 0;
    shutdown(connection->fd, SHUT_RDWR);
}

static void ring_destroy(cnet_tcp_server *server)
{
    for (cnet_tcp_connection *connection = server->connections; connection != nullptr;
         connection = connection->next) {
        if (connection->pending) {
            ring_retire(connection);
        }
    }
    if (server->listener != -1 && server->pending != 0) {
        /* Shutdown wakes a blocked accept. Cancel it too, including an unsubmitted accept. */
        shutdown(server->listener, SHUT_RDWR);
        struct io_uring_sqe *cancel = ring_entry(server, nullptr);
        if (cancel != nullptr) {
            io_uring_prep_cancel64(cancel, 0, 0);
            io_uring_sqe_set_data64(cancel, UINT64_MAX);
        }
    }
    while (server->pending != 0) {
        struct io_uring_cqe *completion;
        const int result =
            io_uring_submit_and_wait_timeout(server->ring, &completion, 1, nullptr, nullptr);
        if (result == -EINTR || result == -EAGAIN) {
            continue;
        }
        if (result < 0) {
            break;
        }
        const uint64_t data = io_uring_cqe_get_data64(completion);
        if (data == 0 && completion->res >= 0) {
            close(completion->res);
        }
        io_uring_cqe_seen(server->ring, completion);
        --server->pending;
    }
    io_uring_queue_exit(server->ring);
    free(server->ring);
}
#endif

bool cnet_tcp_set_deadline(cnet_tcp_connection *connection, int timeout_ms)
{
    const int64_t now = monotonic_ms();
    if (now < 0) {
        return false;
    }
    connection->deadline = now + timeout_ms;
    cnet_tcp_server *server = connection->server;
    if (server->earliest_deadline == 0 || connection->deadline < server->earliest_deadline) {
        server->earliest_deadline = connection->deadline;
    }
    return true;
}

void cnet_tcp_enable_deadlines(cnet_tcp_server *server) { server->deadlines = true; }

static void expire_connections(cnet_tcp_server *server, int64_t now)
{
    /* Moving or removing a deadline may leave a stale lower bound until it is reached. */
    if (server->earliest_deadline == 0 || now < server->earliest_deadline) {
        return;
    }
    server->earliest_deadline = 0;
    cnet_tcp_connection *connection = server->connections;
    while (connection != nullptr) {
        cnet_tcp_connection *next = connection->next;
        if (connection->deadline != 0) {
            if (connection->deadline <= now) {
#ifdef CNET_IO_URING_ENABLED
                if (connection->pending) {
                    ring_retire(connection);
                } else
#endif
                {
                    disconnect(server, connection);
                }
            } else if (server->earliest_deadline == 0 ||
                       connection->deadline < server->earliest_deadline) {
                server->earliest_deadline = connection->deadline;
            }
        }
        connection = next;
    }
}

int cnet_tcp_poll(cnet_tcp_server *server, int timeout_ms)
{
    if (server->listener == -1 || timeout_ms < -1) {
        errno = EINVAL;
        return -1;
    }
    if (server->deadlines) {
        const int64_t now = monotonic_ms();
        if (now < 0) {
            return -1;
        }
        expire_connections(server, now);
        if (server->earliest_deadline != 0) {
            const int64_t remaining = server->earliest_deadline - now;
            if (timeout_ms < 0 || remaining < timeout_ms) {
                timeout_ms = (int)remaining;
            }
        }
    }
#ifdef CNET_IO_URING_ENABLED
    if (server->ring != nullptr) {
        const int result = ring_poll(server, timeout_ms);
        if (result == 0 && server->deadlines) {
            const int64_t now = monotonic_ms();
            if (now < 0) {
                return -1;
            }
            expire_connections(server, now);
        }
        return result;
    }
#endif
    struct epoll_event events[event_batch];
    const int ready = epoll_wait(server->epoll_fd, events, event_batch, timeout_ms);
    if (ready == -1) {
        return errno == EINTR ? 0 : -1;
    }
#ifdef CNET_HTTP_TIMING
    server->batch_ns = ready > 0 ? cnet_timing_now() : 0;
    server->batch_count = (unsigned)ready;
#endif
    const int64_t now = server->deadlines ? monotonic_ms() : 0;
    if (now < 0) {
        return -1;
    }
    for (int index = 0; index < ready; ++index) {
#ifdef CNET_HTTP_TIMING
        server->batch_index = (unsigned)index;
#endif
        cnet_tcp_connection *connection = events[index].data.ptr;
        if (connection == nullptr) {
            if ((events[index].events & (EPOLLERR | EPOLLHUP)) != 0) {
                errno = EIO;
                return -1;
            }
            if (accept_connections(server) == -1) {
                return -1;
            }
        } else if ((connection->deadline != 0 && connection->deadline <= now) ||
                   !process_connection(server, connection, events[index].events)) {
            disconnect(server, connection);
        }
    }
    if (server->deadlines) {
        expire_connections(server, now);
    }
    return 0;
}
