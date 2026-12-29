#include "HTTP.h"

#include <kstddef.h>

#include "TcpConnection.h"
#include "TCP.h"
#include "../core/fb.h"
#include "../core/memory/memory.h"
#include "../file_management/VFS.h"
#include "../utils/comparison.h"

list<HTTP*> HTTP::instances = {};

uint16_t HTTP::request::get_size() const
{
    auto size = strlen(method) + strlen(uri) + strlen(version) + 6; //  for 3 * '\r' + '\n'
    for (uint16_t i = 0; i < num_headers; i++)
    {
        auto h = headers[i];
        size += strlen(h.name) + strlen(h.value) + 4; // +4 for ':', ' ', '\r', '\n'
    }

    return size + 2; // +2 for trailing '\r' + '\n'
}

HTTP::response::response(const void* packet, uint16_t packet_size) : method(nullptr), status(0), reason(nullptr),
                                                                     headers(nullptr), num_headers(0)
{
    auto cpacket = (const char*)packet;
    uint16_t remaining_size = packet_size;

    const char* method_end = find_char(cpacket, ' ', packet_size);
    if (method_end == nullptr)
        return;

    // Get method
    uint16_t method_len = method_end - cpacket;
    method = new char[method_len + 1];
    method[method_len] = '\0';
    memcpy(method, cpacket, method_len);

    // Update pointers and sizes
    remaining_size -= method_len + 1; // + ' '
    cpacket += method_len + 1;

    // Get status code
    if (remaining_size < 3 + 1)
        return;
    status = parse_status_code(cpacket);
    if (status == 0)
        return;

    // Update pointers and sizes
    remaining_size -= 3 + 1; // + ' '
    cpacket += 3 + 1;

    // Get reason
    const char* reason_end = find_char(cpacket, '\r', remaining_size);
    if (reason_end == nullptr || reason_end + 2 > cpacket + remaining_size)
    {
        status = 0;
        return;
    }
    uint16_t reason_len = reason_end - cpacket;
    reason = new char[reason_len + 1];
    memcpy(reason, cpacket, reason_len);

    // Update pointers and sizes
    remaining_size -= reason_len + 2; // + \r + \n
    cpacket += reason_len + 2;

    // Get num headers
    num_headers = count_headers(cpacket, remaining_size);
    if (num_headers == (uint16_t)-1)
    {
        status = 0;
        num_headers = 0;
        return;
    }

    if (num_headers == 0)
        return;

    // Get headers
    headers = new header_t[num_headers];
    for (uint16_t i = 0; i < num_headers; i++)
    {
        // Get header name
        const char* header_name_end = find_char(cpacket, ':', remaining_size);
        if (header_name_end == nullptr)
        {
            num_headers = i; // Keep the headers parsed so far
            return;
        }
        uint16_t header_name_len = header_name_end - cpacket;
        headers[i].name = new char[header_name_len + 1];
        headers[i].name[header_name_len] = '\0';
        memcpy(headers[i].name, cpacket, header_name_len);

        // Update pointers and sizes
        cpacket += header_name_len + 1; // + ':'
        remaining_size -= header_name_len + 1;

        // Get header value
        const char* header_value_end = find_char(cpacket, '\r', remaining_size);
        if (header_value_end == nullptr)
        {
            delete[] headers[i].name;
            num_headers = i;
            return;
        }
        uint16_t header_value_len = header_value_end - cpacket;
        headers[i].value = new char[header_value_len + 1];
        headers[i].value[header_value_len] = '\0';
        bool starts_with_space = header_value_len && *cpacket == ' ';
        memcpy(headers[i].value, cpacket + starts_with_space, header_value_len - starts_with_space);
        if (starts_with_space)
            headers[i].value[header_value_len - 1] = '\0';

        // Update pointers and sizes
        cpacket += header_value_len + 2; // + \r + \n
        remaining_size -= header_value_len + 2;
    }
}

HTTP::response::~response()
{
    delete[] method;
    delete[] reason;

    for (auto i = 0; i < num_headers; i++)
    {
        delete[] headers[i].name;
        delete[] headers[i].value;
    }
    delete[] headers;
}

