// WebRTC for players who join from a web browser: the host's side. See webnet.h.
//
// A web page cannot send plain UDP, but it can open a WebRTC data channel, and a
// data channel can carry small unordered, unreliable datagrams. Two WebRTC ends
// normally trade their session descriptions through a signalling server first.
// Here there is none: everything a host would say is fixed and known to the
// page in advance (webnet_rtc_ids.h and the built-in certificate), so the page
// writes the host's description itself (platform/web/webnet-rtc.js) and the
// browser simply starts talking to the host's UDP port. What it sends is three
// protocols deep, and this file is the host's end of all three:
//
//   ICE    STUN "are you there?" requests. We answer them and never ask any of
//          our own (an "ICE lite" end). They keep coming, every few seconds,
//          for as long as the connection lives.
//   DTLS   Encryption. We are the server and show the built-in certificate.
//          Mbed TLS does this (source/mbedtls).
//   SCTP   Travels inside DTLS and carries the data channel's messages. Done
//          here, and only as far as one unreliable channel needs: we accept an
//          association, take in DATA and acknowledge it, and send each game
//          datagram once as one DATA chunk. Nothing is ever sent twice; when a
//          chunk is lost we tell the browser to stop waiting for it
//          (FORWARD-TSN), which is what the channel's "no retransmissions"
//          setting means.
//
// A peer is a UDP address and port. Nothing here blocks, opens sockets or
// starts threads: everything happens when a datagram is handed to input() and
// when tick() is called.

#include "webnet.h"

#include "webnet_rtc_ids.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <vector>

#ifdef _WIN32
# include <winsock2.h>
# include <ws2tcpip.h>
#else
# include <fcntl.h>
# include <netinet/in.h>
# include <sys/socket.h>
# include <unistd.h>
# ifdef __linux__
#  include <sys/syscall.h>
# endif
#endif

#include "mbedtls/constant_time.h"
#include "mbedtls/md.h"
#include "mbedtls/pk.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#ifdef _WIN32
// RtlGenRandom, the system's random generator. It is in every Windows since XP,
// unlike the newer BCryptGenRandom.
extern "C" __declspec(dllimport) unsigned char __stdcall SystemFunction036(void *buffer, unsigned long size);
#endif

namespace
{

enum
{
    MAX_PEERS = 32,

    SILENT_MS = 30000,           // a peer not heard from for this long is gone
    SETUP_MS = 15000,            // a new peer has this long to open its channel
    YIELD_MS = 3000,             // when full, a peer still setting up for this long gives way to a new one
    REPLACE_MS = 2000,           // see on_stun()
    FORGOTTEN_MS = 60000,        // how long a finished connection's STUN requests go unanswered

    STUN_LARGEST = 600,          // a browser's request is about 100 bytes
    DTLS_MTU = 1200,             // the largest UDP payload we send
    SCTP_LARGEST = 1160,         // the largest SCTP packet we build; DTLS adds 37 bytes around it

    RECEIVE_WINDOW = 4096,       // how many TSNs past the cumulative point we keep track of (a power of two)
    ADVERTISED_WINDOW = 1 << 20, // the receive window we tell the browser; we never hold more than a few fragments
    MAX_FRAGMENTS = 32,          // pieces of messages longer than one chunk, waiting for the rest
    LARGEST_MESSAGE = 2048,      // a longer reassembled message is dropped (game datagrams are far smaller)
    MAX_GAP_BLOCKS = 16,
    MAX_DUPLICATES = 8,
    SACK_DELAY_MS = 20,          // a lone DATA packet is acknowledged within this time
    FORWARD_MS = 1000,           // unacknowledged for this long with nothing newer sent: given up as lost
    COOKIE_MS = 60000,           // how long the cookie in our INIT-ACK stays good
    SEND_RING = 2048,            // sizes of the chunks sent last (a power of two)
};

// SCTP chunk types (RFC 9260, RFC 3758).
enum
{
    CH_DATA = 0,
    CH_INIT = 1,
    CH_INIT_ACK = 2,
    CH_SACK = 3,
    CH_HEARTBEAT = 4,
    CH_HEARTBEAT_ACK = 5,
    CH_ABORT = 6,
    CH_SHUTDOWN = 7,
    CH_SHUTDOWN_ACK = 8,
    CH_ERROR = 9,
    CH_COOKIE_ECHO = 10,
    CH_COOKIE_ACK = 11,
    CH_SHUTDOWN_COMPLETE = 14,
    CH_FORWARD_TSN = 192,
};

// What a data channel message is, as its SCTP "payload protocol identifier" (RFC 8831).
enum
{
    PPID_DCEP = 50,
    PPID_STRING = 51,
    PPID_BINARY = 53,
    PPID_STRING_EMPTY = 56,
    PPID_BINARY_EMPTY = 57,
};

// DATA chunk flags.
enum
{
    DATA_END = 1,
    DATA_BEGIN = 2,
    DATA_UNORDERED = 4,
};

struct fragment_t
{
    uint32_t tsn;
    uint32_t ppid;
    uint16_t stream;
    uint8_t flags;
    std::vector<unsigned char> data;
};

// One SCTP association. TSNs (transmission sequence numbers) count chunks and
// wrap around; they are compared with tsn_after().
struct sctp_t
{
    bool up;                     // the association is established: the channel is open
    bool forwardOk;              // the browser understands FORWARD-TSN
    uint16_t ourPort, theirPort;
    uint32_t ourTag, theirTag;   // each end's "verification tag"; a packet carries the receiver's

    // Receiving.
    uint32_t rcvCum;             // every TSN up to here has arrived or been given up by the browser
    uint32_t rcvHighest;         // the highest TSN that has arrived (rcvCum when nothing is missing)
    uint64_t rcvSeen[RECEIVE_WINDOW / 64];   // a ring of bits: which TSNs in (rcvCum, rcvHighest] have arrived
    std::vector<fragment_t> fragments;
    uint32_t duplicates[MAX_DUPLICATES];
    unsigned duplicateCount;
    bool sackOwed;               // something arrived that no SACK has reported yet
    bool sackNow;                // ... and it should be reported at once, not after a delay
    unsigned sackPackets;        // DATA packets since the last SACK
    uint64_t sackDue;            // when the delayed SACK goes out; 0 when none is waiting
    uint16_t stream;             // the stream the browser sends on; ours go out on the same one

    // Sending.
    uint32_t sndNext;            // the next DATA chunk's TSN
    uint32_t sndAcked;           // the browser has everything up to here
    uint32_t sndForward;         // we have told the browser to stop waiting for anything up to here
    uint32_t sndFreed;           // the later of the two: chunks up to here no longer count as in flight
    uint32_t inFlight;           // bytes sent and not yet acknowledged or given up
    uint32_t theirWindow;        // the browser's receive window, from its last SACK
    uint64_t sndLastData;        // when the last DATA chunk went out
    uint64_t forwardSentAt;
    uint16_t sndSize[SEND_RING];
};

struct peer_t
{
    sockaddr_in6 address;
    char name[64];               // the address as text, for the log
    char ufrag[32];              // the ICE name the browser gave this connection attempt
    uint64_t created;
    uint64_t heard;              // when it last proved to be there (a signed STUN request or a good DTLS record)
    uint64_t heardSecure;        // the same, DTLS records only
    bool dead;                   // closed; freed when the current call into this file returns

    mbedtls_ssl_context *ssl;    // made when the first DTLS record arrives
    bool secure;                 // the DTLS handshake is done
    bool writeFailed;
    const unsigned char *inData; // the datagram Mbed TLS is to read next
    size_t inSize;
    uint64_t timerStart;         // Mbed TLS's handshake retransmission timer
    uint32_t timerMiddle, timerEnd;

    sctp_t sctp;

