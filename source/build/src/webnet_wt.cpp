// WebTransport for players who join from a web browser: the host's side.
// See webnet.h.
//
// A page reaches a host with
//
//     new WebTransport("https://<address>:<port>/...", { serverCertificateHashes })
//
// That is a QUIC connection, HTTP/3 on top of it, and one HTTP request that
// opens a session. From then on the two sides exchange datagrams, and each
// datagram is one of the game's. This file is that server, cut down to what a
// match needs: one session per connection, datagrams only, and no streams for
// the page to use.
//
//   QUIC and TLS 1.3   quicly and picotls (source/quicly, source/picotls)
//   HTTP/3             webnet_wt_h3.cpp for the bytes, this file for the streams
//   the certificate    webnet_certs.cpp
//
// Nothing here owns a socket or a thread. A connection moves when a datagram
// arrives (input), when the game sends one (send) and when the clock is ticked
// (tick); the owner puts the resulting UDP datagrams on the wire.
//
// A game datagram is never held back. QUIC limits how fast stream data may be
// sent, but it sends datagrams as they come, like the UDP socket a native
// player is on; one that is lost stays lost, and the game's own layer repeats
// what matters.

#include "webnet.h"

#include "webnet_wt_h3.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
# include <winsock2.h>
# include <ws2tcpip.h>
# include <windows.h>
#else
# include <fcntl.h>
# include <netinet/in.h>
# include <sys/socket.h>
# include <unistd.h>
# ifdef __linux__
#  include <sys/syscall.h>
# endif
#endif

// The two libraries are C, and their headers lean on C99 habits that a C++
// compiler accepts but remarks on.
#if defined(__GNUC__)
# pragma GCC diagnostic push
# pragma GCC diagnostic ignored "-Wunused-parameter"
# pragma GCC diagnostic ignored "-Wmissing-field-initializers"
# pragma GCC diagnostic ignored "-Wsign-compare"
# pragma GCC diagnostic ignored "-Wpedantic"
#endif
#if defined(__clang__)
# pragma clang diagnostic ignored "-Wunknown-warning-option"
# pragma clang diagnostic ignored "-Wc99-extensions"
# pragma clang diagnostic ignored "-Wc99-designator"
# pragma clang diagnostic ignored "-Wc++20-designator"
# pragma clang diagnostic ignored "-Wgnu-anonymous-struct"
# pragma clang diagnostic ignored "-Wnested-anon-types"
# pragma clang diagnostic ignored "-Wextern-c-compat"
#endif

// quicly's and picotls's headers are C, and cast "const" away in a few inline
// functions; the game's C++ warnings need not report that.
#if defined __GNUC__
# pragma GCC diagnostic push
# pragma GCC diagnostic ignored "-Wcast-qual"
#endif
#include "quicly.h"
#include "quicly/defaults.h"
#include "quicly/streambuf.h"
#include "picotls/minicrypto.h"
#if defined __GNUC__
# pragma GCC diagnostic pop
#endif

#if defined(__GNUC__)
# pragma GCC diagnostic pop
#endif

extern "C"
{
// From micro-ecc, the elliptic-curve code picotls uses. Declared here rather
// than through its header so that the game needs no include path for it.
typedef int (*uECC_RNG_Function)(uint8_t *dest, unsigned size);
void uECC_set_rng(uECC_RNG_Function rng_function);

#ifdef _WIN32
// The system's random numbers. This entry of advapi32 exists from Windows XP
// on; the documented replacement, BCryptGenRandom, needs Vista.
BOOLEAN NTAPI SystemFunction036(PVOID buffer, ULONG length);
#endif
}

// The test that throws malformed connection attempts at a host
// (tests/webnet/wt) raises this, so that it is not turned away at the door.
#ifndef WEBNET_WT_ACCEPT_PER_SECOND
# define WEBNET_WT_ACCEPT_PER_SECOND 8
#endif

namespace
{

enum
{
    // As many as webnet.cpp keeps for both transports together.
    MAX_PEERS = 32,

    // The UDP payload neither side exceeds. 1200 bytes is what every path
    // must carry for QUIC to work at all, so a connection that opens can also
    // carry a full game datagram: nothing waits for the path to be measured.
    PACKET_SIZE = 1200,

    // A browser's first packets come before it knows PACKET_SIZE and may be
    // larger (Chrome: 1250). Nothing sensible is larger than this.
    LARGEST_INPUT = 1600,

    // The shortest QUIC packet: a header byte, a packet number, and the
    // sixteen bytes that seal it with four more for the header's protection.
    SMALLEST_INPUT = 21,

    // What a QUIC packet adds around a game datagram, apart from the
    // connection ID: header byte, packet number, seal, frame type, frame
    // length, and the session's number.
    DATAGRAM_OVERHEAD = 1 + QUICLY_SEND_PN_SIZE + 16 + 1 + 2 + 1,

    PACKETS_PER_FLUSH = 8,

    // A browser that has not opened its session by now is not going to.
    SETUP_TIMEOUT_MS = 10000,

    // Told to the browser, which tells its own; QUIC ends the connection when
    // nothing has arrived for the smaller of the two.
    IDLE_TIMEOUT_MS = 30000,

    // With no game traffic the host sends a few bytes this often. The browser
    // has to acknowledge them, which keeps both idle timers from running out
    // while it is there, and lets ours run out when it is not.
    KEEPALIVE_MS = 10000,

    // A fresh connection attempt from an address that already has a
    // connection takes its place once the old one has been silent this long.
    REPLACE_AFTER_MS = 3000,