HTTP::header_t* HTTP::response::get_header(const char* name) const
{
    for (uint16_t i = 0; i < num_headers; i++)
    {
        const char* n = name; // name pointer
        const char* hn = headers[i].name; // header name pointer
        char nc[2] = {}; // curr carr in name stored in single character string
        char hc[2] = {}; // curr carr in header name stored in single character string

        while (*n && *hn)
        {
            // Get char in name and header name
            nc[0] = *n;
            hc[0] = *hn;
            // Ensure lowercase is used
            to_lower_in_place(nc);
            to_lower_in_place(hc);
            // If characters do not match exit
            if (nc[0] != hc[0])
                break;
            // Proceed to next char
            n++;
            hn++;
        }
        // If we did not reach the end of both name and header name, they are !=, proceed to next header
        if (*n || *hn)
            continue;

        // Header name matched, return it
        return headers + i;
    }

    return nullptr;
}

HTTP::HTTP(const char* hostname, uint16_t peer_port): TCP_listener(hostname, peer_port), Progress_bar_user()
{
    instances.add(this);
}

void HTTP::display_response(const response_t* response)
{
    printf("%s %u %s\n", response->method, response->status, response->reason);
    for (uint16_t i = 0; i < response->num_headers; i++)
        printf("%s: %s\n", response->headers[i].name, response->headers[i].value);
}

void HTTP::send_get(const char* uri)
{
    request = new request_t();

    request->method = (char*)"GET";
    request->uri = (char*)uri;
    request->version = (char*)"HTTP/1.1";
    constexpr uint16_t num_headers = 4;
    request->num_headers = num_headers;
    header_t headers[num_headers]{};
    headers[0].name = (char*)"Host";
    headers[0].value = (char*)connection->get_hostname();
    headers[1].name = (char*)"User-Agent";
    headers[1].value = (char*)"BrebOS";
    headers[2].name = (char*)"Accept";
    headers[2].value = (char*)"*/*";
    headers[3].name = (char*)"Connection";
    headers[3].value = (char*)"close";
    request->headers = headers;

    uint16_t packet_size;
    void* packet = create_packet(request, packet_size);

    state = State::GET_SENT;

    printf_info("Downloading %s from %s:%u", uri, connection->get_hostname(), connection->get_peer_port());
    connection->send_data(packet, packet_size);
}

void* HTTP::handle_response_continuation(void* packet, uint16_t packet_size)
{
    // How many bytes to load: as many bytes yet received in the chunk, clamped by packet size
    size_t n_bytes = min<size_t>(buf_capacity - buf_size, packet_size);
    memcpy(buf +  buf_size, packet, n_bytes);
    buf_size += n_bytes;

    update_progress(buf_size, buf_capacity);

    if (buf_size == buf_capacity)
    {
        if (transfer_type == TransferType::Regular)
        {
            state = State::RESPONSE_COMPLETE;
            return nullptr;
        }
        if (transfer_type == TransferType::Chunked)
        {
            // Look for trailing \r\n
            if (packet_size - n_bytes < 2 || memcmp((char*)packet + n_bytes, "\r\n", 2))
                return fail("HTTP: \\r\\n following a chunk not found, or spanning across TCP packets (not supported yet)");
            n_bytes += 2;
            // At this point, though buf_size == buf_capacity, transfer is not over, as chunked transfer only end
            // with a chunk of length 0. We now expect that chunk
            state = State::RECEIVING_CHUNK_LEN;
        }
    }

    return (char*)packet + n_bytes;
}

static constexpr uint hex_char_to_uint(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1U;
}

/** Gets chunk length and grows the body buffer accordingly
 *
 * @param packet received packet
 * @param packet_size size of the received packet
 * @return beginning address of the chunk
 */
void* HTTP::handle_chunk_length(void* packet, uint16_t packet_size)
{
    constexpr char end_of_len_signature[] = "\r\n";
    void* end_of_chunk_len = memmem(packet, packet_size, end_of_len_signature, sizeof(end_of_len_signature) - 1);

    if (end_of_chunk_len == nullptr)
        return fail("HTTP: chunk length not found");

    const size_t chunk_len_len = (char*)end_of_chunk_len - (char*)packet;
    size_t chunk_size = 0;
    size_t num_digits = 0;
    for (; num_digits < chunk_len_len; num_digits++)
    {
        const uint digit = hex_char_to_uint(((char*)packet)[num_digits]);
        if (digit == -1U)
            break; // Length may be followed by chunk extensions, which are ignored
        chunk_size = chunk_size * 16 + digit;
        // Checking the limit at each digit prevents chunk_size from overflowing
        if (chunk_size > MAX_BODY_SIZE - buf_capacity)
            return fail("HTTP: response body is too large");
    }
    if (num_digits == 0)
        return fail("HTTP: invalid chunk length");

    if (chunk_size == 0)
    {
        const size_t remaining_size = packet_size - chunk_len_len - (sizeof(end_of_len_signature) - 1);
        if (remaining_size < 2 || memcmp((char*)end_of_chunk_len + sizeof(end_of_len_signature) - 1, "\r\n", 2))
            return fail("HTTP: \\r\\n following end chunk not found, or spanning across TCP packets (not supported yet)");
        // A null chunk size indicates the end of a chunked transfer
        state = State::RESPONSE_COMPLETE;
        return nullptr;
    }

    if (!grow_buffer(chunk_size))
        return nullptr; // this is deleted

    state = State::RECEIVING_RESPONSE;

    return (char*)end_of_chunk_len + sizeof(end_of_len_signature) - 1;
}