    uint32_t received, sent, unsent;   // game datagrams, for the log
};

// A connection that has ended. A browser that has not noticed keeps sending
// STUN requests; answering them would start a new peer that can never work.
struct forgotten_t
{
    sockaddr_in6 address;
    char ufrag[32];
    uint64_t until;
};

webnet_host_io io;
bool ready;
uint64_t now;                    // the owner's clock, as of the latest call
int depth;                       // how many calls into this file are on the stack (a callback may call back in)

std::vector<peer_t *> peers;
forgotten_t forgotten[16];
unsigned forgottenNext;

mbedtls_ssl_config tlsConfig;
mbedtls_x509_crt tlsCertificate;
mbedtls_pk_context tlsKey;
const int tlsSuites[] = { MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256, 0 };

unsigned char cookieKey[32];     // signs the cookies in our INIT-ACKs; new for every run
uint32_t crc32Table[256];        // STUN's checksum (the common CRC-32)
uint32_t crc32cTable[256];       // SCTP's checksum (CRC-32C)

#ifdef WEBNET_RTC_TEST_HOOKS
// For tests only: SCTP goes straight into UDP with no DTLS around it, so that a
// script can talk to the SCTP code directly. See tests/webnet/rtc.
bool plainSctp;
#else
enum { plainSctp = 0 };
#endif

// ---- Small things -------------------------------------------------------------

uint16_t rd16(const unsigned char *p) { return (uint16_t)((p[0] << 8) | p[1]); }
uint32_t rd32(const unsigned char *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }

void wr16(unsigned char *p, size_t v)
{
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)v;
}

void wr32(unsigned char *p, uint32_t v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

size_t pad4(size_t n) { return (n + 3) & ~(size_t)3; }

// True when TSN a comes after b, allowing for wrap-around.
bool tsn_after(uint32_t a, uint32_t b) { return a != b && a - b < 0x80000000u; }

#if defined(__GNUC__)
void say(int level, const char *format, ...) __attribute__((format(printf, 2, 3)));
#endif

void say(int level, const char *format, ...)
{
    if (!io.log)
        return;

    char line[256];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    io.log(level, line);
}

void make_crc_tables(void)
{
    for (uint32_t i = 0; i < 256; ++i)
    {
        uint32_t a = i, b = i;
        for (int bit = 0; bit < 8; ++bit)
        {
            a = (a >> 1) ^ (0xedb88320u & (0u - (a & 1)));
            b = (b >> 1) ^ (0x82f63b78u & (0u - (b & 1)));
        }
        crc32Table[i] = a;
        crc32cTable[i] = b;
    }
}

uint32_t crc_more(const uint32_t *table, uint32_t crc, const unsigned char *data, size_t size)
{
    while (size--)
        crc = table[(crc ^ *data++) & 255] ^ (crc >> 8);
    return crc;
}

// The checksum of an SCTP packet, worked out with its checksum field (bytes 8
// to 11) taken as zero. It goes into that field lowest byte first.
uint32_t sctp_checksum(const unsigned char *packet, size_t size)
{
    static const unsigned char zero[4] = { 0, 0, 0, 0 };
    uint32_t crc = crc_more(crc32cTable, 0xffffffffu, packet, 8);
    crc = crc_more(crc32cTable, crc, zero, 4);
    crc = crc_more(crc32cTable, crc, packet + 12, size - 12);
    return ~crc;
}

// Fills a buffer from the operating system's random generator.
bool os_random(unsigned char *out, size_t size)
{
#if defined(_WIN32)
    return SystemFunction036(out, (unsigned long)size) != 0;
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    arc4random_buf(out, size);
    return true;
#else
    size_t have = 0;

# if defined(__linux__) && defined(SYS_getrandom)
    // The system call rather than the C library's getrandom(), which old C libraries lack.
    while (have < size)
    {
        long const got = syscall(SYS_getrandom, out + have, size - have, 0);
        if (got > 0)
            have += (size_t)got;
        else if (errno != EINTR)
            break;   // a kernel older than 3.17: fall back to the device
    }
# endif

    static int device = -1;
    if (have < size && device < 0)
        device = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    while (have < size && device >= 0)
    {
        long const got = (long)read(device, out + have, size - have);
        if (got > 0)
            have += (size_t)got;
        else if (got == 0 || errno != EINTR)
            break;
    }
    return have == size;
#endif
}

uint32_t random32(void)
{
    unsigned char bytes[4] = { 0, 0, 0, 0 };
    os_random(bytes, sizeof(bytes));
    return rd32(bytes);
}

bool same_address(const sockaddr_in6 &a, const sockaddr_in6 &b)
{
    return a.sin6_port == b.sin6_port && !memcmp(&a.sin6_addr, &b.sin6_addr, sizeof(a.sin6_addr));
}

// An IPv4 address held as an IPv6 one: ::ffff:a.b.c.d.
bool is_ipv4(const sockaddr_in6 &a)
{
    static const unsigned char prefix[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff };
    return !memcmp(a.sin6_addr.s6_addr, prefix, sizeof(prefix));
}

// Written out by hand: inet_ntop() is missing from Windows XP.
void address_text(const sockaddr_in6 &a, char *out, size_t size)
{
    const unsigned char *b = a.sin6_addr.s6_addr;
    unsigned const port = rd16((const unsigned char *)&a.sin6_port);

    if (is_ipv4(a))
        snprintf(out, size, "%u.%u.%u.%u:%u", b[12], b[13], b[14], b[15], port);
    else
        snprintf(out, size, "[%x:%x:%x:%x:%x:%x:%x:%x]:%u", rd16(b), rd16(b + 2), rd16(b + 4), rd16(b + 6), rd16(b + 8),
                 rd16(b + 10), rd16(b + 12), rd16(b + 14), port);
}

// ---- Peers --------------------------------------------------------------------

peer_t *find_peer(const sockaddr_in6 &address)
{
    for (peer_t *p : peers)
        if (!p->dead && same_address(p->address, address))
            return p;
    return nullptr;
}

bool is_forgotten(const sockaddr_in6 &address, const char *ufrag)
{
    for (const forgotten_t &f : forgotten)
        if (f.until > now && same_address(f.address, address) && !strcmp(f.ufrag, ufrag))
            return true;
    return false;
}

// Ends a peer. It stays in the list, marked, until the calls into this file
// that are under way have returned: one of them may still be using it.
void close_peer(peer_t *peer, const char *why, bool tellOwner)
{
    if (peer->dead)
        return;
    peer->dead = true;

    say(WEBNET_LOG_INFO, "WebRTC: %s %s (%u datagrams in, %u out, %u not sent)", peer->name, why, peer->received,
        peer->sent, peer->unsent);

    forgotten_t &f = forgotten[forgottenNext++ % (sizeof(forgotten) / sizeof(forgotten[0]))];
    f.address = peer->address;
    memcpy(f.ufrag, peer->ufrag, sizeof(f.ufrag));
    f.until = now + FORGOTTEN_MS;

    if (tellOwner && io.closed)
        io.closed(&peer->address);
}

void free_peer(peer_t *peer)
{
    if (peer->ssl)
    {
        mbedtls_ssl_free(peer->ssl);
        free(peer->ssl);
    }
    delete peer;
}

void free_dead_peers(void)
{
    size_t kept = 0;
    for (size_t i = 0; i < peers.size(); ++i)
    {
        if (peers[i]->dead)
            free_peer(peers[i]);
        else
            peers[kept++] = peers[i];
    }
    peers.resize(kept);
}

// Every public function holds one of these: it moves the clock on, and frees
// closed peers once the outermost call is done.
struct call_t
{
    explicit call_t(uint64_t nowMs)
    {
        if (nowMs > now)
            now = nowMs;
        ++depth;
    }

    ~call_t()
    {
        if (--depth == 0)
            free_dead_peers();
    }
};

peer_t *new_peer(const sockaddr_in6 &from, const char *ufrag)
{
    size_t live = 0;
    peer_t *oldest = nullptr;   // among those that have not opened their channel
    for (peer_t *p : peers)
    {
        if (p->dead)
            continue;
        ++live;
        if (!p->sctp.up && (!oldest || p->created < oldest->created))
            oldest = p;
    }

    if (live >= MAX_PEERS)
    {
        // Full. A peer that has been knocking for a while without getting in
        // gives way; one that is connected, or has only just come, does not.
        if (!oldest || now - oldest->created < YIELD_MS)
            return nullptr;
        close_peer(oldest, "gave way to a newer connection", true);
    }

    peer_t *peer = new peer_t();
    peer->address = from;
    address_text(from, peer->name, sizeof(peer->name));
    snprintf(peer->ufrag, sizeof(peer->ufrag), "%s", ufrag);
    peer->created = peer->heard = peer->heardSecure = now;
    peers.push_back(peer);
    return peer;
}

// ---- ICE: answering STUN requests (RFC 8489, RFC 8445) ------------------------

enum
{
    STUN_BINDING_REQUEST = 0x0001,
    STUN_BINDING_SUCCESS = 0x0101,
    STUN_USERNAME = 0x0006,
    STUN_MESSAGE_INTEGRITY = 0x0008,
    STUN_XOR_MAPPED_ADDRESS = 0x0020,
    STUN_FINGERPRINT = 0x8028,
};

// A STUN message: the top two bits are zero, bytes 4-7 hold a fixed number, and
// the length field counts whole attributes up to the end of the datagram.
bool looks_like_stun(const unsigned char *d, size_t size)
{
    return size >= 20 && size <= STUN_LARGEST && (d[0] & 0xc0) == 0 && rd32(d + 4) == 0x2112a442u && (d[3] & 3) == 0
           && (size_t)rd16(d + 2) + 20 == size;
}

bool stun_signature(const unsigned char *message, size_t size, unsigned char *out20)
{
    static const char password[] = WEBNET_RTC_ICE_PWD;
    return mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA1), (const unsigned char *)password, sizeof(password) - 1,
                           message, size, out20) == 0;
}

