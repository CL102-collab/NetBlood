// Players who join from a web browser: the host's side. See webnet.h.
//
// This file stands between the game's network layer and the two browser
// transports. It decides which transport a UDP datagram belongs to, keeps the
// game datagrams the transports hand over until the game reads them, and wraps
// outgoing game datagrams (webnet_frag.h).

#include "webnet.h"

#include "webnet_frag.h"

#include <new>
#include <stdio.h>

#ifdef _WIN32
# include <winsock2.h>
# include <ws2tcpip.h>
#else
# include <netinet/in.h>
# include <sys/socket.h>
#endif

namespace
{

enum
{
    MAXPEERS = 32,
    INBOX = 512,          // game datagrams waiting for the game; the oldest is dropped when it is full
    CLOSED = 16,          // ended connections not yet reported to the game
};

enum transport_t
{
    T_NONE,
    T_RTC,
    T_WT,
};

struct peer_t
{
    transport_t transport;
    sockaddr_in6 address;
    uint16_t nextNumber;               // for datagrams that are cut up
    webnet_frag_receiver *pieces;      // made when the first piece arrives; most peers never need it
};

struct datagram_t
{
    sockaddr_in6 from;
    uint16_t size;
    uint8_t data[WEBNET_FRAG_LARGEST];
};

bool active;
void (*udpSend)(const sockaddr_in6 *to, const void *data, size_t size);
void (*logLine)(int level, const char *text);

peer_t peers[MAXPEERS];

// The inbox is a ring. Entries are large, so it is allocated when the first
// browser player sends something.
datagram_t *inbox;
unsigned inboxHead, inboxCount;

// Addresses of players whose connections ended on their own (webnet_next_closed).
sockaddr_in6 closedList[CLOSED];
unsigned closedCount;

uint64_t lastTick;
bool matchRunning;        // what a page that asks is told (webnet_set_running)

bool same_address(const sockaddr_in6 *a, const sockaddr_in6 *b)
{
    return a->sin6_port == b->sin6_port && !memcmp(&a->sin6_addr, &b->sin6_addr, sizeof(a->sin6_addr));
}

peer_t *find_peer(const sockaddr_in6 *address)
{
    for (auto &p : peers)
        if (p.transport != T_NONE && same_address(&p.address, address))
            return &p;
    return nullptr;
}

void forget_peer(peer_t *p)
{
    // The address can be reused by a new connection before the queue drains.
    if (p->transport != T_NONE)
    {
        for (unsigned i = 0; i < inboxCount; ++i)
        {
            datagram_t &packet = inbox[(inboxHead + i) % INBOX];
            if (same_address(&packet.from, &p->address))
                packet.size = 0;
        }
    }
    delete p->pieces;
    *p = {};
}

peer_t *add_peer(const sockaddr_in6 *address, transport_t transport)
{
    if (peer_t *known = find_peer(address))
    {
        known->transport = transport;
        return known;
    }
    for (auto &p : peers)
    {
        if (p.transport == T_NONE)
        {
            p = {};
            p.transport = transport;
            p.address = *address;
            return &p;
        }
    }
    return nullptr;
}

void say(int level, const char *text)
{
    if (logLine)
        logLine(level, text);
}

// ---- What the transports call ------------------------------------------------

void transport_udp_send(const sockaddr_in6 *to, const void *data, size_t size)
{
    if (udpSend)
        udpSend(to, data, size);
}

void push_game_datagram(const sockaddr_in6 *from, const uint8_t *data, size_t size)
{
    if (size == 0 || size > sizeof(inbox->data))
        return;
    if (!inbox)
    {
        inbox = new (std::nothrow) datagram_t[INBOX];
        if (!inbox)
            return;
    }

    if (inboxCount == INBOX)   // the game is not reading: lose the oldest, as a socket buffer would
    {
        inboxHead = (inboxHead + 1) % INBOX;
        --inboxCount;
    }

    datagram_t &slot = inbox[(inboxHead + inboxCount) % INBOX];
    slot.from = *from;
    slot.size = (uint16_t)size;
    memcpy(slot.data, data, size);
    ++inboxCount;
}

void transport_deliver(const sockaddr_in6 *from, const void *data, size_t size)
{
    peer_t *p = find_peer(from);
    if (!p || size < 1)
        return;

    auto const bytes = (const uint8_t *)data;

    // The page asks what kind of program this is before it joins (webnet_frag.h).
    if (bytes[0] == WEBNET_FRAG_HELLO)
    {
        uint8_t const answer[3] = { WEBNET_FRAG_HELLO, (uint8_t)sizeof(void *), (uint8_t)(matchRunning ? 1 : 0) };
        if (p->transport == T_RTC)
            webnet_rtc::send(from, answer, sizeof(answer), lastTick);
        else
            webnet_wt::send(from, answer, sizeof(answer), lastTick);
        return;
    }

    if (bytes[0] == WEBNET_FRAG_PIECE && !p->pieces)
        p->pieces = new (std::nothrow) webnet_frag_receiver();

    if (p->pieces)
        p->pieces->receive(data, size, [from](const uint8_t *game, size_t length) { push_game_datagram(from, game, length); });
    else if (bytes[0] == WEBNET_FRAG_WHOLE)
        push_game_datagram(from, bytes + 1, size - 1);
}

void transport_closed(const sockaddr_in6 *address)
{
    if (peer_t *p = find_peer(address))
    {
        // When the list is full the report is lost, and the game notices the
        // player's silence instead.
        if (closedCount < CLOSED)
            closedList[closedCount++] = p->address;
        forget_peer(p);
    }
}

void transport_log(int level, const char *text)
{
    say(level, text);
}

const webnet_host_io hostIo = { transport_udp_send, transport_deliver, transport_closed, transport_log };

// ---- Telling the traffic apart -----------------------------------------------
// These only say whether a datagram from an unknown address could be the first
// packet of a browser connection. The transports check it properly.

// A STUN message: the top two bits are zero and bytes 4-7 hold a fixed number.
bool looks_like_stun(const uint8_t *d, size_t size)
{
    return size >= 20 && (d[0] & 0xc0) == 0 && d[4] == 0x21 && d[5] == 0x12 && d[6] == 0xa4 && d[7] == 0x42;
}

// A QUIC packet with a long header. A browser's first one fills a whole packet.
bool looks_like_quic_start(const uint8_t *d, size_t size)
{
    return size >= 1200 && (d[0] & 0xc0) == 0xc0;
}

} // namespace