    // New connections cost a key exchange and a signature each. This many may
    // start at once, and this many more per second after that.
    ACCEPT_BURST = 16,
    ACCEPT_PER_SECOND = WEBNET_WT_ACCEPT_PER_SECOND,
};

// quicly treats a clock reading of zero as "no reading", so its clock starts
// well above that whatever the owner's starts at.
const double CLOCK_START = 1048576.0;

struct peer_t
{
    quicly_conn_t *conn;       // null: the slot is free
    sockaddr_in6 address;      // as the owner gave it, and as it is given back
    uint32_t serial;           // tells this connection from a later one in the same slot
    uint64_t startedMs;
    uint64_t heardMs;          // when a packet of the browser's was last accepted
    uint64_t sentMs;           // when the host last sent something of its own
    int64_t sessionStream;     // the request that opened the WebTransport session; -1 before
    int64_t controlStream;     // our HTTP/3 control stream; -1 before
    bool http3Started;
    bool open;                 // the session is open: game datagrams flow

    // Set inside quicly's callbacks, where a connection cannot be ended;
    // acted on as soon as quicly returns.
    bool ending;
    uint64_t endCode;
    const char *endReason;
};

// What a stream is for.
enum
{
    ROLE_OURS,           // opened by the host: nothing arrives on it
    ROLE_UNTYPED,        // one-way, from the browser, its type not read yet
    ROLE_REQUEST,        // two-way, from the browser, its request not complete yet
    ROLE_SESSION,        // the request that opened the session; it ends when the session does
    ROLE_IGNORED,        // everything on it is thrown away
};

struct stream_t
{
    quicly_streambuf_t buffer;   // first: quicly's buffer functions find it through stream->data
    int role;
    uint64_t skip;               // bytes of a frame still to be stepped over
};

// One datagram from the wire while it is being worked on. quicly opens packets
// where they lie, so it gets a copy; game datagrams found inside are kept here
// and handed to the owner only after quicly has returned, because the owner
// may answer at once, or drop the player, and quicly cannot be entered twice.
struct input_t
{
    uint8_t packet[LARGEST_INPUT];
    uint8_t store[LARGEST_INPUT];
    struct
    {
        uint16_t offset, size;
    } found[LARGEST_INPUT / 4];
    unsigned count;
    size_t stored;
    input_t *outer;
};

bool active;
webnet_host_io io;

peer_t peers[MAX_PEERS];
uint32_t nextSerial;
input_t *currentInput;

double quicClock = CLOCK_START;
uint64_t certificateCheckedMs;
bool certificateWarned;
double failureLoggedAt;
bool randomFailed;

double acceptTokens;
uint64_t acceptRefilledMs;

quicly_context_t quic;
quicly_cid_plaintext_t nextConnectionId;
ptls_context_t tls;
ptls_iovec_t certificate;
ptls_minicrypto_secp256r1sha256_sign_certificate_t signer;

// ---- Small things --------------------------------------------------------------

void say(int level, const char *format, ...)
{
    if (!io.log)
        return;

    char text[256];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof(text), format, args);
    va_end(args);
    io.log(level, text);
}

// For the log: 192.0.2.1:23513 or [2001:db8::1]:23513 (the latter unshortened).
const char *describe(const sockaddr_in6 *a, char *out, size_t capacity)
{
    static const uint8_t mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
    auto const b = (const uint8_t *)&a->sin6_addr;
    auto const p = (const uint8_t *)&a->sin6_port;
    unsigned const port = p[0] << 8 | p[1];

    if (!memcmp(b, mapped, sizeof(mapped)))
        snprintf(out, capacity, "%u.%u.%u.%u:%u", b[12], b[13], b[14], b[15], port);
    else
        snprintf(out, capacity, "[%x:%x:%x:%x:%x:%x:%x:%x]:%u", b[0] << 8 | b[1], b[2] << 8 | b[3], b[4] << 8 | b[5],
                 b[6] << 8 | b[7], b[8] << 8 | b[9], b[10] << 8 | b[11], b[12] << 8 | b[13], b[14] << 8 | b[15], port);
    return out;
}

// quicly compares whole addresses, including fields the owner may or may not
// fill in. It is always given this plain form: family, port and address.
sockaddr_in6 plain_address(const sockaddr_in6 *a)
{
    sockaddr_in6 out;
    memset(&out, 0, sizeof(out));
    out.sin6_family = AF_INET6;
    out.sin6_port = a->sin6_port;
    out.sin6_addr = a->sin6_addr;
    return out;
}

peer_t *find_peer(const sockaddr_in6 *address)
{
    for (auto &p : peers)
        if (p.conn != nullptr && p.address.sin6_port == address->sin6_port
            && !memcmp(&p.address.sin6_addr, &address->sin6_addr, sizeof(address->sin6_addr)))
            return &p;
    return nullptr;
}

peer_t *peer_of(quicly_conn_t *conn)
{
    return (peer_t *)*quicly_get_data(conn);
}

quicly_error_t application_error(uint64_t code)
{
    return QUICLY_ERROR_FROM_APPLICATION_ERROR_CODE(code);
}

void set_clock(uint64_t nowMs)
{
    // The owner's clock only goes forward, but quicly must never see it step back.
    double const t = CLOCK_START + (double)nowMs;
    if (t > quicClock)
        quicClock = t;
}

void read_clock(quicly_now_t *, double *now)
{
    *now = quicClock;
}

// ---- Random numbers ------------------------------------------------------------
// Straight from the operating system. Keys are made a few times per
// connection, so there is nothing to gain from a generator of our own.