// Checks a Binding Request: its user name must be "<our name>:<the browser's>"
// and it must be signed with our password. Gives the browser's name.
bool stun_request_ok(const unsigned char *d, size_t size, char *theirName, size_t nameSize)
{
    static const char ours[] = WEBNET_RTC_ICE_UFRAG ":";
    size_t const oursSize = sizeof(ours) - 1;

    const unsigned char *user = nullptr;
    size_t userSize = 0, signatureAt = 0;

    for (size_t pos = 20; pos + 4 <= size;)
    {
        unsigned const type = rd16(d + pos);
        size_t const length = rd16(d + pos + 2);
        if (pos + 4 + length > size)
            return false;

        if (type == STUN_USERNAME)
        {
            user = d + pos + 4;
            userSize = length;
        }
        else if (type == STUN_MESSAGE_INTEGRITY)
        {
            if (length != 20)
                return false;
            signatureAt = pos;
            break;   // nothing after the signature is covered by it
        }
        pos += 4 + pad4(length);
    }

    if (!user || !signatureAt || userSize <= oursSize || memcmp(user, ours, oursSize))
        return false;

    // The signature covers everything before its own attribute, with the
    // message's length field set as if the message ended with that attribute.
    unsigned char copy[STUN_LARGEST];
    unsigned char signature[20];
    memcpy(copy, d, signatureAt);
    wr16(copy + 2, signatureAt + 24 - 20);
    if (!stun_signature(copy, signatureAt, signature) || mbedtls_ct_memcmp(signature, d + signatureAt + 4, 20) != 0)
        return false;

    size_t n = userSize - oursSize;
    if (n > nameSize - 1)
        n = nameSize - 1;
    memcpy(theirName, user + oursSize, n);
    theirName[n] = 0;
    return true;
}

// Answers a Binding Request: tells the browser the address we saw it at.
void stun_answer(const sockaddr_in6 &to, const unsigned char *request)
{
    unsigned char r[20 + 24 + 24 + 8];
    size_t n = 20;

    wr16(r, STUN_BINDING_SUCCESS);
    memcpy(r + 4, request + 4, 16);   // the fixed number and the request's transaction id

    // The address, scrambled with the fixed number and the transaction id so
    // that no address-rewriting router on the way recognises and changes it.
    const unsigned char *address = to.sin6_addr.s6_addr;
    const unsigned char *port = (const unsigned char *)&to.sin6_port;
    bool const v4 = is_ipv4(to);
    size_t const addressSize = v4 ? 4 : 16;

    wr16(r + n, STUN_XOR_MAPPED_ADDRESS);
    wr16(r + n + 2, 4 + addressSize);
    r[n + 4] = 0;
    r[n + 5] = v4 ? 1 : 2;
    r[n + 6] = port[0] ^ r[4];
    r[n + 7] = port[1] ^ r[5];
    for (size_t i = 0; i < addressSize; ++i)
        r[n + 8 + i] = address[(v4 ? 12 : 0) + i] ^ r[4 + i];
    n += 8 + addressSize;

    // Each of the last two attributes is worked out over the message before
    // it, with the length field already counting the attribute itself.
    wr16(r + 2, n - 20 + 24);
    wr16(r + n, STUN_MESSAGE_INTEGRITY);
    wr16(r + n + 2, 20);
    if (!stun_signature(r, n, r + n + 4))
        return;
    n += 24;

    wr16(r + 2, n - 20 + 8);
    wr16(r + n, STUN_FINGERPRINT);
    wr16(r + n + 2, 4);
    wr32(r + n + 4, ~crc_more(crc32Table, 0xffffffffu, r, n) ^ 0x5354554eu);
    n += 8;

    io.udp_send(&to, r, n);
}

// Handles a STUN message. Returns true when it was ours: a request addressed
// to us and signed, or anything at all from a peer we already have.
bool on_stun(peer_t *peer, const sockaddr_in6 &from, const unsigned char *d, size_t size)
{
    // We never ask anything, so only requests matter to us.
    char ufrag[sizeof(peer->ufrag)];
    if (rd16(d) != STUN_BINDING_REQUEST || !stun_request_ok(d, size, ufrag, sizeof(ufrag)))
        return peer != nullptr;

    if (peer && strcmp(peer->ufrag, ufrag))
    {
        // The same address under a new name: the browser has started a new
        // connection from a port it used before. The old one has to go first
        // (the new one starts with the browser's next request). A name alone
        // proves little, so an old connection that is plainly alive stays.
        if (now - peer->heardSecure >= REPLACE_MS)
            close_peer(peer, "was replaced by a new connection from the same address", true);
        return true;
    }

    if (!peer)
    {
        if (is_forgotten(from, ufrag))
            return true;
        peer = new_peer(from, ufrag);
        if (!peer)
        {
            say(WEBNET_LOG_WARNING, "WebRTC: too many connections; a new one was turned away");
            return true;
        }
    }

    peer->heard = now;
    stun_answer(peer->address, d);
    return true;
}

// ---- SCTP: building and sending packets ---------------------------------------

struct packet_t
{
    unsigned char bytes[SCTP_LARGEST];
    size_t size;
};

void packet_begin(packet_t &p, uint16_t fromPort, uint16_t toPort, uint32_t tag)
{
    wr16(p.bytes, fromPort);
    wr16(p.bytes + 2, toPort);
    wr32(p.bytes + 4, tag);
    wr32(p.bytes + 8, 0);
    p.size = 12;
}

void packet_begin(packet_t &p, const sctp_t &s) { packet_begin(p, s.ourPort, s.theirPort, s.theirTag); }