void HTTP::on_data_received(void* packet, uint16_t packet_size)
{
    // Data is not handled all at once. Next points to the following data to be processed in the packet, if any
    // It is null otherwise
    void* next = packet;
    switch (state)
    {
        case State::GET_SENT: // Get response
            next = handle_response_descriptor(packet, packet_size);
            break;
        case State::RECEIVING_CHUNK_LEN:
        {
            next = handle_chunk_length(packet, packet_size);
            break;
        }
        case State::RECEIVING_RESPONSE: // Get response body
        {
            next = handle_response_continuation(packet, packet_size);
            break;
        }
        default:
            printf("HTTP packet received while on state %d\n", (int)state);
            connection->close(); // Deletes this
            return;
    }

    if (next == nullptr)
        return; // 'this' may be deleted at this point

    if (const uint16_t next_size = packet_size - ((char*)next - (char*)packet))
        on_data_received(next, next_size);
}

void* HTTP::handle_response_descriptor(const void* packet, uint16_t packet_size)
{
    response = new response_t(packet, packet_size);

    if (response->method == nullptr)
        return fail("HTTP: malformed response");
    if (!(state == State::GET_SENT && response->status == HTTP_OK))
    {
        if (response->status == HTTP_MOVED_PERMANENTLY)
        {
            auto location_header = response->get_header("Location");
            return fail("HTTP: redirected to %s. This is likely to happen for websites that redirect HTTP to HTTPS",
                        location_header ? location_header->value : "(no Location header)");
        }
        if (response->status == HTTP_SERVICE_UNAVAILABLE)
            return fail("HTTP: service is unavailable");
        return fail("HTTP: status is not OK (%d)", response->status);
    }

    char* cpacket = (char*)packet;
    void* end_of_headers = nullptr;
    constexpr char end_of_headers_signature[] = "\r\n\r\n";
    if ((end_of_headers = memmem(cpacket, packet_size, end_of_headers_signature, sizeof(end_of_headers_signature) - 1)) == nullptr)
        return fail("HTTP: end of headers not found");
    end_of_headers = (char*)end_of_headers + sizeof(end_of_headers_signature) - 1;
    size_t content_len = 0;

    auto content_length_header = response->get_header("Content-Length");
    if (content_length_header == nullptr)
    {
        // No content length provided: check if response is chunked
        if (auto transfer_type_header = response->get_header("Transfer-Encoding"))
        {
            if (strcmp(transfer_type_header->value, "chunked") != 0)
                return fail("HTTP: unsupported transfer type: %s", transfer_type_header->value);

            state = State::RECEIVING_CHUNK_LEN;
            transfer_type = TransferType::Chunked;

            return end_of_headers;
        }

        return fail("HTTP: no Content-Length header");
    }

    // Regular transfer

    size_t content_len_len = 0;
    while (const char c = content_length_header->value[content_len_len])
    {
        // Checking the limit at each digit prevents content_len from overflowing
        if (!DIGIT(c) || (content_len = content_len * 10 + (c - '0')) > MAX_BODY_SIZE)
            return fail("HTTP: invalid or too large Content-Length: %s", content_length_header->value);
        content_len_len++;
    }

    transfer_type = TransferType::Regular;

    if (content_len == 0)
    {
        state = State::RESPONSE_COMPLETE;
        return nullptr;
    }

    // Create a buffer to store response body
    if (!grow_buffer(content_len))
        return nullptr; // this is deleted

    // The body may span several packets: its beginning, if present in this one, is handled like the rest of it
    state = State::RECEIVING_RESPONSE;
    return end_of_headers;
}

void* HTTP::fail(const char* format, ...)
{
    va_list list;
    va_start(list, format);
    printf_error_aux(format, list);
    va_end(list);

    state = State::CLOSED;
    connection->close(); // Deletes this
    return nullptr;
}