bool os_random(void *out, size_t size)
{
#if defined(_WIN32)
    return SystemFunction036(out, (ULONG)size) != 0;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || defined(__DragonFly__)
    arc4random_buf(out, size);
    return true;
#else
    auto p = (uint8_t *)out;

# if defined(__linux__) && defined(SYS_getrandom)
    while (size > 0)
    {
        long const n = syscall(SYS_getrandom, p, size, 0);
        if (n > 0)
        {
            p += n;
            size -= (size_t)n;
        }
        else if (errno != EINTR)
            break;   // a kernel older than 3.17 has no such call: read the device instead
    }
    if (size == 0)
        return true;
# endif

    int const fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    while (size > 0)
    {
        ssize_t const n = read(fd, p, size);
        if (n > 0)
        {
            p += n;
            size -= (size_t)n;
        }
        else if (n == 0 || errno != EINTR)
            break;
    }
    close(fd);
    return size == 0;
#endif
}

void random_bytes(void *out, size_t size)
{
    // There is no way to report failure from here. The buffer is cleared so
    // that nothing depends on what happened to be in it, and every connection
    // is ended at the next opportunity (see check_random).
    if (!os_random(out, size))
    {
        memset(out, 0, size);
        randomFailed = true;
    }
}

int random_for_curves(uint8_t *out, unsigned size)
{
    random_bytes(out, size);
    return !randomFailed;
}

// ---- Ending a connection -------------------------------------------------------

// Sends the closing notice if there is one to send, and frees the connection.
// `error` is zero when the connection is already over, or broken in a way
// that makes a notice pointless.
void close_connection(quicly_conn_t *conn, const sockaddr_in6 *address, quicly_error_t error)
{
    *quicly_get_data(conn) = nullptr;

    if (error != 0 && quicly_get_state(conn) < QUICLY_STATE_CLOSING)
        quicly_close(conn, error, "");

    if (quicly_get_state(conn) == QUICLY_STATE_CLOSING)
    {
        quicly_address_t to, from;
        struct iovec packets[2];
        uint8_t buffer[2 * PACKET_SIZE];
        size_t count = 2;

        // QUIC would repeat the notice whenever the browser sends more. The
        // owner forgets the address as soon as the connection is gone, so no
        // more of its packets come this way; the notice goes out twice now
        // instead, in case one is lost. A browser that misses both gives up
        // when its idle timer runs out.
        if (quicly_send(conn, &to, &from, packets, &count, buffer, sizeof(buffer)) == 0)
            for (size_t i = 0; i < count; ++i)
                for (int copy = 0; copy < 2; ++copy)
                    io.udp_send(address, packets[i].iov_base, packets[i].iov_len);
    }

    quicly_free(conn);
}

// Ends a peer's connection and frees its slot. `tellOwner` is false when the
// owner asked for it (drop, shutdown) or keeps the address for a connection
// that takes this one's place.
void end_peer(peer_t *peer, bool tellOwner, quicly_error_t error, const char *why)
{
    quicly_conn_t *const conn = peer->conn;
    sockaddr_in6 const address = peer->address;
    bool const wasOpen = peer->open;
    char name[64];

    // The slot is free before anything is called that could look at it.
    memset(peer, 0, sizeof(*peer));

    close_connection(conn, &address, error);

    if (wasOpen)
        say(WEBNET_LOG_INFO, "WebTransport: the browser at %s is gone (%s).", describe(&address, name, sizeof(name)), why);
    else if (quicClock - failureLoggedAt >= 1000)
    {
        // Worth a line, because it is what a wrong clock or an outdated web
        // build looks like from here; not worth one per packet if somebody
        // is knocking on the port.
        failureLoggedAt = quicClock;
        say(WEBNET_LOG_INFO, "WebTransport: a connection from %s did not open (%s).", describe(&address, name, sizeof(name)), why);
    }

    if (tellOwner && io.closed)
        io.closed(&address);
}

void end_later(peer_t *peer, uint64_t code, const char *why)
{
    if (peer->ending)
        return;
    peer->ending = true;
    peer->endCode = code;
    peer->endReason = why;
}

// ---- Sending -------------------------------------------------------------------

// Puts on the wire whatever quicly has ready for this peer. Returns false when
// the connection turned out to be over; the peer is then gone.
bool flush(peer_t *peer)
{
    for (int round = 0; round < 4; ++round)
    {
        quicly_address_t to, from;
        struct iovec packets[PACKETS_PER_FLUSH];
        uint8_t buffer[PACKETS_PER_FLUSH * PACKET_SIZE];
        size_t count = PACKETS_PER_FLUSH;

        quicly_error_t const ret = quicly_send(peer->conn, &to, &from, packets, &count, buffer, sizeof(buffer));
        if (ret == QUICLY_ERROR_FREE_CONNECTION)
        {
            // Nothing arrived for IDLE_TIMEOUT_MS.
            end_peer(peer, true, 0, "it stopped answering");
            return false;
        }
        if (ret != 0)
        {
            end_peer(peer, true, 0, "internal error while sending");
            return false;
        }

        for (size_t i = 0; i < count; ++i)
            io.udp_send(&peer->address, packets[i].iov_base, packets[i].iov_len);
        if (count < PACKETS_PER_FLUSH)
            break;
    }
    return true;
}

// The largest game datagram that fits in one packet to this peer.
size_t largest_datagram(peer_t *peer)
{
    size_t room = PACKET_SIZE - DATAGRAM_OVERHEAD - quicly_get_remote_cid(peer->conn)->len;

    // The browser also says how large a datagram frame it takes: zero for none at all.
    size_t const taken = quicly_get_remote_transport_parameters(peer->conn)->max_datagram_frame_size;
    if (taken < 5)
        return 0;
    if (room > taken - 4)
        room = taken - 4;
    return room;
}

// ---- HTTP/3 --------------------------------------------------------------------
// The streams of a connection. The host opens three one-way streams of its
// own (control, and the two that header compression wants to exist), the
// browser opens the same three and then one two-way stream per request. The
// first request that asks for WebTransport becomes the session.

