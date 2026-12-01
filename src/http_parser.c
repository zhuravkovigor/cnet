#include "http_internal.h"

#include <string.h>

const char *const http_method_names[CNET_HTTP_UNKNOWN] = {
    [CNET_HTTP_GET] = "GET",         [CNET_HTTP_HEAD] = "HEAD",   [CNET_HTTP_POST] = "POST",
    [CNET_HTTP_PUT] = "PUT",         [CNET_HTTP_PATCH] = "PATCH", [CNET_HTTP_DELETE] = "DELETE",
    [CNET_HTTP_OPTIONS] = "OPTIONS",
};

static unsigned char fold(unsigned char value)
{
    return value >= 'A' && value <= 'Z' ? (unsigned char)(value + ('a' - 'A')) : value;
}

bool http_slice_equal(cnet_http_slice slice, const char *text, bool ignore_case)
{
    if (slice.length != strlen(text)) {
        return false;
    }
    for (size_t index = 0; index < slice.length; ++index) {
        const unsigned char left = (unsigned char)slice.data[index];
        const unsigned char right = (unsigned char)text[index];
        if (ignore_case ? fold(left) != fold(right) : left != right) {
            return false;
        }
    }
    return true;
}

static bool token_char(unsigned char value)
{
    return (value >= '0' && value <= '9') || (value >= 'A' && value <= 'Z') ||
           (value >= 'a' && value <= 'z') ||
           (value != 0 && strchr("!#$%&'*+-.^_`|~", value) != nullptr);
}

static bool whitespace(char value) { return value == ' ' || value == '\t'; }

static cnet_http_slice trim(cnet_http_slice slice)
{
    while (slice.length != 0 && whitespace(slice.data[0])) {
        ++slice.data;
        --slice.length;
    }
    while (slice.length != 0 && whitespace(slice.data[slice.length - 1])) {
        --slice.length;
    }
    return slice;
}

static bool field_char(unsigned char value)
{
    return value == '\t' || (value >= ' ' && value != 127);
}

static bool parse_field(cnet_http_slice line, http_field *field)
{
    size_t colon = 0;
    while (colon < line.length && token_char((unsigned char)line.data[colon])) {
        ++colon;
    }
    if (colon == 0 || colon == line.length || line.data[colon] != ':') {
        return false;
    }
    const cnet_http_slice value = {line.data + colon + 1, line.length - colon - 1};
    for (size_t index = 0; index < value.length; ++index) {
        if (!field_char((unsigned char)value.data[index])) {
            return false;
        }
    }
    *field = (http_field){.name = {line.data, colon}, .value = trim(value)};
    return true;
}

static unsigned take_line(http_parser *parser, size_t limit, unsigned too_long,
                          cnet_http_slice *line)
{
    const size_t end = parser->length < limit ? parser->length : limit;
    const char *newline = memchr(parser->input + parser->scan, '\n', end - parser->scan);
    if (newline == nullptr) {
        parser->scan = end;
        return end == limit ? too_long : 0;
    }
    const size_t pos = (size_t)(newline - parser->input);
    if (pos == parser->cursor || parser->input[pos - 1] != '\r') {
        return 400;
    }
    *line = (cnet_http_slice){parser->input + parser->cursor, pos - parser->cursor - 1};
    parser->cursor = pos + 1;
    parser->scan = parser->cursor;
    return 200;
}

static unsigned hex_value(unsigned char byte)
{
    if (byte >= '0' && byte <= '9') {
        return byte - '0';
    }
    const unsigned char lower = fold(byte);
    return lower >= 'a' && lower <= 'f' ? (unsigned)(lower - 'a' + 10) : 16U;
}

static bool target_valid(cnet_http_slice target)
{
    for (size_t index = 0; index < target.length; ++index) {
        const unsigned char value = (unsigned char)target.data[index];
        if (value <= ' ' || value >= 127 || value == '#' || value == '\\') {
            return false;
        }
        if (value == '%') {
            if (target.length - index < 3 ||
                hex_value((unsigned char)target.data[index + 1]) >= 16 ||
                hex_value((unsigned char)target.data[index + 2]) >= 16) {
                return false;
            }
            index += 2;
        }
    }
    return true;
}

static bool host_valid(cnet_http_slice value);

static bool parse_target(cnet_http_request *request, cnet_http_slice target)
{
    if (!target_valid(target)) {
        return false;
    }
    if (request->method == CNET_HTTP_OPTIONS && http_slice_equal(target, "*", false)) {
        request->path = target;
        return true;
    }
    if (target.data[0] != '/') {
        size_t scheme_length;
        if (target.length >= 7 &&
            http_slice_equal((cnet_http_slice){target.data, 7}, "http://", true)) {
            scheme_length = 7;
        } else if (target.length >= 8 &&
                   http_slice_equal((cnet_http_slice){target.data, 8}, "https://", true)) {
            scheme_length = 8;
        } else {
            return false;
        }
        size_t authority_end = scheme_length;
        while (authority_end < target.length && target.data[authority_end] != '/' &&
               target.data[authority_end] != '?') {
            ++authority_end;
        }
        if (!host_valid(
                (cnet_http_slice){target.data + scheme_length, authority_end - scheme_length})) {
            return false;
        }
        target.data += authority_end;
        target.length -= authority_end;
    }
    const char *query = memchr(target.data, '?', target.length);
    const size_t path_length = query == nullptr ? target.length : (size_t)(query - target.data);
    request->path =
        path_length == 0 ? (cnet_http_slice){"/", 1} : (cnet_http_slice){target.data, path_length};
    if (query != nullptr) {
        request->query = (cnet_http_slice){query + 1, target.length - path_length - 1};
    }
    return true;
}