// Adds a chunk and returns where its `length` bytes of content go, or null when
// the packet has no room for it.
unsigned char *packet_chunk(packet_t &p, int type, int flags, size_t length)
{
    size_t const padded = pad4(4 + length);
    if (p.size + padded > sizeof(p.bytes))
        return nullptr;

    unsigned char *chunk = p.bytes + p.size;
    chunk[0] = (unsigned char)type;
    chunk[1] = (unsigned char)flags;
    wr16(chunk + 2, 4 + length);
    memset(chunk + 4 + length, 0, padded - 4 - length);
    p.size += padded;
    return chunk + 4;
}

void dtls_write(peer_t *peer, const unsigned char *data, size_t size);

void packet_send(peer_t *peer, packet_t &p)
{
    uint32_t const sum = sctp_checksum(p.bytes, p.size);
    p.bytes[8] = (unsigned char)sum;
    p.bytes[9] = (unsigned char)(sum >> 8);
    p.bytes[10] = (unsigned char)(sum >> 16);
    p.bytes[11] = (unsigned char)(sum >> 24);

    if (plainSctp)
        io.udp_send(&peer->address, p.bytes, p.size);
    else
        dtls_write(peer, p.bytes, p.size);
}

// A packet holding one chunk with no content, or a few bytes of it.
void send_simple(peer_t *peer, int type, const unsigned char *content = nullptr, size_t size = 0)
{
    packet_t p;
    packet_begin(p, peer->sctp);
    if (unsigned char *body = packet_chunk(p, type, 0, size))
    {
        if (size)
            memcpy(body, content, size);
        packet_send(peer, p);
    }
}

// ---- SCTP: receiving ----------------------------------------------------------

bool seen(const sctp_t &s, uint32_t tsn)
{
    uint32_t const i = tsn & (RECEIVE_WINDOW - 1);
    return (s.rcvSeen[i >> 6] >> (i & 63)) & 1;
}

void set_seen(sctp_t &s, uint32_t tsn, bool on)
{
    uint32_t const i = tsn & (RECEIVE_WINDOW - 1);
    if (on)
        s.rcvSeen[i >> 6] |= (uint64_t)1 << (i & 63);
    else
        s.rcvSeen[i >> 6] &= ~((uint64_t)1 << (i & 63));
}

// Moves the cumulative point over everything that has arrived in sequence.
void advance_cumulative(sctp_t &s)
{
    while (s.rcvCum != s.rcvHighest && seen(s, s.rcvCum + 1))
    {
        ++s.rcvCum;
        set_seen(s, s.rcvCum, false);
    }
}

// Adds a SACK to a packet: the cumulative point, and the runs of TSNs that have
// arrived beyond it. `keepFree` bytes of the packet are left for what follows.
bool packet_sack(sctp_t &s, packet_t &p, size_t keepFree)
{
    if (p.size + keepFree + 16 > sizeof(p.bytes))
        return false;
    size_t const room = (sizeof(p.bytes) - p.size - keepFree - 16) / 4;   // in gap blocks or duplicates

    // The runs are given as distances from the cumulative point. The TSN right
    // after that point is missing by definition, so the search starts at 2.
    uint16_t gaps[MAX_GAP_BLOCKS][2];
    size_t gapCount = 0;
    uint32_t const span = s.rcvHighest - s.rcvCum;
    for (uint32_t at = 2; at <= span && gapCount < MAX_GAP_BLOCKS && gapCount < room; ++at)
    {
        if (!seen(s, s.rcvCum + at))
            continue;
        uint32_t const start = at;
        while (at < span && seen(s, s.rcvCum + at + 1))
            ++at;
        gaps[gapCount][0] = (uint16_t)start;
        gaps[gapCount][1] = (uint16_t)at;
        ++gapCount;
    }

    size_t duplicateCount = s.duplicateCount;
    if (duplicateCount > room - gapCount)
        duplicateCount = room - gapCount;

    unsigned char *body = packet_chunk(p, CH_SACK, 0, 12 + 4 * gapCount + 4 * duplicateCount);
    if (!body)
        return false;
    wr32(body, s.rcvCum);
    wr32(body + 4, ADVERTISED_WINDOW);
    wr16(body + 8, gapCount);
    wr16(body + 10, duplicateCount);
    body += 12;
    for (size_t i = 0; i < gapCount; ++i, body += 4)
    {
        wr16(body, gaps[i][0]);
        wr16(body + 2, gaps[i][1]);
    }
    for (size_t i = 0; i < duplicateCount; ++i, body += 4)
        wr32(body, s.duplicates[i]);

    s.duplicateCount = 0;
    s.sackOwed = s.sackNow = false;
    s.sackPackets = 0;
    s.sackDue = 0;
    return true;
}

void send_sack(peer_t *peer)
{
    packet_t p;
    packet_begin(p, peer->sctp);
    if (packet_sack(peer->sctp, p, 0))
        packet_send(peer, p);
}

void send_data(peer_t *peer, uint32_t ppid, const unsigned char *data, size_t size);

// A whole data channel message has arrived.
void on_message(peer_t *peer, uint16_t stream, uint32_t ppid, const unsigned char *data, size_t size)
{
    sctp_t &s = peer->sctp;

    switch (ppid)
    {
        case PPID_STRING:
        case PPID_BINARY:
            s.stream = stream;
            if (size > WEBNET_MAX_DATAGRAM)
                break;   // not a game datagram
            ++peer->received;
            io.deliver(&peer->address, data, size);
            break;

        case PPID_DCEP:
            // The page is expected to make the channel on its own ("negotiated").
            // One that asks for it instead (a DATA_CHANNEL_OPEN message) only
            // needs to be told yes (DATA_CHANNEL_ACK).
            if (data[0] == 0x03)
            {
                static const unsigned char ack[1] = { 0x02 };
                s.stream = stream;
                send_data(peer, PPID_DCEP, ack, sizeof(ack));
            }
            break;

        default:
            break;   // empty messages (which arrive as one filler byte) and anything unknown
    }
}

fragment_t *find_fragment(sctp_t &s, uint32_t tsn)
{
    for (fragment_t &f : s.fragments)
        if (f.tsn == tsn)
            return &f;
    return nullptr;
}

void remove_fragment(sctp_t &s, fragment_t *f)
{
    if (f != &s.fragments.back())
        *f = std::move(s.fragments.back());
    s.fragments.pop_back();
}

// Drops the stored fragments whose message can no longer be completed: a
// neighbour they need lies behind the cumulative point and is not stored, so it
// was given up by the browser (or by us, for want of room).
void drop_hopeless_fragments(sctp_t &s)
{
    for (bool again = true; again;)
    {
        again = false;
        for (fragment_t &f : s.fragments)
        {
            bool const needsBefore = !(f.flags & DATA_BEGIN), needsAfter = !(f.flags & DATA_END);
            if ((needsBefore && !tsn_after(f.tsn - 1, s.rcvCum) && !find_fragment(s, f.tsn - 1))
                || (needsAfter && !tsn_after(f.tsn + 1, s.rcvCum) && !find_fragment(s, f.tsn + 1)))
            {
                remove_fragment(s, &f);
                again = true;
                break;
            }
        }
    }
}