void start_http3(peer_t *peer)
{
    static const uint8_t types[3] = { webnet_h3::STREAM_CONTROL, webnet_h3::STREAM_QPACK_ENCODER,
                                      webnet_h3::STREAM_QPACK_DECODER };
    peer->http3Started = true;

    for (uint8_t const type : types)
    {
        quicly_stream_t *stream;
        if (quicly_open_stream(peer->conn, &stream, 1) != 0)
        {
            end_later(peer, webnet_h3::ERROR_INTERNAL, "out of memory");
            return;
        }

        uint8_t bytes[webnet_h3::MAX_PREFACE];
        size_t size = 1;
        bytes[0] = type;
        if (type == webnet_h3::STREAM_CONTROL)
        {
            size = webnet_h3::write_control_preface(bytes);
            peer->controlStream = stream->stream_id;
        }
        quicly_streambuf_egress_write(stream, bytes, size);
    }
}

// Tells the browser that a stream it opened is not wanted.
void refuse_stream(quicly_stream_t *stream, uint64_t code)
{
    if (!quicly_stream_is_unidirectional(stream->stream_id) && quicly_sendstate_is_open(&stream->sendstate))
        quicly_reset_stream(stream, application_error(code));
    quicly_request_stop(stream, application_error(code));
}

void answer_request(quicly_stream_t *stream, int status)
{
    uint8_t bytes[webnet_h3::MAX_RESPONSE];
    size_t const size = webnet_h3::write_response(bytes, status);

    if (!quicly_sendstate_is_open(&stream->sendstate))
        return;
    quicly_streambuf_egress_write(stream, bytes, size);
    if (status != 200)
        quicly_streambuf_egress_shutdown(stream);   // a session's stream stays open for as long as the session
}

void handle_request(peer_t *peer, quicly_stream_t *stream, stream_t *s, const uint8_t *block, size_t size)
{
    webnet_h3::request request;
    s->role = ROLE_IGNORED;

    if (!webnet_h3::read_request(block, size, &request))
    {
        answer_request(stream, 400);
        return;
    }
    if (!request.is_webtransport())
    {
        // There are no pages here. Any path is accepted for a session, so
        // that the web build is free to choose one.
        answer_request(stream, 404);
        return;
    }
    if (peer->sessionStream >= 0)
    {
        refuse_stream(stream, webnet_h3::ERROR_REQUEST_REJECTED);   // one session per connection
        return;
    }
    if (largest_datagram(peer) == 0)
    {
        answer_request(stream, 400);   // a browser that takes no datagrams cannot play
        return;
    }

    answer_request(stream, 200);
    s->role = ROLE_SESSION;
    peer->sessionStream = stream->stream_id;
    peer->open = true;

    char name[64];
    say(WEBNET_LOG_INFO, "WebTransport: a browser connected from %s.", describe(&peer->address, name, sizeof(name)));
}

// Reads the type of a one-way stream. Returns how many bytes that took; zero
// when the type has not fully arrived.
size_t read_stream_type(quicly_stream_t *stream, stream_t *s, ptls_iovec_t input)
{
    const uint8_t *p = input.base;
    uint64_t type;
    if (!webnet_h3::get_varint(&p, input.base + input.len, &type))
        return 0;

    // The browser's settings and its header compression traffic need no
    // action: nothing they could say changes what the host does. Anything
    // else is a stream the host has no use for.
    if (type == webnet_h3::STREAM_WEBTRANSPORT)
        refuse_stream(stream, webnet_h3::ERROR_WEBTRANSPORT_STREAM_REJECTED);
    else if (type != webnet_h3::STREAM_CONTROL && type != webnet_h3::STREAM_QPACK_ENCODER
             && type != webnet_h3::STREAM_QPACK_DECODER)
        refuse_stream(stream, webnet_h3::ERROR_STREAM_CREATION);

    s->role = ROLE_IGNORED;
    return (size_t)(p - input.base);
}

// Reads the frames of a two-way stream up to its request. Returns how many
// bytes are done with; the rest is waited for.
size_t read_request_frames(peer_t *peer, quicly_stream_t *stream, stream_t *s, ptls_iovec_t input)
{
    const uint8_t *const end = input.base + input.len;
    size_t used = 0;

    while (s->role == ROLE_REQUEST && used < input.len)
    {
        if (s->skip > 0)
        {
            size_t const n = s->skip < input.len - used ? (size_t)s->skip : input.len - used;
            used += n;
            s->skip -= n;
            continue;
        }

        const uint8_t *p = input.base + used;
        uint64_t type, length;
        if (!webnet_h3::get_varint(&p, end, &type) || !webnet_h3::get_varint(&p, end, &length))
            break;

        if (type == webnet_h3::FRAME_WEBTRANSPORT_STREAM)
        {
            // Not a request but a stream of the session. The game has no use for those.
            refuse_stream(stream, webnet_h3::ERROR_WEBTRANSPORT_STREAM_REJECTED);
            s->role = ROLE_IGNORED;
        }
        else if (type != webnet_h3::FRAME_HEADERS)
        {
            // Frames of unknown types may come first and are to be ignored.
            s->skip = length;
            used = (size_t)(p - input.base);
        }
        else if (length > webnet_h3::MAX_REQUEST_BLOCK)
        {
            refuse_stream(stream, webnet_h3::ERROR_EXCESSIVE_LOAD);
            s->role = ROLE_IGNORED;
        }
        else if ((uint64_t)(end - p) < length)
            break;   // the stream's window is larger than MAX_REQUEST_BLOCK, so the rest can arrive
        else
            handle_request(peer, stream, s, p, (size_t)length);
    }

    return used;
}

