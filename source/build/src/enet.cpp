#include "compat.h" // for UNREFERENCED_PARAMETER

#define ENET_IMPLEMENTATION
#include "enet.h"

#ifdef __EMSCRIPTEN__
#include "browser_net.h"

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
int nb_web_udp_socket();
int nb_web_udp_bind(int, int);
int nb_web_udp_bound(int, uint8_t *);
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
