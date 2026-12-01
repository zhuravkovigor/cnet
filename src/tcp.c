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
};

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
    if (handlers.on_data == nullptr) {
        errno = EINVAL;
        return nullptr;
    }
    cnet_tcp_server *server = malloc(sizeof(*server));
    if (server == nullptr) {
        return nullptr;
    }
    const int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd == -1) {
        const int error = errno;
        free(server);
        errno = error;
        return nullptr;
    }
    *server = (cnet_tcp_server){
        .epoll_fd = epoll_fd,
        .listener = -1,
        .handlers = handlers,
        .context = context,
    };
    return server;
}

void cnet_tcp_server_destroy(cnet_tcp_server *server)
{
    if (server == nullptr) {
        return;
    }
    if (server->listener != -1) {
        close(server->listener);
    }
    while (server->connections != nullptr) {
        disconnect(server, server->connections);
    }
    close(server->epoll_fd);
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
    const int listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_TCP);
    if (listener == -1) {
        return -1;
    }
    const int reuse = 1;
    struct epoll_event event = {.events = EPOLLIN, .data.ptr = nullptr};
    if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == -1 ||
        bind(listener, (const struct sockaddr *)&binding, sizeof(binding)) == -1 ||
        listen(listener, SOMAXCONN) == -1 ||
        epoll_ctl(server->epoll_fd, EPOLL_CTL_ADD, listener, &event) == -1) {
        close_on_error(listener);
        return -1;
    }
    server->listener = listener;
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
    cnet_tcp_connection *connection = malloc(sizeof(*connection));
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

static bool read_data(const cnet_tcp_server *server, cnet_tcp_connection *connection)
{
    unsigned char buffer[read_capacity];
    const ssize_t received = recv(connection->fd, buffer, sizeof(buffer), 0);
    if (received > 0) {
        connection->reading = true;
        const bool accepted =
            server->handlers.on_data(connection, buffer, (size_t)received, server->context);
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
                disconnect(server, connection);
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
    struct epoll_event events[event_batch];
    const int ready = epoll_wait(server->epoll_fd, events, event_batch, timeout_ms);
    if (ready == -1) {
        return errno == EINTR ? 0 : -1;
    }
    const int64_t now = server->deadlines ? monotonic_ms() : 0;
    if (now < 0) {
        return -1;
    }
    for (int index = 0; index < ready; ++index) {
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