bool HTTP::grow_buffer(size_t size)
{
    // On failure, buf is left untouched and gets freed on connection termination
    auto new_buf = (uint8_t*)realloc(buf, buf_capacity + size);
    if (new_buf == nullptr)
    {
        fail("HTTP: not enough memory to store response body");
        return false;
    }

    buf = new_buf;
    buf_capacity += size;
    return true;
}

void HTTP::on_connection_terminated(const char* error_message)
{
    if (error_message)
        printf_warn("HTTP error: %s", error_message);
    else
    {
        // Response body completely received
        if (buf_size == buf_capacity && state == State::RESPONSE_COMPLETE)
        {
            for (uint i = 0; i < buf_size; i++)
                printf("%c", buf[i]);
            FB::putchar('\n');
        }
        else if (state != State::CLOSED) // Otherwise, fail() already reported the error
            printf_error("HTTP closed with incomplete response: %zu/%zu", buf_size, buf_capacity);
    }

    state = State::CLOSED;
    delete[] buf;
    buf_size = 0;
    buf_capacity = 0;

    close_instance(this);
    // Do not write any code here as 'this' is deleted at this point!
}

void HTTP::close_instance(HTTP* instance)
{
    instances.remove(instance);
    delete instance;
}

const char* HTTP::find_char(const char* str, char c, uint16_t len)
{
    for (uint16_t i = 0; i < len; i++)
        if (str[i] == c)
            return str + i;

    return nullptr;
}

uint16_t HTTP::count_headers(const char* header_beg, uint16_t len)
{
    if (len < 4)
        return -1;
    uint16_t c = 0;
    const char* window_start = header_beg;
    while (window_start - header_beg + 3 < len) // 4 bytes are read
    {
        if (window_start[0] == '\r' && window_start[1] == '\n')
        {
            c++;
            if (window_start[2] == '\r' && window_start[3] == '\n')
                return c;
        }
        window_start++;
    }

    return -1; // Double \r \n not found, error
}

int HTTP::parse_status_code(const char str[3])
{
    if (!DIGIT(str[0]) || !DIGIT(str[1]) || !DIGIT(str[2]))
        return 0;

    return (str[0] - '0') * 100 + (str[1] - '0') * 10 + str[2] - '0';
}

void* HTTP::create_packet(const request_t* request, uint16_t& packet_size)
{
    packet_size = get_request_size(request);
    auto buf = (char*)calloc(packet_size, 1);
    auto buf_beg = buf;

    // Write method
    auto method_len = strlen(request->method);
    memcpy(buf, request->method, method_len);
    buf += method_len;
    *buf++ = ' ';

    // Write uri
    auto uri_len = strlen(request->uri);
    memcpy(buf, request->uri, uri_len);
    buf += uri_len;
    *buf++ = ' ';

    // Write version
    auto version_len = strlen(request->version);
    memcpy(buf, request->version, version_len);
    buf += version_len;
    *buf++ = '\r';
    *buf++ = '\n';

    // Write headers
    for (auto i = 0; i < request->num_headers; i++)
    {
        auto header = &request->headers[i];

        // Write header name
        auto header_name_len = strlen(header->name);
        memcpy(buf, header->name, header_name_len);
        buf += header_name_len;

        // Write separator
        *buf++ = ':';
        *buf++ = ' ';

        // Write header value
        auto header_value_len = strlen(header->value);
        memcpy(buf, header->value, header_value_len);
        buf += header_value_len;

        // Write end of header
        *buf++ = '\r';
        *buf++ = '\n';
    }

    // Write end of headers
    *buf++ = '\r';
    *buf++ = '\n';

    return buf_beg;
}

size_t HTTP::get_request_size(const request_t* request)
{
    size_t size = strlen(request->method) + 1 + strlen(request->uri) + 1 + strlen(request->version) + 2;
    // +2 for 2 * ' ' and +2 for \r\n

    for (auto i = 0; i < request->num_headers; i++)
    {
        auto header = &request->headers[i];
        size += strlen(header->name) + strlen(header->value) + 4; // +4 for :' ' and \r\n
    }

    return size + 2;
}

uint16_t HTTP::atoi(const char* str)
{
    uint16_t ret = 0;

    while (*str)
    {
        ret *= 10;
        ret += *str - '0';
        str++;
    }

    return ret;
}

HTTP::~HTTP()
{
    delete request;
    delete response;
    instances.remove(this);
}