static unsigned parse_request_line(cnet_http_request *request, cnet_http_slice line)
{
    size_t method_end = 0;
    while (method_end < line.length && token_char((unsigned char)line.data[method_end])) {
        ++method_end;
    }
    if (method_end == 0 || method_end == line.length || line.data[method_end] != ' ') {
        return 400;
    }
    const char *target = line.data + method_end + 1;
    const char *version = memchr(target, ' ', line.length - method_end - 1);
    if (version == nullptr || version == target) {
        return 400;
    }
    const size_t target_length = (size_t)(version - target);
    const cnet_http_slice version_text = {version + 1,
                                          line.length - method_end - target_length - 2};
    if (!http_slice_equal(version_text, "HTTP/1.1", false)) {
        return version_text.length == 8 && memcmp(version_text.data, "HTTP/", 5) == 0 &&
                       version_text.data[5] >= '0' && version_text.data[5] <= '9' &&
                       version_text.data[6] == '.' && version_text.data[7] >= '0' &&
                       version_text.data[7] <= '9'
                   ? 505U
                   : 400U;
    }
    request->method = CNET_HTTP_UNKNOWN;
    for (size_t method = 0; method < CNET_HTTP_UNKNOWN; ++method) {
        if (http_slice_equal((cnet_http_slice){line.data, method_end}, http_method_names[method],
                             false)) {
            request->method = (cnet_http_method)method;
            break;
        }
    }
    return parse_target(request, (cnet_http_slice){target, target_length}) ? 200U : 400U;
}

static bool host_valid(cnet_http_slice value)
{
    if (value.length == 0) {
        return false;
    }
    for (size_t index = 0; index < value.length; ++index) {
        const unsigned char byte = (unsigned char)value.data[index];
        if (byte <= ' ' || byte >= 127 || strchr(",/@?#\\", byte) != nullptr) {
            return false;
        }
    }
    return true;
}

static bool connection_closes(cnet_http_slice value)
{
    while (value.length != 0) {
        const char *comma = memchr(value.data, ',', value.length);
        const size_t length = comma == nullptr ? value.length : (size_t)(comma - value.data);
        if (http_slice_equal(trim((cnet_http_slice){value.data, length}), "close", true)) {
            return true;
        }
        if (comma == nullptr) {
            break;
        }
        value = (cnet_http_slice){comma + 1, value.length - length - 1};
    }
    return false;
}

static unsigned read_content_length(http_parser *parser, cnet_http_slice value)
{
    if (parser->has_length || value.length == 0) {
        return 400;
    }
    size_t length = 0;
    for (size_t index = 0; index < value.length; ++index) {
        const char digit = value.data[index];
        if (digit < '0' || digit > '9') {
            return 400;
        }
        if (length <= http_body_limit) {
            length = length * 10 + (size_t)(digit - '0');
        }
    }
    parser->has_length = true;
    parser->content_length = length;
    return 200;
}

static unsigned store_header(http_parser *parser, cnet_http_slice line)
{
    if (parser->request.field_count == http_max_fields) {
        return 431;
    }
    http_field field;
    if (!parse_field(line, &field)) {
        return 400;
    }
    parser->request.fields[parser->request.field_count++] = field;
    if (http_slice_equal(field.name, "host", true)) {
        if (parser->has_host || !host_valid(field.value)) {
            return 400;
        }
        parser->has_host = true;
    } else if (http_slice_equal(field.name, "content-length", true)) {
        return read_content_length(parser, field.value);
    } else if (http_slice_equal(field.name, "transfer-encoding", true)) {
        if (parser->chunked || !http_slice_equal(field.value, "chunked", true)) {
            return 400;
        }
        parser->chunked = true;
    } else if (http_slice_equal(field.name, "connection", true)) {
        parser->request.close |= connection_closes(field.value);
    } else if (http_slice_equal(field.name, "expect", true)) {
        if (parser->expect || !http_slice_equal(field.value, "100-continue", true)) {
            return 417;
        }
        parser->expect = true;
    }
    return 200;
}

static unsigned finish_headers(http_parser *parser)
{
    if (!parser->has_host || (parser->chunked && parser->has_length)) {
        return 400;
    }
    if (parser->content_length > http_body_limit) {
        return 413;
    }
    parser->phase = parser->chunked ? http_chunk_line : http_fixed_body;
    return parser->expect && (parser->chunked || parser->content_length != 0) ? 100U : 200U;
}

