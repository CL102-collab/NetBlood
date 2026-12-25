#include "compat.h" // for UNREFERENCED_PARAMETER
#include "enet_idle.h"

#if defined(USE_WEBNET) && !defined(__EMSCRIPTEN__)
#define ENET_NATIVE_WEBNET
#endif

#define ENET_IMPLEMENTATION
#include "enet.h"

#ifdef ENET_NATIVE_WEBNET
#include "log.h"
#include "webnet.h"

#include <chrono>

namespace
{
// The transport owns one game socket, and all its callbacks run on the
// thread servicing that host. Standalone ENet sockets still use plain UDP.
ENetHost *browserHost;

uint64_t webnetNow()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

sockaddr_in6 webnetAddress(const ENetAddress& address)
{
    sockaddr_in6 endpoint = {};
    endpoint.sin6_family = AF_INET6;
    endpoint.sin6_addr = address.host;
    endpoint.sin6_port = ENET_HOST_TO_NET_16(address.port);
    endpoint.sin6_scope_id = address.sin6_scope_id;
    return endpoint;
}

ENetAddress gameAddress(const sockaddr_in6& endpoint)
{
    ENetAddress address = {};
    address.host = endpoint.sin6_addr;
    address.port = ENET_NET_TO_HOST_16(endpoint.sin6_port);
    address.sin6_scope_id = endpoint.sin6_scope_id;
    return address;
}

ENetPeer *peerAt(ENetHost *host, const ENetAddress& address)
{
    for (size_t i = 0; i < host->peerCount; ++i)
    {
        ENetPeer &peer = host->peers[i];
        if (peer.state != ENET_PEER_STATE_DISCONNECTED && peer.address.port == address.port &&
            memcmp(&peer.address.host, &address.host, sizeof(address.host)) == 0)
            return &peer;
    }
    return nullptr;
}

void webnetSendUDP(const sockaddr_in6 *to, const void *data, size_t size)
{
    ENetAddress address = gameAddress(*to);
    ENetBuffer buffer;
    buffer.data = const_cast<void *>(data);
    buffer.dataLength = size;
    enet_socket_send(browserHost->socket, &address, &buffer, 1);
}

void webnetLog(int level, const char *text)
{
    if (level == WEBNET_LOG_ERROR)
        LOG_F(ERROR, "%s", text);
    else if (level == WEBNET_LOG_WARNING)
        LOG_F(WARNING, "%s", text);
    else
        LOG_F(INFO, "%s", text);
}

void dispatchBrowserCloses(ENetHost *host)
{
    sockaddr_in6 endpoint;
    while (webnet_next_closed(&endpoint))
    {
        ENetPeer *const peer = peerAt(host, gameAddress(endpoint));
        if (!peer || peer->state == ENET_PEER_STATE_ZOMBIE)
            continue;
        if (peer->state <= ENET_PEER_STATE_CONNECTION_SUCCEEDED)
        {
            // The game has not received a connect event for this slot yet.
            enet_peer_reset(peer);
            continue;
        }
        peer->eventData = 0;
        enet_protocol_dispatch_state(host, peer, ENET_PEER_STATE_ZOMBIE);
    }
}

int receiveBrowserDatagram(ENetAddress *address, ENetBuffer *buffer)
{
    sockaddr_in6 from;
    while (int const length = webnet_receive(&from, buffer->data, buffer->dataLength))
    {
        if (webnet_is_peer(&from))
        {
            *address = gameAddress(from);
            return length;
        }
    }
    return 0;
}
}

bool enet_webnet_attach(ENetHost *host)
{
    if (!host || (browserHost && browserHost != host))
        return false;
    if (browserHost == host)
        return true;

    ENetAddress bound;
    if (enet_socket_get_address(host->socket, &bound) < 0 || !bound.port)
        return false;

    browserHost = host;
    webnet_init(webnetSendUDP, webnetLog);
    webnet_set_running(false);
    return true;
}

void enet_webnet_set_running(ENetHost *host, bool running)
{
    if (host && host == browserHost)
        webnet_set_running(running);
}

static void enet_webnet_detach(ENetHost *host)
{
    if (host == browserHost)
    {
        webnet_shutdown();
        browserHost = nullptr;
    }
}

