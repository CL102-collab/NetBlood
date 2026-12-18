// Players who join from a web browser.
//
// A web page cannot send plain UDP, which is what a match uses. It can open a
// WebRTC data channel or a WebTransport session, and both can carry the same
// small unordered, unreliable datagrams. A host therefore also speaks those two
// on its one UDP port: this file is the border between the game's network
// layer (mmulti.cpp) and the two transports.
//
//   webnet.cpp        tells the kinds of traffic apart and routes them
//   webnet_rtc.cpp    WebRTC: ICE (STUN), DTLS, SCTP, one data channel
//   webnet_wt.cpp     WebTransport: QUIC, HTTP/3, datagrams
//   webnet_certs.cpp  the built-in certificates both show to the browser
//
// To the game a browser player is an ordinary player at an ordinary address:
// the UDP address the browser's packets come from. The transports only wrap and
// unwrap the game's datagrams. They never block and start no threads; they act
// when a datagram arrives and when the clock is ticked.

#pragma once

#include <stddef.h>
#include <stdint.h>

struct sockaddr_in6;

// The largest game datagram sent to or expected from a browser player. Both
// transports add their own headers and must still fit in one UDP packet of
// about 1200 bytes.
#define WEBNET_MAX_DATAGRAM 1100

// ---- Certificates (webnet_certs.cpp; see platform/gen-webnet-certs.py) ------

struct webnet_blob
{
    const unsigned char *data;
    size_t size;
};

webnet_blob webnet_key_raw(void);     // the P-256 private key: its 32-byte number
webnet_blob webnet_key_public(void);  // its public point: 04 || X || Y, 65 bytes
webnet_blob webnet_key_sec1(void);    // the same key as a SEC1 "EC PRIVATE KEY" (DER)
webnet_blob webnet_cert_rtc(void);    // the WebRTC certificate (DER)

// The WebTransport certificate (DER) for the given time in seconds since 1970.
// Empty when the built-in list does not cover that time.
webnet_blob webnet_cert_wt(int64_t unixTime);

// ---- What a transport gets from its owner ------------------------------------

enum
{
    WEBNET_LOG_INFO = 0,
    WEBNET_LOG_WARNING = 1,
    WEBNET_LOG_ERROR = 2,
};

struct webnet_host_io
{
    // Sends one UDP datagram from the host's socket.
    void (*udp_send)(const struct sockaddr_in6 *to, const void *data, size_t size);

    // Hands over one game datagram that a browser player sent.
    void (*deliver)(const struct sockaddr_in6 *from, const void *data, size_t size);

    // Reports that the connection of the player at this address has ended.
    void (*closed)(const struct sockaddr_in6 *peer);

    // Writes one line (no newline) to the log.
    void (*log)(int level, const char *text);
};

// ---- The two transports -------------------------------------------------------
// Both have the same shape. Addresses are IPv6 socket addresses; an IPv4 peer
// is given as an IPv4-mapped address (::ffff:a.b.c.d), as mmulti.cpp holds
// them. A peer is known by address and port. `nowMs` is a clock in
// milliseconds that only goes forward.

#define WEBNET_TRANSPORT(ns)                                                                                \
    namespace ns                                                                                            \
    {                                                                                                       \
        void init(const webnet_host_io &io);                                                                \
        void shutdown(void);                                                                                \
                                                                                                            \
        /* A UDP datagram arrived. Returns true when it belonged to this transport (it has then been        \
           handled, whatever came of it), false when it is something else. A datagram from an address       \
           with no connection yet starts one if it is a valid opening packet. */                            \
        bool input(const struct sockaddr_in6 *from, const void *data, size_t size, uint64_t nowMs);         \
                                                                                                            \
        /* True when there is a connection (being set up, or open) with this address. */                    \
        bool has_peer(const struct sockaddr_in6 *peer);                                                     \
                                                                                                            \
        /* Sends one game datagram (at most WEBNET_MAX_DATAGRAM bytes) to a browser player. False when      \
           there is no open connection with that address; the datagram is then dropped. */                  \
        bool send(const struct sockaddr_in6 *to, const void *data, size_t size, uint64_t nowMs);            \
                                                                                                            \
        /* Runs timers: retransmissions, acknowledgements, keep-alives, time-outs. Called often. */         \
        void tick(uint64_t nowMs);                                                                          \
                                                                                                            \
        /* Ends the connection with this address, if there is one. */                                       \
        void drop(const struct sockaddr_in6 *peer);                                                         \
    }

WEBNET_TRANSPORT(webnet_rtc)
WEBNET_TRANSPORT(webnet_wt)

#undef WEBNET_TRANSPORT

// ---- For mmulti.cpp (webnet.cpp) ---------------------------------------------

// Starts both transports. `udp_send` sends from the game's socket; `log` may be null.
void webnet_init(void (*udp_send)(const struct sockaddr_in6 *to, const void *data, size_t size),
                 void (*log)(int level, const char *text));
void webnet_shutdown(void);

// A UDP datagram arrived from an address that is not a native player's. Returns
// true when a browser transport took it; the game then ignores it.
bool webnet_input(const struct sockaddr_in6 *from, const void *data, size_t size, uint64_t nowMs);

// Takes the next game datagram that a browser player sent. Returns its size, or
// 0 when there is none. `from` receives the player's address.
int webnet_receive(struct sockaddr_in6 *from, void *data, size_t capacity);

// True when the player at this address is a browser player.
bool webnet_is_peer(const struct sockaddr_in6 *peer);

// Sends a game datagram to a browser player. False when that address is not one.
bool webnet_send(const struct sockaddr_in6 *to, const void *data, size_t size, uint64_t nowMs);

void webnet_tick(uint64_t nowMs);
void webnet_drop(const struct sockaddr_in6 *peer);

// Tells a page that asks (webnet_frag.h) whether joining now means joining a
// match that is already running.
void webnet_set_running(bool running);

// Gives the address of a browser player whose connection has ended on its own
// since the last call (the browser closed it, or it was lost), and returns
// true; false when there is none. The game uses it to let such a player go at
// once, as it does a native player who quits, instead of waiting out its
// silence. Connections ended with webnet_drop() are not reported.
bool webnet_next_closed(struct sockaddr_in6 *peer);