void on_stream_receive(quicly_stream_t *stream, size_t offset, const void *data, size_t size)
{
    if (quicly_streambuf_ingress_receive(stream, offset, data, size) != 0)
        return;

    peer_t *const peer = peer_of(stream->conn);
    auto const s = (stream_t *)stream->data;
    ptls_iovec_t const input = quicly_streambuf_ingress_get(stream);
    size_t used = 0;

    if (peer == nullptr)
        s->role = ROLE_IGNORED;
    else if (s->role == ROLE_UNTYPED)
        used = read_stream_type(stream, s, input);
    else if (s->role == ROLE_REQUEST)
        used = read_request_frames(peer, stream, s, input);

    // After the request, a session's stream carries only what newer drafts
    // use to manage streams and to say why a session closes. Its end is all
    // that matters here.
    if (s->role == ROLE_IGNORED || s->role == ROLE_SESSION || s->role == ROLE_OURS)
        used = input.len;
    if (used > 0)
        quicly_streambuf_ingress_shift(stream, used);

    if (s->role == ROLE_SESSION && quicly_recvstate_transfer_complete(&stream->recvstate))
        end_later(peer, webnet_h3::ERROR_NO_ERROR, "the page closed its session");
}

void on_stream_reset(quicly_stream_t *stream, quicly_error_t)
{
    peer_t *const peer = peer_of(stream->conn);
    if (peer != nullptr && ((stream_t *)stream->data)->role == ROLE_SESSION)
        end_later(peer, webnet_h3::ERROR_NO_ERROR, "the page closed its session");
}

void on_stream_stop(quicly_stream_t *stream, quicly_error_t)
{
    peer_t *const peer = peer_of(stream->conn);
    if (peer != nullptr && ((stream_t *)stream->data)->role == ROLE_SESSION)
        end_later(peer, webnet_h3::ERROR_NO_ERROR, "the page closed its session");
}

const quicly_stream_callbacks_t streamCallbacks = {
    quicly_streambuf_destroy, quicly_streambuf_egress_shift, quicly_streambuf_egress_emit,
    on_stream_stop,           on_stream_receive,             on_stream_reset,
};

quicly_error_t on_stream_open(quicly_stream_open_t *, quicly_stream_t *stream)
{
    int const ret = quicly_streambuf_create(stream, sizeof(stream_t));
    if (ret != 0)
        return ret;

    stream->callbacks = &streamCallbacks;

    auto const s = (stream_t *)stream->data;
    if (!quicly_stream_is_client_initiated(stream->stream_id))
        s->role = ROLE_OURS;
    else if (quicly_stream_is_unidirectional(stream->stream_id))
        s->role = ROLE_UNTYPED;
    else
        s->role = ROLE_REQUEST;
    return 0;
}

// A QUIC datagram arrived. Over HTTP/3 it starts with the number of the
// session it belongs to (the request stream's number divided by four,
// RFC 9297); the rest is the game's.
void on_datagram(quicly_receive_datagram_frame_t *, quicly_conn_t *conn, ptls_iovec_t payload)
{
    peer_t *const peer = peer_of(conn);
    input_t *const in = currentInput;
    if (peer == nullptr || !peer->open || in == nullptr)
        return;

    const uint8_t *p = payload.base, *const end = payload.base + payload.len;
    uint64_t session;
    if (!webnet_h3::get_varint(&p, end, &session) || session != (uint64_t)peer->sessionStream / 4 || p == end)
        return;

    size_t const size = (size_t)(end - p);
    if (in->count == sizeof(in->found) / sizeof(in->found[0]) || size > sizeof(in->store) - in->stored)
        return;

    memcpy(in->store + in->stored, p, size);
    in->found[in->count].offset = (uint16_t)in->stored;
    in->found[in->count].size = (uint16_t)size;
    in->stored += size;
    ++in->count;
}

// ---- TLS -----------------------------------------------------------------------

// A browser offers the protocols it can speak on the connection. HTTP/3 is
// the only one that carries WebTransport.
int on_client_hello(ptls_on_client_hello_t *, ptls_t *connection, ptls_on_client_hello_parameters_t *params)
{
    for (size_t i = 0; i < params->negotiated_protocols.count; ++i)
    {
        ptls_iovec_t const name = params->negotiated_protocols.list[i];
        if (name.len == 2 && !memcmp(name.base, "h3", 2))
            return ptls_set_negotiated_protocol(connection, "h3", 2);
    }
    return PTLS_ALERT_NO_APPLICATION_PROTOCOL;
}

// The certificate changes every ten days (see platform/gen-webnet-certs.py),
// possibly while the host is running.
void choose_certificate(void)
{
    webnet_blob const blob = webnet_cert_wt((int64_t)time(nullptr));
    certificate = ptls_iovec_init(blob.data, blob.size);
    tls.certificates.list = &certificate;
    tls.certificates.count = blob.size != 0 ? 1 : 0;
}

