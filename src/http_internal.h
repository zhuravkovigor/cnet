#ifndef CNET_HTTP_INTERNAL_H
#define CNET_HTTP_INTERNAL_H

#include <cnet/http.h>

enum {
    http_header_limit = 8192,
    http_body_limit = 8192,
    http_input_capacity = 32768,
    http_max_fields = 64,
};

typedef struct {
    cnet_http_slice name;
    cnet_http_slice value;
} http_field;

typedef struct {
    cnet_http_stream_read read;
    cnet_http_stream_release release;
    void *context;
    bool close;
} http_stream;

struct cnet_http_request {
    cnet_http_method method;
    cnet_http_slice path;
    cnet_http_slice query;
    cnet_http_slice body;
    size_t field_count;
    bool close;
    http_field fields[http_max_fields];
};

typedef enum {
    http_request_line,
    http_headers,
    http_fixed_body,
    http_chunk_line,
    http_chunk_data,
    http_trailers,
} http_phase;

typedef struct {
    cnet_http_request request;
    http_phase phase;
    size_t cursor;
    size_t scan;
    size_t length;
    size_t chunk_remaining;
    size_t decoded_length;
    size_t trailer_start;
    size_t content_length;
    bool has_host;
    bool has_length;
    bool chunked;
    bool expect;
    bool idle;
    char input[http_input_capacity];
    char decoded[http_body_limit];
    http_stream stream;
#ifdef CNET_HTTP_TIMING
    uint64_t queued_ns;
    uint64_t read_ns;
    uint64_t batch_ns;
    uint64_t recv_ns;
    uint32_t trace_id;
#endif
} http_parser;

extern const char *const http_method_names[CNET_HTTP_UNKNOWN];
bool http_slice_equal(cnet_http_slice slice, const char *text, bool ignore_case);
/* Returns 0 for incomplete, 100 for continue, 200 for complete, or an HTTP error status. */
unsigned http_parse(http_parser *parser);
void http_parser_consume(http_parser *parser);

#endif
