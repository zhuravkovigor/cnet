#ifndef CNET_TCP_INTERNAL_H
#define CNET_TCP_INTERNAL_H

#include <cnet/tcp.h>

/* Arms a one-shot deadline for the current connection. */
bool cnet_tcp_set_deadline(cnet_tcp_connection *connection, int timeout_ms);
void cnet_tcp_enable_deadlines(cnet_tcp_server *server);

/* Sends two buffers in order and owns any bytes it could not send immediately. */
int cnet_tcp_send_pair(cnet_tcp_connection *connection, void *first, size_t first_length,
                       void *second, size_t second_length);

#endif