void set_up_contexts(void)
{
    static ptls_key_exchange_algorithm_t *keyExchanges[] = { &ptls_minicrypto_x25519, &ptls_minicrypto_secp256r1, nullptr };

    // ChaCha20 first: the built-in AES is written to run in constant time
    // without the processor's help, and is several times slower. QUIC still
    // needs AES-128 for the first packets of a connection, before a cipher
    // has been agreed.
    static ptls_cipher_suite_t *cipherSuites[] = { &ptls_minicrypto_chacha20poly1305sha256, &ptls_minicrypto_aes128gcmsha256,
                                                   &ptls_minicrypto_aes256gcmsha384, nullptr };

    static ptls_on_client_hello_t clientHello = { on_client_hello };
    static quicly_stream_open_t streamOpen = { on_stream_open };
    static quicly_receive_datagram_frame_t datagramReceiver = { on_datagram };
    static quicly_now_t clockSource = { read_clock };

    webnet_blob const key = webnet_key_raw();

    memset(&tls, 0, sizeof(tls));
    tls.random_bytes = random_bytes;
    tls.get_time = &ptls_get_time;
    tls.key_exchanges = keyExchanges;
    tls.cipher_suites = cipherSuites;
    tls.server_cipher_preference = 1;
    tls.on_client_hello = &clientHello;
    ptls_minicrypto_init_secp256r1sha256_sign_certificate(&signer, ptls_iovec_init(key.data, key.size));
    tls.sign_certificate = &signer.super;
    choose_certificate();

    quic = quicly_spec_context;
    quic.tls = &tls;
    quicly_amend_ptls_context(quic.tls);
    quic.stream_open = &streamOpen;
    quic.receive_datagram_frame = &datagramReceiver;
    quic.now = &clockSource;

    // Both directions keep to PACKET_SIZE: ours by the first setting, the
    // browser's because the second is what we tell it we accept.
    quic.initial_egress_max_udp_payload_size = PACKET_SIZE;
    quic.transport_params.max_udp_payload_size = PACKET_SIZE;
    quic.transport_params.max_datagram_frame_size = UINT16_MAX;
    quic.transport_params.max_idle_timeout = IDLE_TIMEOUT_MS;

    // The browser needs three one-way streams and one request. The rest is
    // slack: streams that are refused still count until they are closed.
    quic.transport_params.max_streams_uni = 8;
    quic.transport_params.max_streams_bidi = 8;

    // How much stream data the browser may send before the host has read it.
    // This bounds what one connection can make the host hold.
    quic.transport_params.max_stream_data.uni = 32 * 1024;
    quic.transport_params.max_stream_data.bidi_local = 32 * 1024;
    quic.transport_params.max_stream_data.bidi_remote = 32 * 1024;
    quic.transport_params.max_data = 128 * 1024;
    quic.max_crypto_bytes = 16 * 1024;

    // A peer is its address, so a connection cannot move to another one.
    quic.transport_params.disable_active_migration = 1;

    // The newest WebTransport drafts want this extension offered, though it
    // only concerns streams.
    quic.transport_params.reset_stream_at = 1;

    // Marking packets for congestion notification needs a socket option per
    // packet, which the owner's send callback has no way to pass on.
    quic.egress[0].ecn = QUICLY_ECN_MODE_OFF;

    // quicly gives up on a handshake after a multiple of the round-trip time,
    // which on a local network is a fraction of a second: too soon for a
    // browser that is busy starting up. SETUP_TIMEOUT_MS is the limit instead.
    quic.handshake_timeout_rtt_multiplier = 1000000;
}

// ---- Receiving -----------------------------------------------------------------

bool take_accept_token(uint64_t nowMs)
{
    acceptTokens += (double)(nowMs - acceptRefilledMs) * ACCEPT_PER_SECOND / 1000.0;
    acceptRefilledMs = nowMs;
    if (acceptTokens > ACCEPT_BURST)
        acceptTokens = ACCEPT_BURST;
    if (acceptTokens < 1)
        return false;
    acceptTokens -= 1;
    return true;
}

// A slot for a new connection. When all are taken, the one that has spent the
// longest without opening its session makes room: it is the likeliest to be a
// stray packet rather than a player.
peer_t *take_slot(void)
{
    peer_t *oldest = nullptr;
    for (auto &p : peers)
    {
        if (p.conn == nullptr)
            return &p;
        if (!p.open && (oldest == nullptr || p.startedMs < oldest->startedMs))
            oldest = &p;
    }

    if (oldest != nullptr)
        end_peer(oldest, true, application_error(webnet_h3::ERROR_EXCESSIVE_LOAD), "too many connections");
    return oldest;
}

void send_version_negotiation(const sockaddr_in6 *to, quicly_decoded_packet_t *packet)
{
    // The answer lists the versions spoken here; the browser then starts over with one of them.
    static const uint32_t versions[] = { QUICLY_PROTOCOL_VERSION_1, 0 };
    uint8_t out[600];   // two connection IDs of up to 255 bytes, and a few numbers

    size_t const size = quicly_send_version_negotiation(&quic, packet->cid.src, packet->cid.dest.encrypted, versions, out);
    io.udp_send(to, out, size);
}