// A chunk that is only part of a message has arrived. Keeps it, and hands the
// message on if this was the last part missing. The parts of a message have
// consecutive TSNs, the first and last marked as such.
void on_fragment(peer_t *peer, uint32_t tsn, uint16_t stream, int flags, uint32_t ppid, const unsigned char *data, size_t size)
{
    sctp_t &s = peer->sctp;

    if (s.fragments.size() >= MAX_FRAGMENTS)
    {
        // No room: the fragment furthest back goes. What is left of its message
        // is cleared away by drop_hopeless_fragments() once it falls behind.
        fragment_t *oldest = &s.fragments[0];
        for (fragment_t &f : s.fragments)
            if (tsn_after(oldest->tsn, f.tsn))
                oldest = &f;
        remove_fragment(s, oldest);
    }

    s.fragments.emplace_back();
    fragment_t &added = s.fragments.back();
    added.tsn = tsn;
    added.ppid = ppid;
    added.stream = stream;
    added.flags = (uint8_t)flags;
    added.data.assign(data, data + size);

    // Look back for the first part and ahead for the last. Each step needs a
    // stored fragment, so neither search is long.
    uint32_t first = tsn, last = tsn;
    for (;; --first)
    {
        fragment_t *f = find_fragment(s, first);
        if (!f || f->stream != stream || ((f->flags ^ flags) & DATA_UNORDERED))
            return;
        if (f->flags & DATA_BEGIN)
            break;
    }
    for (;; ++last)
    {
        fragment_t *f = find_fragment(s, last);
        if (!f || f->stream != stream || ((f->flags ^ flags) & DATA_UNORDERED))
            return;
        if (f->flags & DATA_END)
            break;
    }

    static unsigned char whole[LARGEST_MESSAGE];
    size_t total = 0;
    bool fits = true;
    uint32_t const firstPpid = find_fragment(s, first)->ppid;
    for (uint32_t t = first;; ++t)
    {
        fragment_t *f = find_fragment(s, t);
        if (total + f->data.size() > sizeof(whole))
            fits = false;
        else if (fits)
        {
            memcpy(whole + total, f->data.data(), f->data.size());
            total += f->data.size();
        }
        remove_fragment(s, f);
        if (t == last)
            break;
    }

    if (fits)
        on_message(peer, stream, firstPpid, whole, total);
}

// A DATA chunk. Messages are handed on as soon as they are complete, whatever
// their order: the channel is unordered, and even a page that sends "ordered"
// messages gets no ordering from us, as the game needs none.
void on_data(peer_t *peer, int flags, const unsigned char *body, size_t length)
{
    sctp_t &s = peer->sctp;
    if (length < 12 + 1)
        return;   // a chunk must carry at least one byte

    uint32_t const tsn = rd32(body);
    uint16_t const stream = rd16(body + 4);
    uint32_t const ppid = rd32(body + 8);
    uint32_t const ahead = tsn - s.rcvCum;   // 1 for the next in sequence; huge for one from the past
    bool const hadGap = s.rcvHighest != s.rcvCum;

    s.sackOwed = true;

    if (ahead == 0 || ahead >= 0x80000000u || (ahead < RECEIVE_WINDOW && seen(s, tsn)))
    {
        // We have it already: the browser has not seen our acknowledgement.
        if (s.duplicateCount < MAX_DUPLICATES)
            s.duplicates[s.duplicateCount++] = tsn;
        s.sackNow = true;
        return;
    }
    if (ahead >= RECEIVE_WINDOW)
    {
        // Too far ahead to keep track of. It goes unacknowledged, so to the
        // browser it is lost, like anything else that did not get through.
        s.sackNow = true;
        return;
    }

    set_seen(s, tsn, true);
    if (tsn_after(tsn, s.rcvHighest))
        s.rcvHighest = tsn;
    advance_cumulative(s);

    // The browser is told at once about anything missing, and when a hole closes.
    if (hadGap || s.rcvHighest != s.rcvCum)
        s.sackNow = true;

    if ((flags & (DATA_BEGIN | DATA_END)) == (DATA_BEGIN | DATA_END))
        on_message(peer, stream, ppid, body + 12, length - 12);
    else
        on_fragment(peer, tsn, stream, flags, ppid, body + 12, length - 12);
}

// FORWARD-TSN: the browser has given up on everything up to a TSN (it does not
// retransmit on this channel) and we are to stop waiting for it.
void on_forward(peer_t *peer, const unsigned char *body, size_t length)
{
    sctp_t &s = peer->sctp;
    if (length < 4)
        return;

    uint32_t const to = rd32(body);
    s.sackOwed = s.sackNow = true;
    if (!tsn_after(to, s.rcvCum))
        return;

    if (to - s.rcvCum >= RECEIVE_WINDOW)
        memset(s.rcvSeen, 0, sizeof(s.rcvSeen));
    else
        for (uint32_t t = s.rcvCum + 1; t != to + 1; ++t)
            set_seen(s, t, false);

    s.rcvCum = to;
    if (tsn_after(to, s.rcvHighest))
        s.rcvHighest = to;
    advance_cumulative(s);
}

// ---- SCTP: sending ------------------------------------------------------------

// Chunks up to this TSN no longer count against the browser's window.
void free_sent(sctp_t &s, uint32_t upTo)
{
    while (tsn_after(upTo, s.sndFreed))
    {
        ++s.sndFreed;
        s.inFlight -= s.sndSize[s.sndFreed & (SEND_RING - 1)];
    }
}

// Tells the browser to stop waiting for anything up to s.sndForward.
void send_forward(peer_t *peer)
{
    sctp_t &s = peer->sctp;
    unsigned char to[4];
    wr32(to, s.sndForward);
    free_sent(s, s.sndForward);
    s.forwardSentAt = now;
    send_simple(peer, CH_FORWARD_TSN, to, sizeof(to));
}

// Sends one message as one DATA chunk in a packet of its own, with a SACK in
// front if one is owed. It is sent once and never again.
void send_data(peer_t *peer, uint32_t ppid, const unsigned char *data, size_t size)
{
    sctp_t &s = peer->sctp;

    // The browser's window is respected, loosely: nothing more goes out while
    // what is in flight would overfill it. (With nothing in flight one message
    // always goes, or a closed window could never be seen to reopen.) The ring
    // of sizes also has to hold everything in flight.
    uint32_t const outstanding = s.sndNext - 1 - s.sndFreed;
    if (outstanding >= SEND_RING - 1 || (s.inFlight != 0 && s.inFlight + size > s.theirWindow))
    {
        ++peer->unsent;
        return;
    }

    packet_t p;
    packet_begin(p, s);
    if (s.sackOwed)
        packet_sack(s, p, pad4(16 + size));

    unsigned char *body = packet_chunk(p, CH_DATA, DATA_UNORDERED | DATA_BEGIN | DATA_END, 12 + size);
    if (!body)
        return;
    wr32(body, s.sndNext);
    wr16(body + 4, s.stream);
    wr16(body + 6, 0);   // the stream sequence number means nothing in an unordered message
    wr32(body + 8, ppid);
    memcpy(body + 12, data, size);

    s.sndSize[s.sndNext & (SEND_RING - 1)] = (uint16_t)size;
    s.inFlight += (uint32_t)size;
    ++s.sndNext;
    s.sndLastData = now;
    packet_send(peer, p);
}

// SACK: what the browser has received. Chunks it reports missing below ones it
// has are taken as lost, and since we never send anything twice, it is told
// right away to stop waiting for them. (A chunk that was merely overtaken and
// arrives before that order does is still delivered.)
void on_sack(peer_t *peer, const unsigned char *body, size_t length)
{
    sctp_t &s = peer->sctp;
    if (length < 12)
        return;

    uint32_t const cum = rd32(body);
    uint32_t const lastSent = s.sndNext - 1;
    size_t const gapCount = rd16(body + 8);
    if (length < 12 + 4 * gapCount || tsn_after(cum, lastSent) || tsn_after(s.sndAcked, cum))
        return;   // malformed, or older than one we have had

    s.sndAcked = cum;
    s.theirWindow = rd32(body + 4);
    free_sent(s, cum);

    uint32_t highest = cum;
    for (size_t i = 0; i < gapCount; ++i)
    {
        uint32_t const end = cum + rd16(body + 12 + 4 * i + 2);
        if (tsn_after(end, lastSent))
            break;
        if (tsn_after(end, highest))
            highest = end;
    }

    if (highest == cum)
        return;
    if (!s.forwardOk)
        free_sent(s, highest);   // it cannot be told; at least we stop counting them
    else if (tsn_after(highest, s.sndForward))
    {
        s.sndForward = highest;
        send_forward(peer);
    }
}

// ---- SCTP: setting up and tearing down ----------------------------------------

