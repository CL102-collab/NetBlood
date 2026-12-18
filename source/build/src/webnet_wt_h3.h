// The little of HTTP/3 that a WebTransport session needs. See webnet_wt.cpp.
//
// Everything here works on plain bytes and knows nothing about QUIC, so it can
// be tested, and fed garbage, on its own.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace webnet_h3
{

// What a stream is for is told by the first number sent on it (RFC 9114
// section 6.2, RFC 9204 section 4.2, WebTransport over HTTP/3).
enum : uint64_t
{
    STREAM_CONTROL = 0x00,
    STREAM_PUSH = 0x01,
    STREAM_QPACK_ENCODER = 0x02,
    STREAM_QPACK_DECODER = 0x03,
    STREAM_WEBTRANSPORT = 0x54,
};

// Frame types (RFC 9114 section 7.2). The last one is not a real frame: it
// opens a two-way WebTransport stream, and everything after it is the
// stream's own data.
enum : uint64_t
{
    FRAME_DATA = 0x00,
    FRAME_HEADERS = 0x01,
    FRAME_SETTINGS = 0x04,
    FRAME_WEBTRANSPORT_STREAM = 0x41,
};

// Error codes sent when closing a connection or refusing a stream.
enum : uint64_t
{
    ERROR_NO_ERROR = 0x100,
    ERROR_GENERAL_PROTOCOL = 0x101,
    ERROR_INTERNAL = 0x102,
    ERROR_STREAM_CREATION = 0x103,
    ERROR_EXCESSIVE_LOAD = 0x107,
    ERROR_REQUEST_REJECTED = 0x10b,
    ERROR_WEBTRANSPORT_STREAM_REJECTED = 0x3994bd84,
};

enum
{
    // The longest request header block that is looked at. A browser's
    // WebTransport request is a few hundred bytes.
    MAX_REQUEST_BLOCK = 8192,

    // Room that write_control_preface() and write_response() never exceed.
    MAX_PREFACE = 96,
    MAX_RESPONSE = 64,
};

// QUIC's variable-length integers (RFC 9000 section 16), which HTTP/3 uses
// for every number. get_varint() moves the cursor past the number and returns
// false, leaving the cursor alone, when the bytes stop short.
bool get_varint(const uint8_t **cursor, const uint8_t *end, uint64_t *value);
size_t put_varint(uint8_t *out, uint64_t value);
size_t varint_size(uint64_t value);

// The first bytes of the host's control stream: the stream type and the
// SETTINGS frame that tells the browser WebTransport is spoken here.
size_t write_control_preface(uint8_t *out);

// A frame of a reserved type with nothing in it. The browser must ignore it;
// sending one now and then on the control stream keeps an idle connection open.
size_t write_keepalive(uint8_t *out);

// The parts of a request that decide what to do with it.
struct request
{
    char method[16];
    char protocol[24];

    bool is_webtransport() const;
};

// Reads the header block of a request (the content of a HEADERS frame).
// Returns false when it is malformed or relies on headers sent earlier, which
// the host's settings tell the browser not to do.
bool read_request(const uint8_t *block, size_t size, request *out);

// A complete HEADERS frame answering a request. A WebTransport session is
// accepted with status 200; 400 and 404 turn a request down.
size_t write_response(uint8_t *out, int status);

} // namespace webnet_h3