// The first packet from an address with no connection. Returns the new peer,
// or null; `ours` is set when the packet was QUIC and has been dealt with.
peer_t *accept_connection(const sockaddr_in6 *address, const sockaddr_in6 *plain, quicly_decoded_packet_t *packet,
                          uint64_t nowMs, bool *ours)
{
    uint8_t const first = packet->octets.base[0];

    if (packet->version != QUICLY_PROTOCOL_VERSION_1)
    {
        // Version zero marks a negotiation packet itself, which only servers send.
        if (packet->version != 0)
        {
            send_version_negotiation(address, packet);
            *ours = true;
        }
        return nullptr;
    }

    // Only an opening packet starts a connection, and a browser must name it
    // with at least eight random bytes.
    if ((first & QUICLY_PACKET_TYPE_BITMASK) != QUICLY_PACKET_TYPE_INITIAL
        || packet->cid.dest.encrypted.len < QUICLY_MIN_INITIAL_DCID_LEN)
        return nullptr;

    if (tls.certificates.count == 0)
    {
        if (!certificateWarned)
            say(WEBNET_LOG_ERROR, "WebTransport: the built-in certificates do not cover today's date, so players cannot join from "
                                  "a web browser this way. Check the computer's clock, or use a newer version.");
        certificateWarned = true;
        return nullptr;
    }
    if (randomFailed || !take_accept_token(nowMs))
        return nullptr;

    // This opens the packet with keys made from the bytes in its header, so
    // a datagram that only looks like QUIC gets no further.
    quicly_conn_t *conn = nullptr;
    ++nextConnectionId.master_id;
    // (quicly only reads the address; its parameter is not "const".)
    auto const source = const_cast<sockaddr *>(reinterpret_cast<const sockaddr *>(plain));
    if (quicly_accept(&conn, &quic, nullptr, source, packet, nullptr, &nextConnectionId, nullptr, nullptr) != 0
        || conn == nullptr)
        return nullptr;
    *ours = true;

    peer_t *const peer = take_slot();
    if (peer == nullptr)
    {
        say(WEBNET_LOG_WARNING, "WebTransport: a browser was turned away because %d are connected already.", MAX_PEERS);
        close_connection(conn, address, application_error(webnet_h3::ERROR_EXCESSIVE_LOAD));
        return nullptr;
    }

    memset(peer, 0, sizeof(*peer));
    peer->conn = conn;
    peer->address = *address;
    peer->serial = ++nextSerial;
    peer->startedMs = peer->heardMs = peer->sentMs = nowMs;
    peer->sessionStream = peer->controlStream = -1;
    *quicly_get_data(conn) = peer;
    return peer;
}

// True for a packet that opens a connection other than the one the peer has.
// A browser names a new connection with random bytes of its choosing, and
// keeps them in every opening packet until it has heard from the host; after
// that it uses the name the host chose, which is the empty one.
bool opens_another_connection(peer_t *peer, quicly_decoded_packet_t *packet)
{
    return (packet->octets.base[0] & (QUICLY_LONG_HEADER_BIT | QUICLY_PACKET_TYPE_BITMASK)) == QUICLY_PACKET_TYPE_INITIAL
           && packet->version == QUICLY_PROTOCOL_VERSION_1 && packet->datagram_size >= QUICLY_MIN_CLIENT_INITIAL_SIZE
           && packet->cid.dest.encrypted.len >= QUICLY_MIN_INITIAL_DCID_LEN
           && !quicly_cid_is_equal(quicly_get_original_dcid(peer->conn), packet->cid.dest.encrypted);
}

// If the system's random numbers ever fail, no key made since can be trusted.
// Returns true when that happened; every connection has then been ended.
bool check_random(void)
{
    if (!randomFailed)
        return false;

    bool any = false;
    for (auto &p : peers)
    {
        if (p.conn == nullptr)
            continue;
        end_peer(&p, true, 0, "no random numbers");
        any = true;
    }
    if (any)
        say(WEBNET_LOG_ERROR, "WebTransport: the system gave no random numbers; connections from web browsers were closed.");
    return true;
}

// After quicly has worked on a peer's packets: start HTTP/3 once the keys for
// it exist, hand over the game datagrams that arrived, and send what is due.
void settle(peer_t *peer, input_t *in)
{
    if (!peer->http3Started && quicly_get_state(peer->conn) == QUICLY_STATE_CONNECTED && quicly_connection_is_ready(peer->conn))
        start_http3(peer);

    // The owner may answer from inside deliver(), or drop this very peer.
    uint32_t const serial = peer->serial;
    sockaddr_in6 const address = peer->address;
    for (unsigned i = 0; i < in->count; ++i)
    {
        io.deliver(&address, in->store + in->found[i].offset, in->found[i].size);
        if (peer->conn == nullptr || peer->serial != serial)
            return;
    }

    if (peer->ending)
        end_peer(peer, true, application_error(peer->endCode), peer->endReason);
    else if (quicly_get_state(peer->conn) >= QUICLY_STATE_CLOSING)
    {
        // Either the browser said goodbye or quicly found its traffic invalid.
        // quicly_close is refused in this state, and the notice, if one is
        // owed, goes out from close_connection.
        const char *phrase = "";
        uint64_t frame;
        int byBrowser = 0;
        quicly_error_t const error = quicly_get_close_reason(peer->conn, &frame, &phrase, &byBrowser);

        // The number is QUIC's or HTTP/3's error code; 0x100 is a plain goodbye.
        char why[96];
        snprintf(why, sizeof(why), "%s, code 0x%llx", byBrowser ? "closed by the browser" : "its traffic was invalid",
                 (unsigned long long)(QUICLY_ERROR_IS_QUIC(error) ? QUICLY_ERROR_GET_ERROR_CODE(error) : (uint64_t)error));
        end_peer(peer, true, 0, why);
    }
    else
        flush(peer);
}

} // namespace

// picotls's key exchange asks for random numbers through this function, which
// normally comes from one of its own source files. That file is left out (it
// reads the system's generator through layers the game does not need) and
// this takes its place.
extern "C" void ptls_minicrypto_random_bytes(void *buf, size_t len)
{
    random_bytes(buf, len);
}

// ---- The interface (webnet.h) --------------------------------------------------

void webnet_wt::init(const webnet_host_io &hostIo)
{
    if (active)
        shutdown();

    io = hostIo;
    memset(peers, 0, sizeof(peers));
    currentInput = nullptr;
    certificateCheckedMs = 0;
    certificateWarned = false;
    acceptTokens = ACCEPT_BURST;
    acceptRefilledMs = 0;

    uint8_t probe[16];
    randomFailed = !os_random(probe, sizeof(probe));
    if (randomFailed)
    {
        say(WEBNET_LOG_ERROR, "WebTransport: the system gives no random numbers, so players cannot join from a web browser this way.");
        return;
    }

    uECC_set_rng(random_for_curves);
    set_up_contexts();
    active = true;
}

