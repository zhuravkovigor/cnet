#define _POSIX_C_SOURCE 200809L
#include "server_options.h"
#include <cnet/tcp.h>

static bool echo(cnet_tcp_connection *connection, const void *data, size_t length, void *context)
{
    (void)context;
    return cnet_tcp_send(connection, data, length) == 0;
}

static int serve(cnet_tcp_server *server, uint16_t port)
{
    if (cnet_tcp_listen(server, "127.0.0.1", port) == -1 ||
        cnet_tcp_bound_port(server, &port) == -1) {
        return -1;
    }
    if (!publish_port(port)) {
        return -1;
    }
    while (stopping == 0) {
        if (cnet_tcp_poll(server, 100) == -1) {
            return -1;
        }
    }
    return 0;
}

int main(int argc, char *argv[])
{
    uint16_t port;
    cnet_io_backend backend;
    if (!server_options(argc, argv, &port) || !server_backend(&backend)) {
        return EXIT_FAILURE;
    }

    cnet_tcp_server *server =
        cnet_tcp_server_create_with_backend((cnet_tcp_handlers){.on_data = echo}, nullptr, backend);
    if (server == nullptr) {
        perror("server creation");
        return EXIT_FAILURE;
    }
    const int result = serve(server, port);
    if (result == -1) {
        perror("TCP echo");
    }
    cnet_tcp_server_destroy(server);
    return result == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