static void enet_webnet_reset_peer(ENetPeer *peer)
{
    if (peer->host == browserHost && peer->state != ENET_PEER_STATE_DISCONNECTED)
    {
        sockaddr_in6 const address = webnetAddress(peer->address);
        webnet_drop(&address);
    }
}

static void enet_webnet_pump(ENetHost *host)
{
    if (host == browserHost)
    {
        webnet_tick(webnetNow());
        dispatchBrowserCloses(host);
    }
}

static enet_uint32 enet_webnet_wait(ENetHost *host, enet_uint32 wait)
{
    constexpr enet_uint32 browserTickInterval = 10;
    return host == browserHost && wait > browserTickInterval ? browserTickInterval : wait;
}

static int enet_host_send_datagram(ENetHost *host, ENetAddress *address, ENetBuffer *buffers, size_t count)
{
    if (host != browserHost || !address)
        return enet_socket_send(host->socket, address, buffers, count);

    sockaddr_in6 const to = webnetAddress(*address);
    if (!webnet_is_peer(&to))
        return enet_socket_send(host->socket, address, buffers, count);

    uint8_t datagram[ENET_PROTOCOL_MAXIMUM_MTU];
    size_t size = 0;
    for (size_t i = 0; i < count; ++i)
    {
        if (buffers[i].dataLength > sizeof(datagram) - size)
            return -1;
        if (buffers[i].dataLength)
            memcpy(datagram + size, buffers[i].data, buffers[i].dataLength);
        size += buffers[i].dataLength;
    }
    if (size)
        webnet_send(&to, datagram, size, webnetNow());
    return (int) size;
}

static int enet_host_receive_datagram(ENetHost *host, ENetAddress *address, ENetBuffer *buffer)
{
    if (host != browserHost)
        return enet_socket_receive(host->socket, address, buffer, 1);

    // ENet provides its full-sized packet buffer here, with a logical limit
    // of host->mtu. Browser handshake packets can exceed that logical limit.
    ENetBuffer wire = *buffer;
    wire.dataLength = sizeof(host->packetData[0]);
    uint64_t const now = webnetNow();
    for (int attempt = 0; attempt < 8; ++attempt)
    {
        int const gameLength = receiveBrowserDatagram(address, buffer);
        if (gameLength)
            return gameLength;

        int const wireLength = enet_socket_receive(host->socket, address, &wire, 1);
        if (wireLength <= 0)
            return wireLength;

        sockaddr_in6 const from = webnetAddress(*address);
        // A connected native peer's payload always follows the native path.
        if ((webnet_is_peer(&from) || !peerAt(host, *address)) &&
            webnet_input(&from, wire.data, wireLength, now))
        {
            dispatchBrowserCloses(host);
            continue;
        }
        return size_t(wireLength) <= buffer->dataLength ? wireLength : -1;
    }
    return receiveBrowserDatagram(address, buffer);
}
#else
bool enet_webnet_attach(ENetHost *) { return false; }
void enet_webnet_set_running(ENetHost *, bool) {}
#endif

bool enetWaitForIdleHost(ENetHost* host, uint32_t timeout)
{
    if (!host || host->connectedPeers)
        return false;
    if (!timeout || !enet_list_empty(&host->dispatchQueue))
        return true;

    host->serviceTime = enet_time_get();
    timeout = enet_emulation_wait(host, timeout);
#ifdef ENET_NATIVE_WEBNET
    timeout = enet_webnet_wait(host, timeout);
#endif
    if (!timeout)
        return true;

    // Keep the usual yield if the socket stays readable under traffic.
    enet_uint32 condition = ENET_SOCKET_WAIT_RECEIVE | ENET_SOCKET_WAIT_INTERRUPT;
    return enet_socket_wait(host->socket, &condition, timeout) == 0
        && (condition & ENET_SOCKET_WAIT_RECEIVE) == 0;
}

#ifdef __EMSCRIPTEN__
#include "browser_net.h"
#include "netmaster.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <emscripten/emscripten.h>
#include <emscripten/threading.h>