// The cookie in our INIT-ACK holds everything needed to set the association up
// when the browser sends it back, so that an INIT costs us no memory.
enum
{
    COOKIE_SIGNED = 36,
    COOKIE_SIZE = COOKIE_SIGNED + 16,
};

// False when the signature could not be worked out (out of memory): the cookie
// must then not be sent or accepted, as an unsigned one could be made by anyone.
bool cookie_signature(const peer_t *peer, const unsigned char *cookie, unsigned char *out16)
{
    unsigned char input[COOKIE_SIGNED + 18];
    unsigned char mac[32];

    // The peer's address is signed along with it, so a cookie is of no use to anyone else.
    memcpy(input, cookie, COOKIE_SIGNED);
    memcpy(input + COOKIE_SIGNED, peer->address.sin6_addr.s6_addr, 16);
    memcpy(input + COOKIE_SIGNED + 16, &peer->address.sin6_port, 2);

    if (mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), cookieKey, sizeof(cookieKey), input, sizeof(input), mac) != 0)
        return false;
    memcpy(out16, mac, 16);
    return true;
}

// INIT: the browser asks for an association. We answer with our own numbers
// and the cookie, and remember nothing.
void on_init(peer_t *peer, uint16_t theirPort, uint16_t ourPort, const unsigned char *body, size_t length)
{
    if (length < 16)
        return;

    uint32_t const theirTag = rd32(body);
    uint32_t const theirWindow = rd32(body + 4);
    unsigned const theirOut = rd16(body + 8), theirIn = rd16(body + 10);
    uint32_t const theirTsn = rd32(body + 12);
    if (theirTag == 0 || theirOut == 0 || theirIn == 0)
        return;

    // Does it understand FORWARD-TSN? Either of two optional parameters says so.
    bool forwardOk = false;
    for (size_t pos = 16; pos + 4 <= length;)
    {
        unsigned const type = rd16(body + pos);
        size_t const size = rd16(body + pos + 2);
        if (size < 4 || pos + size > length)
            break;
        if (type == 0xc000)
            forwardOk = true;
        else if (type == 0x8008)
            for (size_t i = 4; i < size; ++i)
                if (body[pos + i] == CH_FORWARD_TSN)
                    forwardOk = true;
        pos += pad4(size);
    }

    uint32_t ourTag = random32();
    if (ourTag == 0)
        ourTag = 1;

    unsigned char cookie[COOKIE_SIZE];
    wr32(cookie, theirTag);
    wr32(cookie + 4, theirTsn);
    wr32(cookie + 8, theirWindow);
    wr32(cookie + 12, ourTag);
    wr32(cookie + 16, random32());   // our first TSN
    wr16(cookie + 20, ourPort);
    wr16(cookie + 22, theirPort);
    wr32(cookie + 24, forwardOk ? 1 : 0);
    wr32(cookie + 28, (uint32_t)(now >> 32));
    wr32(cookie + 32, (uint32_t)now);
    if (!cookie_signature(peer, cookie, cookie + COOKIE_SIGNED))
        return;

    packet_t p;
    packet_begin(p, ourPort, theirPort, theirTag);
    unsigned char *out = packet_chunk(p, CH_INIT_ACK, 0, 16 + 4 + COOKIE_SIZE + 8 + 4);
    if (!out)
        return;
    wr32(out, ourTag);
    wr32(out + 4, ADVERTISED_WINDOW);
    wr16(out + 8, theirIn < 1024 ? theirIn : 1024);     // streams: only one is used, but a page may pick its number
    wr16(out + 10, theirOut < 1024 ? theirOut : 1024);
    memcpy(out + 12, cookie + 16, 4);
    out += 16;

    wr16(out, 7);   // the state cookie
    wr16(out + 2, 4 + COOKIE_SIZE);
    memcpy(out + 4, cookie, COOKIE_SIZE);
    out += 4 + COOKIE_SIZE;

    wr16(out, 0x8008);   // "supported extensions": FORWARD-TSN
    wr16(out + 2, 5);
    out[4] = CH_FORWARD_TSN;
    out[5] = out[6] = out[7] = 0;
    out += 8;

    wr16(out, 0xc000);   // "FORWARD-TSN supported": the same, in the older form
    wr16(out + 2, 4);

    packet_send(peer, p);
}

// COOKIE-ECHO: the browser returns our cookie; the association is now up.
// Returns false when the cookie is not a good one.
bool on_cookie_echo(peer_t *peer, uint32_t tag, const unsigned char *cookie, size_t length)
{
    unsigned char signature[16];
    if (length != COOKIE_SIZE)
        return false;
    if (!cookie_signature(peer, cookie, signature)
        || mbedtls_ct_memcmp(signature, cookie + COOKIE_SIGNED, sizeof(signature)) != 0)
        return false;

    uint64_t const made = ((uint64_t)rd32(cookie + 28) << 32) | rd32(cookie + 32);
    uint32_t const theirTag = rd32(cookie), ourTag = rd32(cookie + 12);
    if (now - made > COOKIE_MS || tag != ourTag)
        return false;

    sctp_t &s = peer->sctp;
    if (!s.up || s.ourTag != ourTag || s.theirTag != theirTag)
    {
        // A new association. (If one was up, the browser has started over.)
        bool const wasUp = s.up;
        s = sctp_t();
        s.up = true;
        s.forwardOk = rd32(cookie + 24) & 1;
        s.ourPort = rd16(cookie + 20);
        s.theirPort = rd16(cookie + 22);
        s.ourTag = ourTag;
        s.theirTag = theirTag;
        s.rcvCum = s.rcvHighest = rd32(cookie + 4) - 1;
        s.theirWindow = rd32(cookie + 8);
        s.sndNext = rd32(cookie + 16);
        s.sndAcked = s.sndForward = s.sndFreed = s.sndNext - 1;
        s.stream = WEBNET_RTC_CHANNEL_ID;
        if (!wasUp)
            say(WEBNET_LOG_INFO, "WebRTC: %s connected", peer->name);
    }
    // Otherwise it is a repeat: our COOKIE-ACK was lost. Either way, answer.

    send_simple(peer, CH_COOKIE_ACK);
    return true;
}

// Tells the browser about a chunk type we do not know, when the type's own top
// bits ask for that (RFC 9260, 3.2).
void report_unknown_chunk(peer_t *peer, const unsigned char *chunk, size_t length)
{
    if (length > 256)
        return;

    packet_t p;
    packet_begin(p, peer->sctp);
    if (unsigned char *body = packet_chunk(p, CH_ERROR, 0, 4 + length))
    {
        wr16(body, 6);   // cause: unrecognised chunk type
        wr16(body + 2, 4 + length);
        memcpy(body + 4, chunk, length);
        packet_send(peer, p);
    }
}