void webnet_wt::shutdown(void)
{
    if (!active)
        return;

    for (auto &p : peers)
        if (p.conn != nullptr)
            end_peer(&p, false, application_error(webnet_h3::ERROR_NO_ERROR), "the host shut down");
    active = false;
}

bool webnet_wt::has_peer(const sockaddr_in6 *peer)
{
    return active && find_peer(peer) != nullptr;
}

void webnet_wt::drop(const sockaddr_in6 *address)
{
    peer_t *const peer = active ? find_peer(address) : nullptr;
    if (peer != nullptr)
        end_peer(peer, false, application_error(webnet_h3::ERROR_NO_ERROR), "dropped by the host");
}

bool webnet_wt::input(const sockaddr_in6 *from, const void *data, size_t size, uint64_t nowMs)
{
    if (!active || size < SMALLEST_INPUT || size > LARGEST_INPUT)
        return false;

    // Every QUIC packet has the second-highest bit of its first byte set. A
    // connection starts with a "long" packet (the highest bit too) that fills
    // at least 1200 bytes; the game's own traffic and WebRTC's look different.
    uint8_t const first = *(const uint8_t *)data;
    peer_t *peer = find_peer(from);
    if (peer == nullptr ? (size < QUICLY_MIN_CLIENT_INITIAL_SIZE || (first & 0xc0) != 0xc0) : !(first & QUICLY_QUIC_BIT))
        return false;

    set_clock(nowMs);

    input_t in;
    in.count = 0;
    in.stored = 0;
    in.outer = currentInput;
    currentInput = &in;
    memcpy(in.packet, data, size);

    sockaddr_in6 plain = plain_address(from);
    bool ours = peer != nullptr;

    // One UDP datagram can hold several QUIC packets.
    for (size_t offset = 0; offset < size;)
    {
        quicly_decoded_packet_t packet;
        if (quicly_decode_packet(&quic, &packet, in.packet, size, &offset) == SIZE_MAX)
            break;

        if (peer != nullptr && nowMs - peer->heardMs >= REPLACE_AFTER_MS && opens_another_connection(peer, &packet))
        {
            // The browser that had this address is gone without a word (it
            // crashed, or a router gave its port to someone else). The owner
            // is not told: the address stays a browser player's.
            end_peer(peer, false, 0, "a new connection came from the same address");
            peer = nullptr;
        }

        if (peer == nullptr)
        {
            if (!packet.first_packet)
                break;
            peer = accept_connection(from, &plain, &packet, nowMs, &ours);
            if (peer == nullptr)
                break;
            continue;
        }

        quicly_error_t const ret = quicly_receive(peer->conn, nullptr, (sockaddr *)&plain, &packet);
        if (ret == 0)
            peer->heardMs = nowMs;
        else if (ret != QUICLY_ERROR_PACKET_IGNORED && ret != QUICLY_ERROR_DECRYPTION_FAILED
                 && quicly_get_state(peer->conn) < QUICLY_STATE_CLOSING)
        {
            // quicly may have been left half-way through something: the
            // connection is freed without another call into it.
            currentInput = in.outer;
            end_peer(peer, true, 0, "internal error while receiving");
            return true;
        }

        if (quicly_get_state(peer->conn) >= QUICLY_STATE_CLOSING)
            break;
    }

    currentInput = in.outer;

    if (check_random())
        return ours;
    if (peer != nullptr)
        settle(peer, &in);
    return ours;
}

bool webnet_wt::send(const sockaddr_in6 *to, const void *data, size_t size, uint64_t nowMs)
{
    peer_t *const peer = active ? find_peer(to) : nullptr;
    if (peer == nullptr || !peer->open || peer->ending || size == 0 || size > largest_datagram(peer))
        return false;

    set_clock(nowMs);

    uint8_t frame[PACKET_SIZE];
    size_t const prefix = webnet_h3::put_varint(frame, (uint64_t)peer->sessionStream / 4);
    memcpy(frame + prefix, data, size);

    ptls_iovec_t datagram = ptls_iovec_init(frame, prefix + size);
    quicly_send_datagram_frames(peer->conn, &datagram, 1);
    peer->sentMs = nowMs;

    // Sent now rather than at the next tick: quicly keeps only a few
    // datagrams waiting, and the game's are not to wait at all.
    flush(peer);
    return true;
}

void webnet_wt::tick(uint64_t nowMs)
{
    if (!active)
        return;

    set_clock(nowMs);
    if (check_random())
        return;

    if (nowMs - certificateCheckedMs >= 1000)
    {
        certificateCheckedMs = nowMs;
        choose_certificate();
    }

    for (auto &p : peers)
    {
        if (p.conn == nullptr)
            continue;

        if (!p.open && nowMs - p.startedMs >= SETUP_TIMEOUT_MS)
        {
            end_peer(&p, true, application_error(webnet_h3::ERROR_NO_ERROR), "it took too long");
            continue;
        }

        if (p.open && nowMs - p.sentMs >= KEEPALIVE_MS)
        {
            quicly_stream_t *const control = p.controlStream >= 0 ? quicly_get_stream(p.conn, p.controlStream) : nullptr;
            uint8_t bytes[8];
            if (control != nullptr && quicly_sendstate_is_open(&control->sendstate))
                quicly_streambuf_egress_write(control, bytes, webnet_h3::write_keepalive(bytes));
            p.sentMs = nowMs;
        }

        // Retransmissions, acknowledgements that were held back, and the idle timer.
        if (quicly_get_state(p.conn) >= QUICLY_STATE_CLOSING)
            end_peer(&p, true, 0, "it was closed");
        else if (quicly_get_first_timeout(p.conn) <= (int64_t)quicClock)
            flush(&p);
    }
}