namespace
{
constexpr size_t headerSize = 7;
constexpr size_t maxDatagramSize = ENET_PROTOCOL_MAXIMUM_MTU;
constexpr double bindTimeout = 5000.;

extern "C"
{
int nb_web_is_single_player();
int nb_web_udp_socket();
int nb_web_udp_bind(int, int);
int nb_web_udp_bound(int, uint8_t *);
int nb_web_udp_host_addresses(int, uint8_t *);
int nb_web_udp_host_gamespy(int);
void nb_web_udp_host_status(int, const char *, const char *, const char *, int, int, int);
int nb_web_udp_ready(int, int);
int nb_web_udp_send(int, const uint8_t *, int);
int nb_web_udp_receive(int, uint8_t *, int);
void nb_web_udp_close(int);
int nb_web_set_join_target(const uint8_t *, int, const char *);
int nb_web_request_directory();
int nb_web_poll_directory(int, char *, size_t);
void nb_web_cancel_directory(int);
}

bool encodeAddress(uint8_t *wire, const ENetAddress& address)
{
    if (!IN6_IS_ADDR_V4MAPPED(&address.host)) return false;
    memcpy(wire, address.host.s6_addr + 12, 4);
    wire[4] = address.port >> 8;
    wire[5] = address.port & 255;
    return true;
}

void decodeAddress(ENetAddress& address, const uint8_t *wire)
{
    address = {};
    address.host.s6_addr[10] = address.host.s6_addr[11] = 255;
    memcpy(address.host.s6_addr + 12, wire, 4);
    address.port = (wire[4] << 8) | wire[5];
}
}

bool browserNetIsSinglePlayer()
{
    static bool const singlePlayer = nb_web_is_single_player() != 0;
    return singlePlayer;
}

int enet_socket_bind(ENetSocket socket, ENetAddress *address)
{
    if (!address || !IN6_IS_ADDR_UNSPECIFIED(&address->host) || emscripten_is_main_browser_thread())
        return -1;
    if (nb_web_udp_bind(socket, address->port) < 0)
        return -1;

    uint8_t bound[6];
    double const deadline = emscripten_get_now() + bindTimeout;
    while (emscripten_get_now() < deadline)
    {
        int const status = nb_web_udp_bound(socket, bound);
        if (status != 0) return status < 0 ? -1 : 0;
        emscripten_thread_sleep(5);
    }
    return -1;
}

int enet_socket_get_address(ENetSocket socket, ENetAddress *address)
{
    uint8_t bound[6];
    if (!address || nb_web_udp_bound(socket, bound) != 1)
        return -1;
    decodeAddress(*address, bound);
    return 0;
}

bool browserNetGetHostAddresses(int socket, ENetAddress& local, ENetAddress& publicAddress)
{
    uint8_t endpoints[2 * (headerSize - 1)];
    if (!nb_web_udp_host_addresses(socket, endpoints)) return false;
    decodeAddress(local, endpoints);
    decodeAddress(publicAddress, endpoints + headerSize - 1);
    return true;
}

bool browserNetBridgeManagesGameSpy(int socket)
{
    return nb_web_udp_host_gamespy(socket) != 0;
}

void browserNetPublishHostStatus(int socket, const netmaster::ServerInfo& info)
{
    nb_web_udp_host_status(socket, info.name.c_str(), info.map.c_str(), info.mode.c_str(),
                          info.players, info.maxPlayers, info.passworded);
}

ENetSocket enet_socket_create(ENetSocketType type)
{
    return type == ENET_SOCKET_TYPE_DATAGRAM ? nb_web_udp_socket() : ENET_SOCKET_NULL;
}

int enet_socket_listen(ENetSocket, int) { return -1; }
int enet_socket_connect(ENetSocket, ENetAddress *) { return -1; }
ENetSocket enet_socket_accept(ENetSocket, ENetAddress *) { return ENET_SOCKET_NULL; }

int enet_socket_set_option(ENetSocket socket, ENetSocketOption option, int value)
{
    if (socket == ENET_SOCKET_NULL) return -1;
    switch (option)
    {
    case ENET_SOCKOPT_NONBLOCK:
        return value ? 0 : -1;
    case ENET_SOCKOPT_IPV6_V6ONLY:
        return value ? -1 : 0;
    case ENET_SOCKOPT_REUSEADDR:
    case ENET_SOCKOPT_BROADCAST:
    case ENET_SOCKOPT_RCVBUF:
    case ENET_SOCKOPT_SNDBUF:
        return 0;
    default:
        return -1;
    }
}