void webnet_init(void (*udp_send)(const sockaddr_in6 *to, const void *data, size_t size),
                 void (*log)(int level, const char *text))
{
    if (active)
        webnet_shutdown();

    udpSend = udp_send;
    logLine = log;
    for (auto &p : peers)
        p = {};
    inboxHead = inboxCount = 0;
    closedCount = 0;

    webnet_rtc::init(hostIo);
    webnet_wt::init(hostIo);
    active = true;
}

void webnet_shutdown(void)
{
    if (!active)
        return;

    webnet_rtc::shutdown();
    webnet_wt::shutdown();
    for (auto &p : peers)
        forget_peer(&p);
    delete[] inbox;
    inbox = nullptr;
    inboxHead = inboxCount = 0;
    active = false;
}

bool webnet_input(const sockaddr_in6 *from, const void *data, size_t size, uint64_t nowMs)
{
    if (!active)
        return false;

    auto const bytes = (const uint8_t *)data;

    if (peer_t *p = find_peer(from))
    {
        // Everything from a browser player's address is for its transport.
        // (If the transport says otherwise the connection is gone on its side;
        // the datagram is still not the game's.)
        if (p->transport == T_RTC)
            webnet_rtc::input(from, data, size, nowMs);
        else
            webnet_wt::input(from, data, size, nowMs);
        return true;
    }

    if (looks_like_stun(bytes, size) && webnet_rtc::input(from, data, size, nowMs))
    {
        if (webnet_rtc::has_peer(from) && !add_peer(from, T_RTC))
        {
            say(WEBNET_LOG_WARNING, "Too many players from web browsers; a new one was turned away.");
            webnet_rtc::drop(from);
        }
        return true;
    }

    if (looks_like_quic_start(bytes, size) && webnet_wt::input(from, data, size, nowMs))
    {
        if (webnet_wt::has_peer(from) && !add_peer(from, T_WT))
        {
            say(WEBNET_LOG_WARNING, "Too many players from web browsers; a new one was turned away.");
            webnet_wt::drop(from);
        }
        return true;
    }

    return false;
}

int webnet_receive(sockaddr_in6 *from, void *data, size_t capacity)
{
    while (inboxCount)
    {
        datagram_t &slot = inbox[inboxHead];
        inboxHead = (inboxHead + 1) % INBOX;
        --inboxCount;

        if (slot.size == 0 || slot.size > capacity)
            continue;

        *from = slot.from;
        memcpy(data, slot.data, slot.size);
        return slot.size;
    }
    return 0;
}

bool webnet_is_peer(const sockaddr_in6 *peer)
{
    return active && find_peer(peer) != nullptr;
}

bool webnet_send(const sockaddr_in6 *to, const void *data, size_t size, uint64_t nowMs)
{
    peer_t *p = active ? find_peer(to) : nullptr;
    if (!p)
        return false;

    transport_t const transport = p->transport;
    return webnet_frag_send(&p->nextNumber, data, size, [to, transport, nowMs](const uint8_t *out, size_t length) {
        if (transport == T_RTC)
            webnet_rtc::send(to, out, length, nowMs);
        else
            webnet_wt::send(to, out, length, nowMs);
    });
}

void webnet_tick(uint64_t nowMs)
{
    if (!active || nowMs == lastTick)
        return;
    lastTick = nowMs;

    webnet_rtc::tick(nowMs);
    webnet_wt::tick(nowMs);
}

void webnet_drop(const sockaddr_in6 *peer)
{
    peer_t *p = active ? find_peer(peer) : nullptr;
    if (!p)
        return;

    // Forgotten first, so that a transport which reports the end of a
    // connection it was told to end is not taken for the player leaving.
    transport_t const transport = p->transport;
    forget_peer(p);

    if (transport == T_RTC)
        webnet_rtc::drop(peer);
    else
        webnet_wt::drop(peer);
}

void webnet_set_running(bool running)
{
    matchRunning = running;
}

bool webnet_next_closed(sockaddr_in6 *peer)
{
    if (!active || !closedCount)
        return false;

    *peer = closedList[--closedCount];
    return true;
}
