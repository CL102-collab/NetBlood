// The little of HTTP/3 that a WebTransport session needs. See webnet_wt_h3.h.
//
// A browser opens a WebTransport session with one HTTP/3 request:
//
//     :method = CONNECT, :protocol = webtransport, :scheme, :authority, :path
//
// and the host answers with status 200. Before that each side says what it
// supports in a SETTINGS frame on its control stream. That is all the HTTP
// there is; the game's datagrams then travel as QUIC datagrams.
//
// Headers are compressed with QPACK (RFC 9204). The host tells the browser not
// to refer to earlier headers (a table capacity of zero, which is the
// default), so a header is either an entry of the fixed table in the RFC or
// spelled out, possibly Huffman-coded. Only the method and the protocol are
// read; every other header is stepped over.

#include "webnet_wt_h3.h"

#include <string.h>

namespace webnet_h3
{

// ---- Numbers -------------------------------------------------------------------

bool get_varint(const uint8_t **cursor, const uint8_t *end, uint64_t *value)
{
    const uint8_t *p = *cursor;
    if (p >= end)
        return false;

    // The top two bits of the first byte give the length: 1, 2, 4 or 8 bytes.
    size_t const length = (size_t)1 << (p[0] >> 6);
    if ((size_t)(end - p) < length)
        return false;

    uint64_t v = p[0] & 0x3f;
    for (size_t i = 1; i < length; ++i)
        v = (v << 8) | p[i];

    *value = v;
    *cursor = p + length;
    return true;
}

size_t varint_size(uint64_t value)
{
    return value < 0x40 ? 1 : value < 0x4000 ? 2 : value < 0x40000000 ? 4 : 8;
}

size_t put_varint(uint8_t *out, uint64_t value)
{
    size_t const length = varint_size(value);
    static const uint8_t tag[9] = { 0, 0x00, 0x40, 0, 0x80, 0, 0, 0, 0xc0 };

    for (size_t i = 0; i < length; ++i)
        out[i] = (uint8_t)(value >> (8 * (length - 1 - i)));
    out[0] |= tag[length];
    return length;
}

// ---- What the host sends -------------------------------------------------------

size_t write_control_preface(uint8_t *out)
{
    // WebTransport over HTTP/3 is still a draft, and each run of drafts names
    // itself with a different setting. Chrome (through version 158 at least)
    // and Firefox look for the oldest one; the later ones are sent as well so
    // that a browser which has moved on still finds the one it wants. A
    // browser ignores settings it does not know.
    static const struct
    {
        uint64_t id, value;
    } settings[] = {
        { 0x08, 1 },          // extended CONNECT (RFC 9220): requests may carry :protocol
        { 0x33, 1 },          // HTTP datagrams (RFC 9297)
        { 0xffd277, 1 },      // HTTP datagrams as numbered before the RFC
        { 0x2b603742, 1 },    // WebTransport, drafts 02 to 06
        { 0xc671706a, 1 },    // WebTransport, drafts 07 to 12: sessions allowed at once
        { 0x14e9cd29, 1 },    // WebTransport, drafts 13 and 14: the same
        { 0x2c7cf000, 1 },    // WebTransport, drafts 15 and 16: enabled
        { 0x20b8933b, 1 },    // WebTransport, draft 17: enabled
    };

    uint8_t body[MAX_PREFACE];
    size_t length = 0;
    for (auto const &s : settings)
    {
        length += put_varint(body + length, s.id);
        length += put_varint(body + length, s.value);
    }

    size_t n = 0;
    n += put_varint(out + n, STREAM_CONTROL);
    n += put_varint(out + n, FRAME_SETTINGS);
    n += put_varint(out + n, length);
    memcpy(out + n, body, length);
    return n + length;
}

size_t write_keepalive(uint8_t *out)
{
    // Frame types of the form 31 * N + 33 are reserved for exactly this: they
    // carry no meaning and must be ignored (RFC 9114 section 7.2.8).
    out[0] = 0x21;
    out[1] = 0;
    return 2;
}

// Writes a header whose name and value are both spelled out, uncompressed
// (RFC 9204 section 4.5.6).
static size_t put_literal_header(uint8_t *out, const char *name, const char *value)
{
    size_t const nameLength = strlen(name), valueLength = strlen(value);
    size_t n = 0;

    // The name's length shares its first byte with three flag bits, so only
    // lengths below 7 fit there; longer ones continue in the next byte.
    if (nameLength < 7)
        out[n++] = (uint8_t)(0x20 | nameLength);
    else
    {
        out[n++] = 0x27;
        out[n++] = (uint8_t)(nameLength - 7);   // names here are far shorter than 134
    }
    memcpy(out + n, name, nameLength);
    n += nameLength;

    out[n++] = (uint8_t)valueLength;            // and values far shorter than 127
    memcpy(out + n, value, valueLength);
    return n + valueLength;
}

size_t write_response(uint8_t *out, int status)
{
    uint8_t block[MAX_RESPONSE];
    size_t length = 0;

    // Two zero bytes say that the block refers to no earlier headers.
    block[length++] = 0;
    block[length++] = 0;

    // The status is an entry of the fixed table: 25 is ":status 200", 27 is
    // 404 and 67 is 400. An entry number shares its byte with two flag bits;
    // 67 does not fit in the six left over and continues in a second byte.
    if (status == 200)
        block[length++] = 0xc0 | 25;
    else if (status == 404)
        block[length++] = 0xc0 | 27;
    else
    {
        block[length++] = 0xc0 | 63;
        block[length++] = 67 - 63;
    }

    // The first drafts had the server name the draft it speaks. Chrome still
    // sends its side of this and strips ours; later drafts ignore the header.
    if (status == 200)
        length += put_literal_header(block + length, "sec-webtransport-http3-draft", "draft02");

    size_t n = 0;
    n += put_varint(out + n, FRAME_HEADERS);
    n += put_varint(out + n, length);
    memcpy(out + n, block, length);
    return n + length;
}

// ---- Reading a request ---------------------------------------------------------

// The Huffman code of HPACK (RFC 7541 appendix B), which QPACK shares: the
// code and its length in bits for each byte value 0 to 255, then for the
// end-of-string marker.
static const struct
{
    uint32_t code;
    uint8_t bits;
} huffman[257] = {
    {0x1ff8, 13}, {0x7fffd8, 23}, {0xfffffe2, 28}, {0xfffffe3, 28}, {0xfffffe4, 28}, {0xfffffe5, 28},
    {0xfffffe6, 28}, {0xfffffe7, 28}, {0xfffffe8, 28}, {0xffffea, 24}, {0x3ffffffc, 30}, {0xfffffe9, 28},
    {0xfffffea, 28}, {0x3ffffffd, 30}, {0xfffffeb, 28}, {0xfffffec, 28}, {0xfffffed, 28}, {0xfffffee, 28},
    {0xfffffef, 28}, {0xffffff0, 28}, {0xffffff1, 28}, {0xffffff2, 28}, {0x3ffffffe, 30}, {0xffffff3, 28},
    {0xffffff4, 28}, {0xffffff5, 28}, {0xffffff6, 28}, {0xffffff7, 28}, {0xffffff8, 28}, {0xffffff9, 28},
    {0xffffffa, 28}, {0xffffffb, 28}, {0x14, 6}, {0x3f8, 10}, {0x3f9, 10}, {0xffa, 12},
    {0x1ff9, 13}, {0x15, 6}, {0xf8, 8}, {0x7fa, 11}, {0x3fa, 10}, {0x3fb, 10},
    {0xf9, 8}, {0x7fb, 11}, {0xfa, 8}, {0x16, 6}, {0x17, 6}, {0x18, 6},
    {0x0, 5}, {0x1, 5}, {0x2, 5}, {0x19, 6}, {0x1a, 6}, {0x1b, 6},
    {0x1c, 6}, {0x1d, 6}, {0x1e, 6}, {0x1f, 6}, {0x5c, 7}, {0xfb, 8},
    {0x7ffc, 15}, {0x20, 6}, {0xffb, 12}, {0x3fc, 10}, {0x1ffa, 13}, {0x21, 6},
    {0x5d, 7}, {0x5e, 7}, {0x5f, 7}, {0x60, 7}, {0x61, 7}, {0x62, 7},
    {0x63, 7}, {0x64, 7}, {0x65, 7}, {0x66, 7}, {0x67, 7}, {0x68, 7},
    {0x69, 7}, {0x6a, 7}, {0x6b, 7}, {0x6c, 7}, {0x6d, 7}, {0x6e, 7},
    {0x6f, 7}, {0x70, 7}, {0x71, 7}, {0x72, 7}, {0xfc, 8}, {0x73, 7},
    {0xfd, 8}, {0x1ffb, 13}, {0x7fff0, 19}, {0x1ffc, 13}, {0x3ffc, 14}, {0x22, 6},
    {0x7ffd, 15}, {0x3, 5}, {0x23, 6}, {0x4, 5}, {0x24, 6}, {0x5, 5},
    {0x25, 6}, {0x26, 6}, {0x27, 6}, {0x6, 5}, {0x74, 7}, {0x75, 7},
    {0x28, 6}, {0x29, 6}, {0x2a, 6}, {0x7, 5}, {0x2b, 6}, {0x76, 7},
    {0x2c, 6}, {0x8, 5}, {0x9, 5}, {0x2d, 6}, {0x77, 7}, {0x78, 7},
    {0x79, 7}, {0x7a, 7}, {0x7b, 7}, {0x7ffe, 15}, {0x7fc, 11}, {0x3ffd, 14},
    {0x1ffd, 13}, {0xffffffc, 28}, {0xfffe6, 20}, {0x3fffd2, 22}, {0xfffe7, 20}, {0xfffe8, 20},
    {0x3fffd3, 22}, {0x3fffd4, 22}, {0x3fffd5, 22}, {0x7fffd9, 23}, {0x3fffd6, 22}, {0x7fffda, 23},
    {0x7fffdb, 23}, {0x7fffdc, 23}, {0x7fffdd, 23}, {0x7fffde, 23}, {0xffffeb, 24}, {0x7fffdf, 23},
    {0xffffec, 24}, {0xffffed, 24}, {0x3fffd7, 22}, {0x7fffe0, 23}, {0xffffee, 24}, {0x7fffe1, 23},
    {0x7fffe2, 23}, {0x7fffe3, 23}, {0x7fffe4, 23}, {0x1fffdc, 21}, {0x3fffd8, 22}, {0x7fffe5, 23},
    {0x3fffd9, 22}, {0x7fffe6, 23}, {0x7fffe7, 23}, {0xffffef, 24}, {0x3fffda, 22}, {0x1fffdd, 21},
    {0xfffe9, 20}, {0x3fffdb, 22}, {0x3fffdc, 22}, {0x7fffe8, 23}, {0x7fffe9, 23}, {0x1fffde, 21},
    {0x7fffea, 23}, {0x3fffdd, 22}, {0x3fffde, 22}, {0xfffff0, 24}, {0x1fffdf, 21}, {0x3fffdf, 22},
    {0x7fffeb, 23}, {0x7fffec, 23}, {0x1fffe0, 21}, {0x1fffe1, 21}, {0x3fffe0, 22}, {0x1fffe2, 21},
    {0x7fffed, 23}, {0x3fffe1, 22}, {0x7fffee, 23}, {0x7fffef, 23}, {0xfffea, 20}, {0x3fffe2, 22},
    {0x3fffe3, 22}, {0x3fffe4, 22}, {0x7ffff0, 23}, {0x3fffe5, 22}, {0x3fffe6, 22}, {0x7ffff1, 23},
    {0x3ffffe0, 26}, {0x3ffffe1, 26}, {0xfffeb, 20}, {0x7fff1, 19}, {0x3fffe7, 22}, {0x7ffff2, 23},
    {0x3fffe8, 22}, {0x1ffffec, 25}, {0x3ffffe2, 26}, {0x3ffffe3, 26}, {0x3ffffe4, 26}, {0x7ffffde, 27},
    {0x7ffffdf, 27}, {0x3ffffe5, 26}, {0xfffff1, 24}, {0x1ffffed, 25}, {0x7fff2, 19}, {0x1fffe3, 21},
    {0x3ffffe6, 26}, {0x7ffffe0, 27}, {0x7ffffe1, 27}, {0x3ffffe7, 26}, {0x7ffffe2, 27}, {0xfffff2, 24},
    {0x1fffe4, 21}, {0x1fffe5, 21}, {0x3ffffe8, 26}, {0x3ffffe9, 26}, {0xffffffd, 28}, {0x7ffffe3, 27},
    {0x7ffffe4, 27}, {0x7ffffe5, 27}, {0xfffec, 20}, {0xfffff3, 24}, {0xfffed, 20}, {0x1fffe6, 21},
    {0x3fffe9, 22}, {0x1fffe7, 21}, {0x1fffe8, 21}, {0x7ffff3, 23}, {0x3fffea, 22}, {0x3fffeb, 22},
    {0x1ffffee, 25}, {0x1ffffef, 25}, {0xfffff4, 24}, {0xfffff5, 24}, {0x3ffffea, 26}, {0x7ffff4, 23},
    {0x3ffffeb, 26}, {0x7ffffe6, 27}, {0x3ffffec, 26}, {0x3ffffed, 26}, {0x7ffffe7, 27}, {0x7ffffe8, 27},
    {0x7ffffe9, 27}, {0x7ffffea, 27}, {0x7ffffeb, 27}, {0xffffffe, 28}, {0x7ffffec, 27}, {0x7ffffed, 27},
    {0x7ffffee, 27}, {0x7ffffef, 27}, {0x7fffff0, 27}, {0x3ffffee, 26}, {0x3fffffff, 30},
};

enum
{
    HUFFMAN_END = 256,
    HUFFMAN_LONGEST = 30,
};

// Decodes a Huffman-coded string into `out` (which gets a closing zero).
// Returns false when the coding is invalid, or the text is longer than the
// room given: such a string is none of the short ones looked for.
static bool huffman_decode(const uint8_t *src, size_t size, char *out, size_t capacity)
{
    uint32_t code = 0;
    int bits = 0;
    size_t length = 0;

    for (size_t i = 0; i < size; ++i)
    {
        for (int bit = 7; bit >= 0; --bit)
        {
            code = (code << 1) | ((src[i] >> bit) & 1);
            if (++bits > HUFFMAN_LONGEST)
                return false;

            // No code is the start of another, so the first match is the symbol.
            for (int symbol = 0; symbol <= HUFFMAN_END; ++symbol)
            {
                if (huffman[symbol].bits != bits || huffman[symbol].code != code)
                    continue;
                if (symbol == HUFFMAN_END || length + 1 >= capacity)
                    return false;
                out[length++] = (char)symbol;
                code = 0;
                bits = 0;
                break;
            }
        }
    }

    // What is left over is padding: fewer than eight bits, all ones.
    if (bits > 7 || code != (1u << bits) - 1)
        return false;

    out[length] = 0;
    return true;
}

// Reads a number that starts in the low `prefixBits` bits of a byte and, when
// it does not fit there, continues in the following bytes (RFC 7541 section 5.1).
static bool get_prefixed(const uint8_t **cursor, const uint8_t *end, int prefixBits, uint64_t *value)
{
    const uint8_t *p = *cursor;
    if (p >= end)
        return false;

    uint64_t const limit = (1u << prefixBits) - 1;
    uint64_t v = *p++ & limit;
    if (v == limit)
    {
        for (int shift = 0;; shift += 7)
        {
            if (p >= end || shift > 28)   // nothing in a header block is anywhere near 2^28 long
                return false;
            uint8_t const b = *p++;
            v += (uint64_t)(b & 0x7f) << shift;
            if (!(b & 0x80))
                break;
        }
    }

    *value = v;
    *cursor = p;
    return true;
}

// Reads a string: a flag for Huffman coding, a length, the bytes. The flag is
// the bit just above the length's prefix. The text is copied to `out` when it
// fits; otherwise `out` is left empty, which is not an error.
static bool get_string(const uint8_t **cursor, const uint8_t *end, int prefixBits, char *out, size_t capacity)
{
    if (*cursor >= end)
        return false;

    bool const coded = (**cursor >> prefixBits) & 1;
    uint64_t length;
    if (!get_prefixed(cursor, end, prefixBits, &length) || length > (uint64_t)(end - *cursor))
        return false;

    const uint8_t *text = *cursor;
    *cursor += length;
    out[0] = 0;

    if (coded)
    {
        // The names and values looked for are letters, digits and dashes, which
        // code to a byte or less each: one that fits is no longer than this coded.
        if (length <= capacity && !huffman_decode(text, (size_t)length, out, capacity))
            out[0] = 0;
    }
    else if (length < capacity)
    {
        memcpy(out, text, (size_t)length);
        out[length] = 0;
    }
    return true;
}

static void copy_text(char *to, size_t capacity, const char *from)
{
    size_t const length = strlen(from);
    if (length < capacity)
        memcpy(to, from, length + 1);
    else
        to[0] = 0;
}

static void note_header(request *r, const char *name, const char *value)
{
    if (!strcmp(name, ":method"))
        copy_text(r->method, sizeof(r->method), value);
    else if (!strcmp(name, ":protocol"))
        copy_text(r->protocol, sizeof(r->protocol), value);
}

bool request::is_webtransport() const
{
    // The protocol was renamed in draft 14.
    return !strcmp(method, "CONNECT") && (!strcmp(protocol, "webtransport") || !strcmp(protocol, "webtransport-h3"));
}

bool read_request(const uint8_t *block, size_t size, request *out)
{
    memset(out, 0, sizeof(*out));

    const uint8_t *p = block, *end = block + size;

    // Two numbers come first: how many earlier headers the block relies on,
    // and a base for referring to them. Anything but none cannot be read here.
    uint64_t required, base;
    if (!get_prefixed(&p, end, 8, &required) || !get_prefixed(&p, end, 7, &base) || required != 0)
        return false;

    // The method entries of the fixed table (RFC 9204 appendix A), 15 to 21.
    static const char *const methods[] = { "CONNECT", "DELETE", "GET", "HEAD", "OPTIONS", "POST", "PUT" };

    while (p < end)
    {
        uint8_t const first = *p;
        char name[24], value[24];
        uint64_t index;

        if (first & 0x80)
        {
            // A whole header from a table. Bit 6 says the fixed one.
            if (!(first & 0x40) || !get_prefixed(&p, end, 6, &index))
                return false;
            if (index >= 15 && index <= 21)
                note_header(out, ":method", methods[index - 15]);
        }
        else if (first & 0x40)
        {
            // The name from a table (bit 4: the fixed one), the value spelled out.
            if (!(first & 0x10) || !get_prefixed(&p, end, 4, &index) || !get_string(&p, end, 7, value, sizeof(value)))
                return false;
            if (index >= 15 && index <= 21)
                note_header(out, ":method", value);
        }
        else if (first & 0x20)
        {
            // Name and value both spelled out. ":protocol" always comes this way: it is not in the table.
            if (!get_string(&p, end, 3, name, sizeof(name)) || !get_string(&p, end, 7, value, sizeof(value)))
                return false;
            note_header(out, name, value);
        }
        else
            return false;   // the two remaining forms refer to earlier headers
    }

    return true;
}

} // namespace webnet_h3