// One SCTP packet, out of a DTLS record.
void sctp_input(peer_t *peer, const unsigned char *packet, size_t size)
{
    if (size < 12 + 4 || size > 65535)
        return;

    uint32_t const sum = sctp_checksum(packet, size);
    if (packet[8] != (sum & 255) || packet[9] != ((sum >> 8) & 255) || packet[10] != ((sum >> 16) & 255)
        || packet[11] != (sum >> 24))
        return;

    sctp_t &s = peer->sctp;
    uint16_t const theirPort = rd16(packet), ourPort = rd16(packet + 2);
    uint32_t const tag = rd32(packet + 4);
    bool gotData = false;

    for (size_t pos = 12; pos + 4 <= size && !peer->dead;)
    {
        const unsigned char *chunk = packet + pos;
        int const type = chunk[0], flags = chunk[1];
        size_t const chunkSize = rd16(chunk + 2);
        if (chunkSize < 4 || pos + chunkSize > size)
            break;
        const unsigned char *body = chunk + 4;
        size_t const length = chunkSize - 4;
        bool const first = pos == 12;
        pos += pad4(chunkSize);

        // The packets that set an association up or end it have tag rules of their own.
        if (type == CH_INIT)
        {
            if (tag == 0 && first && pos >= size)   // it must travel alone
                on_init(peer, theirPort, ourPort, body, length);
            break;
        }
        if (type == CH_COOKIE_ECHO)
        {
            if (!first || !on_cookie_echo(peer, tag, body, length))
                break;
            continue;   // DATA may follow in the same packet
        }

        // Everything else must carry our tag. ABORT and SHUTDOWN-COMPLETE may
        // carry the sender's own instead, flagged, when it no longer knows ours.
        bool const reflected = (type == CH_ABORT || type == CH_SHUTDOWN_COMPLETE) && (flags & 1);
        if (!s.up || tag != (reflected ? s.theirTag : s.ourTag))
            break;

        switch (type)
        {
            case CH_DATA:
                gotData = true;
                on_data(peer, flags, body, length);
                break;

            case CH_FORWARD_TSN:
                gotData = true;
                on_forward(peer, body, length);
                break;

            case CH_SACK:
                on_sack(peer, body, length);
                break;

            case CH_HEARTBEAT:
                if (length <= 1024)
                    send_simple(peer, CH_HEARTBEAT_ACK, body, length);
                break;

            case CH_ABORT:
                close_peer(peer, "left", true);
                break;

            case CH_SHUTDOWN:
                send_simple(peer, CH_SHUTDOWN_ACK);
                close_peer(peer, "left", true);
                break;

            case CH_SHUTDOWN_COMPLETE:
                close_peer(peer, "left", true);
                break;

            case CH_INIT_ACK:
            case CH_HEARTBEAT_ACK:
            case CH_SHUTDOWN_ACK:
            case CH_ERROR:
            case CH_COOKIE_ACK:
                break;   // answers to things we never send, or nothing to act on

            default:
                // The top two bits of an unknown type say what to do with it.
                if (type & 0x40)
                    report_unknown_chunk(peer, chunk, chunkSize);
                if (!(type & 0x80))
                    pos = size;   // stop reading the packet
                break;
        }
    }

    if (peer->dead || !s.up || !gotData)
        return;

    if (!s.fragments.empty())
        drop_hopeless_fragments(s);

    // Acknowledge at once when something is amiss and on every second packet;
    // otherwise shortly, from tick(), unless a datagram going the other way
    // takes the acknowledgement along first.
    if (s.sackOwed)
    {
        if (s.sackNow || ++s.sackPackets >= 2)
            send_sack(peer);
        else if (!s.sackDue)
            s.sackDue = now + SACK_DELAY_MS;
    }
}

void sctp_tick(peer_t *peer)
{
    sctp_t &s = peer->sctp;

    if (s.sackOwed && s.sackDue && now >= s.sackDue)
        send_sack(peer);

    // The last chunks sent are not followed by anything that would show the
    // browser, and so us, that they were lost. When they stay unacknowledged
    // for a while, the browser is told to stop waiting for them as well. That
    // order can be lost too, so it is repeated until the browser has caught up.
    uint32_t const lastSent = s.sndNext - 1;
    if (tsn_after(lastSent, s.sndFreed) && now - s.sndLastData >= FORWARD_MS)
    {
        if (!s.forwardOk)
            free_sent(s, lastSent);
        else
        {
            s.sndForward = lastSent;
            send_forward(peer);
        }
    }
    else if (s.forwardOk && tsn_after(s.sndForward, s.sndAcked) && now - s.forwardSentAt >= FORWARD_MS)
        send_forward(peer);
}

// ---- DTLS (Mbed TLS) ----------------------------------------------------------

int tls_random(void *, unsigned char *out, size_t size) { return os_random(out, size) ? 0 : -1; }

int tls_send(void *context, const unsigned char *data, size_t size)
{
    peer_t *peer = (peer_t *)context;
    io.udp_send(&peer->address, data, size);
    return (int)size;
}

// Mbed TLS asks for the next datagram: the one input() was given, once.
int tls_receive(void *context, unsigned char *out, size_t capacity)
{
    peer_t *peer = (peer_t *)context;
    if (!peer->inData || peer->inSize > capacity)
    {
        peer->inData = nullptr;
        return MBEDTLS_ERR_SSL_WANT_READ;
    }

    size_t const size = peer->inSize;
    memcpy(out, peer->inData, size);
    peer->inData = nullptr;
    return (int)size;
}

// Mbed TLS keeps its handshake retransmission timer with us, as two delays from now.
void tls_set_timer(void *context, uint32_t middleMs, uint32_t endMs)
{
    peer_t *peer = (peer_t *)context;
    peer->timerStart = now;
    peer->timerMiddle = middleMs;
    peer->timerEnd = endMs;
}

// -1: no timer; 0: neither delay has passed; 1: the first has; 2: both have.
int tls_get_timer(void *context)
{
    peer_t *peer = (peer_t *)context;
    if (peer->timerEnd == 0)
        return -1;

    uint64_t const passed = now - peer->timerStart;
    return passed >= peer->timerEnd ? 2 : passed >= peer->timerMiddle ? 1 : 0;
}

// True when a datagram is made of whole DTLS records and nothing else. A record
// is a 13-byte header, whose last two bytes give the length of what follows.
//
// Mbed TLS drops a bad record quietly, but not this: a few bytes left over
// after a record make it give up on the whole session (an "internal error" from
// mbedtls_ssl_fetch_input() in 3.6). Such a datagram needs no keys to make, so
// anyone able to forge a player's address could end that player's connection
// with it. No honest sender produces one; they are dropped before Mbed TLS sees
// them. tests/webnet/rtc/dtls_check.py sends some.
bool whole_dtls_records(const unsigned char *d, size_t size)
{
    size_t pos = 0;
    while (pos < size)
    {
        if (size - pos < 13)
            return false;
        pos += 13 + rd16(d + pos + 11);
    }
    return pos == size;
}

bool dtls_begin(peer_t *peer)
{
    peer->ssl = (mbedtls_ssl_context *)calloc(1, sizeof(*peer->ssl));
    if (!peer->ssl)
        return false;

    mbedtls_ssl_init(peer->ssl);
    if (mbedtls_ssl_setup(peer->ssl, &tlsConfig) != 0)
        return false;
    mbedtls_ssl_set_bio(peer->ssl, peer, tls_send, tls_receive, nullptr);
    mbedtls_ssl_set_timer_cb(peer->ssl, peer, tls_set_timer, tls_get_timer);
    mbedtls_ssl_set_mtu(peer->ssl, DTLS_MTU);
    return true;
}

void dtls_write(peer_t *peer, const unsigned char *data, size_t size)
{
    if (!peer->ssl || !peer->secure)
        return;

    int const result = mbedtls_ssl_write(peer->ssl, data, size);
    if (result < 0 && !peer->writeFailed)
    {
        peer->writeFailed = true;   // say it once per peer, not for every datagram
        say(WEBNET_LOG_WARNING, "WebRTC: %s: a packet could not be encrypted (-0x%04x)", peer->name, (unsigned)-result);
    }
}

