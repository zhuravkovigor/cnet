#ifndef CNET_TCP_INTERNAL_H
#define CNET_TCP_INTERNAL_H

#include <cnet/tcp.h>

/* Arms a one-shot deadline for the current connection. */
bool cnet_tcp_set_deadline(cnet_tcp_connection *connection, int timeout_ms);
void cnet_tcp_enable_deadlines(cnet_tcp_server *server);

/* Supplies connection-owned storage valid through the next on_data or on_close.
 * The callback can reduce the supplied capacity to the available space. */
typedef void *(*cnet_tcp_read_buffer)(cnet_tcp_connection *connection, size_t *capacity);
void cnet_tcp_set_read_buffer(cnet_tcp_server *server, cnet_tcp_read_buffer buffer);

#ifdef CNET_HTTP_TIMING
typedef struct {
    uint64_t batch_ns;
    uint64_t recv_ns;
    unsigned batch_index;
    unsigned batch_count;
} cnet_tcp_read_timing;
uint64_t cnet_timing_now(void);
cnet_tcp_read_timing cnet_tcp_read_timestamps(const cnet_tcp_connection *connection);
#endif

/* Sends two buffers in order and owns any bytes it could not send immediately. */
int cnet_tcp_send_pair(cnet_tcp_connection *connection, void *first, size_t first_length,
                       void *second, size_t second_length);

#endif