int enet_socket_get_option(ENetSocket socket, ENetSocketOption option, int *value)
{
    if (option != ENET_SOCKOPT_ERROR || !value) return -1;
    *value = nb_web_udp_ready(socket, 0) < 0 ? EIO : 0;
    return 0;
}

int enet_socket_shutdown(ENetSocket socket, ENetSocketShutdown)
{
    enet_socket_destroy(socket);
    return 0;
}

void enet_socket_destroy(ENetSocket socket)
{
    if (socket != ENET_SOCKET_NULL) nb_web_udp_close(socket);
}

int enet_socket_send(ENetSocket socket, ENetAddress *address, ENetBuffer *buffers, size_t bufferCount)
{
    uint8_t packet[headerSize + maxDatagramSize];
    packet[0] = 1;
    if (!address || !encodeAddress(packet + 1, *address)) return -1;

    size_t packetSize = headerSize;
    for (size_t i = 0; i < bufferCount; ++i)
    {
        auto const& buffer = buffers[i];
        if (buffer.dataLength > sizeof(packet) - packetSize) return -1;
        if (buffer.dataLength)
            memcpy(packet + packetSize, buffer.data, buffer.dataLength);
        packetSize += buffer.dataLength;
    }

    return nb_web_udp_send(socket, packet, packetSize);
}

int enet_socket_receive(ENetSocket socket, ENetAddress *address, ENetBuffer *buffers, size_t bufferCount)
{
    uint8_t packet[headerSize + maxDatagramSize];
    size_t capacity = headerSize;
    for (size_t i = 0; i < bufferCount; ++i)
        capacity += std::min(buffers[i].dataLength, sizeof(packet) - capacity);

    int const packetSize = nb_web_udp_receive(socket, packet, capacity);
    if (packetSize <= 0) return packetSize;
    if (address) decodeAddress(*address, packet + 1);

    size_t offset = headerSize;
    for (size_t i = 0; i < bufferCount && offset < size_t(packetSize); ++i)
    {
        size_t const count = std::min(buffers[i].dataLength, size_t(packetSize) - offset);
        if (count) memcpy(buffers[i].data, packet + offset, count);
        offset += count;
    }
    return packetSize - headerSize;
}

int enet_socket_wait(ENetSocket socket, enet_uint32 *condition, enet_uint64 timeout)
{
    double const deadline = emscripten_get_now() + timeout;
    while (true)
    {
        int const ready = nb_web_udp_ready(socket, *condition);
        if (ready < 0) return -1;
        double const timeLeft = deadline - emscripten_get_now();
        if (ready || timeLeft <= 0 || emscripten_is_main_browser_thread())
        {
            *condition = ready;
            return 0;
        }
        emscripten_thread_sleep(std::min(timeLeft, 5.));
    }
}

int enet_socketset_select(ENetSocket, ENetSocketSet *, ENetSocketSet *, enet_uint32)
{
    // The game uses enet_socket_wait for its individual sockets.
    return -1;
}

bool browserNetSetJoinTarget(const char *endpoint, const char *url)
{
    if (!endpoint || !url) return false;
    char const* const separator = strchr(endpoint, ':');
    char address[INET_ADDRSTRLEN] = {};
    if (!separator || size_t(separator - endpoint) >= sizeof(address)) return false;
    memcpy(address, endpoint, separator - endpoint);

    uint8_t octets[4];
    if (inet_pton(AF_INET, address, octets) != 1) return false;
    char const* const port = separator + 1;
    if (*port < '0' || *port > '9') return false;
    char *end;
    unsigned long const number = strtoul(port, &end, 10);
    if (*end || number == 0 || number > UINT16_MAX) return false;
    return nb_web_set_join_target(octets, number, url) == 0;
}

int browserNetRequestDirectory() { return nb_web_request_directory(); }

int browserNetPollDirectory(int request, char *response, std::size_t capacity)
{
    return nb_web_poll_directory(request, response, capacity);
}

void browserNetCancelDirectory(int request) { nb_web_cancel_directory(request); }
#endif