// Lets Mbed TLS work on what has arrived (or on its timer) until it wants more
// input. A UDP datagram may hold several DTLS records, hence the loop.
void dtls_run(peer_t *peer)
{
    static unsigned char plain[MBEDTLS_SSL_IN_CONTENT_LEN];

    for (int turn = 0; turn < 64 && !peer->dead; ++turn)
    {
        if (!peer->secure)
        {
            int const result = mbedtls_ssl_handshake(peer->ssl);
            if (result == MBEDTLS_ERR_SSL_WANT_READ || result == MBEDTLS_ERR_SSL_WANT_WRITE)
                return;
            if (result != 0)
            {
                say(WEBNET_LOG_INFO, "WebRTC: %s: the DTLS handshake failed (-0x%04x)", peer->name, (unsigned)-result);
                close_peer(peer, "could not connect", true);
                return;
            }

            peer->secure = true;
            peer->heard = peer->heardSecure = now;
            if (mbedtls_ssl_get_max_out_record_payload(peer->ssl) < SCTP_LARGEST)
                say(WEBNET_LOG_WARNING, "WebRTC: %s: the encryption chosen leaves too little room in a packet", peer->name);
            continue;
        }

        int const result = mbedtls_ssl_read(peer->ssl, plain, sizeof(plain));
        if (result > 0)
        {
            peer->heard = peer->heardSecure = now;
            sctp_input(peer, plain, (size_t)result);
        }
        else if (result == MBEDTLS_ERR_SSL_WANT_READ || result == MBEDTLS_ERR_SSL_WANT_WRITE)
            return;
        else if (result == 0 || result == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
        {
            close_peer(peer, "left", true);
            return;
        }
        else
        {
            // Mbed TLS drops bad records without a word, as DTLS wants. What
            // comes back as an error has ended the session.
            say(WEBNET_LOG_INFO, "WebRTC: %s: DTLS error -0x%04x", peer->name, (unsigned)-result);
            close_peer(peer, "lost its connection", true);
            return;
        }
    }
}

void dtls_input(peer_t *peer, const unsigned char *data, size_t size)
{
    if (!peer->ssl && !dtls_begin(peer))
    {
        close_peer(peer, "could not connect (out of memory)", true);
        return;
    }

    peer->inData = data;
    peer->inSize = size;
    dtls_run(peer);
    peer->inData = nullptr;
}

// Says goodbye in both protocols, so that the page sees its channel close at
// once instead of waiting for it to time out.
void say_goodbye(peer_t *peer)
{
    if (peer->sctp.up)
        send_simple(peer, CH_ABORT);
    if (peer->ssl && peer->secure)
        mbedtls_ssl_close_notify(peer->ssl);
}

bool tls_setup(void)
{
    webnet_blob const certificate = webnet_cert_rtc(), key = webnet_key_sec1();

    mbedtls_ssl_config_init(&tlsConfig);
    mbedtls_x509_crt_init(&tlsCertificate);
    mbedtls_pk_init(&tlsKey);

    if (mbedtls_x509_crt_parse_der(&tlsCertificate, certificate.data, certificate.size) != 0
        || mbedtls_pk_parse_key(&tlsKey, key.data, key.size, nullptr, 0, tls_random, nullptr) != 0
        || mbedtls_ssl_config_defaults(&tlsConfig, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_DATAGRAM,
                                       MBEDTLS_SSL_PRESET_DEFAULT) != 0)
        return false;

    mbedtls_ssl_conf_rng(&tlsConfig, tls_random, nullptr);
    mbedtls_ssl_conf_ciphersuites(&tlsConfig, tlsSuites);
    mbedtls_ssl_conf_min_tls_version(&tlsConfig, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_max_tls_version(&tlsConfig, MBEDTLS_SSL_VERSION_TLS1_2);

    // The page cannot tell us in advance which certificate its browser will
    // show (there is no signalling), so none is asked for. Anyone may join a
    // game host anyway.
    mbedtls_ssl_conf_authmode(&tlsConfig, MBEDTLS_SSL_VERIFY_NONE);

    // Handshake messages are sent again after half a second without an answer,
    // then after twice as long each time, and the handshake fails after 8 s.
    mbedtls_ssl_conf_handshake_timeout(&tlsConfig, 500, 8000);

    return mbedtls_ssl_conf_own_cert(&tlsConfig, &tlsCertificate, &tlsKey) == 0;
}

void tls_teardown(void)
{
    mbedtls_ssl_config_free(&tlsConfig);
    mbedtls_x509_crt_free(&tlsCertificate);
    mbedtls_pk_free(&tlsKey);
}

} // namespace

// ---- The transport's interface (webnet.h) -------------------------------------

namespace webnet_rtc
{

void init(const webnet_host_io &hostIo)
{
    if (ready)
        shutdown();

    io = hostIo;
    now = 0;
    forgottenNext = 0;
    memset(forgotten, 0, sizeof(forgotten));
    make_crc_tables();

    if (!io.udp_send || !io.deliver || !os_random(cookieKey, sizeof(cookieKey)) || !tls_setup())
    {
        say(WEBNET_LOG_ERROR, "WebRTC: could not start; players cannot join from web browsers this way");
        tls_teardown();
        return;
    }
    ready = true;
}

void shutdown(void)
{
    if (!ready)
        return;

    for (peer_t *peer : peers)
    {
        if (!peer->dead)
            say_goodbye(peer);
        free_peer(peer);
    }
    peers.clear();
    tls_teardown();
    ready = false;
}

bool input(const struct sockaddr_in6 *from, const void *data, size_t size, uint64_t nowMs)
{
    if (!ready || size == 0)
        return false;

    call_t const call(nowMs);
    auto const bytes = (const unsigned char *)data;
    peer_t *peer = find_peer(*from);

    if (looks_like_stun(bytes, size))
        return on_stun(peer, *from, bytes, size);
    if (!peer)
        return false;

    if (plainSctp)
    {
        peer->heard = peer->heardSecure = now;
        sctp_input(peer, bytes, size);
        return true;
    }

    // A DTLS record starts with a byte from 20 to 63 (RFC 7983). Anything else
    // from a peer's address is not ours.
    if (bytes[0] < 20 || bytes[0] > 63)
        return false;
    if (whole_dtls_records(bytes, size))
        dtls_input(peer, bytes, size);
    return true;
}

bool has_peer(const struct sockaddr_in6 *peer)
{
    return ready && find_peer(*peer) != nullptr;
}

bool send(const struct sockaddr_in6 *to, const void *data, size_t size, uint64_t nowMs)
{
    if (!ready || size > WEBNET_MAX_DATAGRAM)
        return false;

    call_t const call(nowMs);
    peer_t *peer = find_peer(*to);
    if (!peer || !peer->sctp.up)
        return false;

    uint32_t const unsentBefore = peer->unsent;
    if (size == 0)
    {
        // SCTP cannot carry nothing: an empty message is one filler byte under a type of its own.
        static const unsigned char filler[1] = { 0 };
        send_data(peer, PPID_BINARY_EMPTY, filler, sizeof(filler));
    }
    else
        send_data(peer, PPID_BINARY, (const unsigned char *)data, size);

    // The connection is open, so this is true even when the datagram was held
    // back for the browser's window: to the game it was lost on the way.
    if (peer->unsent == unsentBefore)
        ++peer->sent;
    return true;
}

void tick(uint64_t nowMs)
{
    if (!ready)
        return;

    call_t const call(nowMs);
    for (size_t i = 0; i < peers.size(); ++i)   // by index: closing a peer may make the owner call back in
    {
        peer_t *peer = peers[i];
        if (peer->dead)
            continue;

        if (now - peer->heard >= SILENT_MS)
        {
            close_peer(peer, "timed out", true);
            continue;
        }
        if (!peer->sctp.up && now - peer->created >= SETUP_MS)
        {
            close_peer(peer, "did not finish connecting", true);
            continue;
        }

        // The handshake's timer has run out: Mbed TLS sends its last messages
        // again, or gives up.
        if (peer->ssl && !peer->secure && tls_get_timer(peer) == 2)
            dtls_run(peer);

        if (!peer->dead && peer->sctp.up)
            sctp_tick(peer);
    }
}

void drop(const struct sockaddr_in6 *address)
{
    if (!ready)
        return;

    call_t const call(now);
    if (peer_t *peer = find_peer(*address))
    {
        say_goodbye(peer);
        close_peer(peer, "was dropped", false);
    }
}

#ifdef WEBNET_RTC_TEST_HOOKS
void test_plain_sctp(bool on)
{
    plainSctp = on;
}
#endif

} // namespace webnet_rtc