static bool chunk_extensions_valid(cnet_http_slice line, size_t index)
{
    while (index < line.length) {
        while (index < line.length && whitespace(line.data[index])) {
            ++index;
        }
        if (index == line.length || line.data[index++] != ';') {
            return false;
        }
        while (index < line.length && whitespace(line.data[index])) {
            ++index;
        }
        const size_t name_start = index;
        while (index < line.length && token_char((unsigned char)line.data[index])) {
            ++index;
        }
        if (index == name_start) {
            return false;
        }
        size_t assignment = index;
        while (assignment < line.length && whitespace(line.data[assignment])) {
            ++assignment;
        }
        if (assignment == line.length || line.data[assignment] != '=') {
            continue;
        }
        index = assignment + 1;
        while (index < line.length && whitespace(line.data[index])) {
            ++index;
        }
        const size_t value_start = index;
        if (index < line.length && line.data[index] == '"') {
            ++index;
            while (index < line.length && line.data[index] != '"') {
                if (line.data[index] == '\\') {
                    ++index;
                }
                if (index == line.length || !field_char((unsigned char)line.data[index++])) {
                    return false;
                }
            }
            if (index == line.length) {
                return false;
            }
            ++index;
        } else {
            while (index < line.length && token_char((unsigned char)line.data[index])) {
                ++index;
            }
            if (index == value_start) {
                return false;
            }
        }
    }
    return true;
}

static unsigned chunk_size(http_parser *parser, cnet_http_slice line)
{
    size_t index = 0;
    size_t size = 0;
    for (; index < line.length; ++index) {
        const unsigned digit = hex_value((unsigned char)line.data[index]);
        if (digit >= 16) {
            break;
        }
        size = size * 16 + digit;
        if (size > http_body_limit - parser->decoded_length) {
            return 413;
        }
    }
    if (index == 0 || !chunk_extensions_valid(line, index)) {
        return 400;
    }
    parser->chunk_remaining = size;
    parser->phase = size == 0 ? http_trailers : http_chunk_data;
    return 200;
}

unsigned http_parse(http_parser *parser)
{
    const size_t wire_limit = http_input_capacity - 8192;
    for (;;) {
        cnet_http_slice line;
        unsigned status;
        switch (parser->phase) {
        case http_request_line:
            status = take_line(parser, http_header_limit, 414, &line);
            if (status == 200) {
                status = parse_request_line(&parser->request, line);
                parser->phase = http_headers;
            }
            break;
        case http_headers:
            status = take_line(parser, http_header_limit, 431, &line);
            if (status == 200) {
                status = line.length != 0 ? store_header(parser, line) : finish_headers(parser);
            }
            break;
        case http_fixed_body:
            if (parser->length - parser->cursor < parser->content_length) {
                return 0;
            }
            parser->request.body =
                (cnet_http_slice){parser->input + parser->cursor, parser->content_length};
            parser->cursor += parser->content_length;
            return 200;
        case http_chunk_line:
            status = take_line(parser, wire_limit, 413, &line);
            if (status == 200) {
                status = chunk_size(parser, line);
                if (parser->phase == http_trailers) {
                    parser->trailer_start = parser->cursor;
                }
            }
            break;
        case http_chunk_data: {
            const size_t end = parser->cursor + parser->chunk_remaining;
            if (end + 2 > wire_limit) {
                return 413;
            }
            if (parser->length < end + 2) {
                return 0;
            }
            if (parser->input[end] != '\r' || parser->input[end + 1] != '\n') {
                return 400;
            }
            memcpy(parser->decoded + parser->decoded_length, parser->input + parser->cursor,
                   parser->chunk_remaining);
            parser->decoded_length += parser->chunk_remaining;
            parser->cursor = end + 2;
            parser->scan = parser->cursor;
            parser->phase = http_chunk_line;
            status = 200;
            break;
        }
        case http_trailers: {
            const size_t trailer_end = parser->trailer_start + http_header_limit;
            const size_t limit = trailer_end < wire_limit ? trailer_end : wire_limit;
            status = take_line(parser, limit, 431, &line);
            if (status == 200) {
                if (line.length == 0) {
                    parser->request.body =
                        (cnet_http_slice){parser->decoded, parser->decoded_length};
                    return 200;
                }
                http_field field;
                if (!parse_field(line, &field)) {
                    return 400;
                }
            }
            break;
        }
        default:
            return 500;
        }
        if (status != 200) {
            return status;
        }
    }
}

void http_parser_consume(http_parser *parser)
{
    const size_t remaining = parser->length - parser->cursor;
    if (remaining != 0) {
        memmove(parser->input, parser->input + parser->cursor, remaining);
    }
    memset(&parser->request, 0, offsetof(cnet_http_request, fields));
    const size_t state_offset = offsetof(http_parser, phase);
    memset((unsigned char *)parser + state_offset, 0, offsetof(http_parser, input) - state_offset);
    parser->length = remaining;
}
