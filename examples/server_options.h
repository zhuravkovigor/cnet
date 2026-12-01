#ifndef CNET_EXAMPLE_SERVER_OPTIONS_H
#define CNET_EXAMPLE_SERVER_OPTIONS_H

#include <cnet/tcp.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static volatile sig_atomic_t stopping;

static void stop(int signal_number)
{
    (void)signal_number;
    stopping = 1;
}

static bool server_options(int argc, char *argv[], uint16_t *port)
{
    if (argc != 2) {
        fprintf(stderr, "Usage: %s PORT\n", argv[0]);
        return false;
    }
    char *end;
    errno = 0;
    const unsigned long value = strtoul(argv[1], &end, 10);
    if (errno != 0 || end == argv[1] || *end != '\0' || argv[1][0] == '-' || value > UINT16_MAX) {
        fputs("PORT must be an integer from 0 to 65535\n", stderr);
        return false;
    }
    struct sigaction action = {.sa_handler = stop};
    if (sigemptyset(&action.sa_mask) == -1 || sigaction(SIGINT, &action, nullptr) == -1 ||
        sigaction(SIGTERM, &action, nullptr) == -1) {
        perror("signal setup");
        return false;
    }
    *port = (uint16_t)value;
    return true;
}

static bool publish_port(uint16_t port)
{
    return printf("%u\n", (unsigned int)port) >= 0 && fflush(stdout) != EOF;
}

static bool server_backend(cnet_io_backend *backend)
{
    const char *name = getenv("CNET_IO_BACKEND");
    if (name == nullptr || strcmp(name, "epoll") == 0) {
        *backend = CNET_IO_EPOLL;
        return true;
    }
    if (strcmp(name, "io_uring") == 0) {
        *backend = CNET_IO_URING;
        return true;
    }
    fputs("CNET_IO_BACKEND must be epoll or io_uring\n", stderr);
    return false;
}

#endif
