// Use real loopback UDP and advance the ENet clock without wall-clock sleeps.
#include <time.h>
int netEmulationTestClock(clockid_t, struct timespec*);
#define clock_gettime netEmulationTestClock
#define UNREFERENCED_PARAMETER(value) ((void)(value))
#define ENET_IMPLEMENTATION
#include "enet.h"
#undef clock_gettime

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

namespace {
constexpr unsigned packetCount = 128;
unsigned clockMs = 1000;
unsigned startMs;

struct Arrival
{
    unsigned sequence;
    unsigned delay;
};

std::vector<Arrival> incoming;

int ENET_CALLBACK captureIncoming(ENetHost* host, void*)
{
    enet_uint32 sequence;
    CHECK(host->receivedDataLength == sizeof(sequence));
    std::memcpy(&sequence, host->receivedData, sizeof(sequence));
    incoming.push_back({sequence, clockMs - startMs});
    return 1;
}

void checkArrivals(const char* direction, const std::vector<Arrival>& arrivals, unsigned minCount, unsigned maxCount,
                   unsigned minDelay, unsigned maxDelay)
{
    if (arrivals.size() < minCount || arrivals.size() > maxCount)
        std::fprintf(stderr, "%s count %zu outside %u..%u\n", direction, arrivals.size(), minCount, maxCount);
    CHECK(arrivals.size() >= minCount && arrivals.size() <= maxCount);
    std::array<bool, packetCount> seen = {};
    for (const Arrival& arrival : arrivals)
    {
        CHECK(arrival.sequence < seen.size() && !seen[arrival.sequence]);
        if (arrival.delay < minDelay || arrival.delay > maxDelay)
            std::fprintf(stderr, "%s sequence %u delay %u outside %u..%u ms\n",
                         direction, arrival.sequence, arrival.delay, minDelay, maxDelay);
        CHECK(arrival.delay >= minDelay && arrival.delay <= maxDelay);
        seen[arrival.sequence] = true;
    }
    if (minDelay != maxDelay && !arrivals.empty())
        CHECK(arrivals.front().delay < arrivals.back().delay);
}

struct Loopback
{
    Loopback();
    ~Loopback();
    void checkBatch(unsigned duration, unsigned minCount, unsigned maxCount, unsigned minDelay, unsigned maxDelay);

    ENetHost* host;
    ENetSocket socket;
    ENetAddress remote = {};
};

Loopback::Loopback()
{
    char loopback[] = "127.0.0.1";
    ENetAddress local = {};
    CHECK(enet_address_set_host(&local, loopback) == 0);
    host = enet_host_create(&local, packetCount, 1, 0, 0);
    CHECK(host && host->address.port != 0);
    enet_host_set_intercept(host, captureIncoming);

    socket = enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM);
    CHECK(socket != ENET_SOCKET_NULL);
    CHECK(enet_socket_bind(socket, &local) == 0);
    CHECK(enet_socket_set_option(socket, ENET_SOCKOPT_NONBLOCK, 1) == 0);
    CHECK(enet_socket_get_address(socket, &remote) == 0);
    CHECK(enet_address_set_host(&remote, loopback) == 0);
}

Loopback::~Loopback()
{
    enet_socket_destroy(socket);
    enet_host_destroy(host);
}

void Loopback::checkBatch(unsigned duration, unsigned minCount, unsigned maxCount, unsigned minDelay, unsigned maxDelay)
{
    startMs = clockMs;
    incoming.clear();
    for (enet_uint32 sequence = 0; sequence < packetCount; ++sequence)
    {
        // The raw socket intercepts each outbound ENet connect before any
        // acknowledgement. The inbound datagrams pass through ENet's intercept.
        CHECK(enet_host_connect(host, &remote, 1, sequence));
        ENetBuffer buffer;
        buffer.data = &sequence;
        buffer.dataLength = sizeof(sequence);
        CHECK(enet_socket_send(socket, &host->address, &buffer, 1) == sizeof(sequence));
    }
    enet_host_flush(host);

    std::vector<Arrival> outgoing;
    while (clockMs - startMs <= duration)
    {
        CHECK(enet_host_service(host, nullptr, 0) == 0);
        for (;;)
        {
            enet_uint8 datagram[ENET_PROTOCOL_MAXIMUM_MTU];
            ENetBuffer buffer;
            buffer.data = datagram;
            buffer.dataLength = sizeof(datagram);
            int length = enet_socket_receive(socket, nullptr, &buffer, 1);
            CHECK(length >= 0);
            if (length == 0)
                break;
            ENetProtocolConnect command;
            CHECK(length == sizeof(ENetProtocolHeader) + sizeof(command));
            std::memcpy(&command, datagram + sizeof(ENetProtocolHeader), sizeof(command));
            CHECK((command.header.command & ENET_PROTOCOL_COMMAND_MASK) == ENET_PROTOCOL_COMMAND_CONNECT);
            outgoing.push_back({ENET_NET_TO_HOST_32(command.data), clockMs - startMs});
        }
        ++clockMs;
    }
    checkArrivals("incoming", incoming, minCount, maxCount, minDelay, maxDelay);
    checkArrivals("outgoing", outgoing, minCount, maxCount, minDelay, maxDelay);
    for (unsigned index = 0; index < packetCount; ++index)
        enet_peer_reset(&host->peers[index]);
}
}

int netEmulationTestClock(clockid_t, struct timespec* time)
{
    time->tv_sec = clockMs / 1000;
    time->tv_nsec = clockMs % 1000 * 1000000;
    return 0;
}

int main()
{
    CHECK(enet_initialize() == 0);
    {
        Loopback link;
        link.checkBatch(0, packetCount, packetCount, 0, 0);
        enet_netEmulationSetLag(45);
        link.checkBatch(45, packetCount, packetCount, 45, 45);
        enet_netEmulationSetJitter(60);
        link.checkBatch(105, packetCount, packetCount, 45, 105);
        enet_netEmulationSetLoss(50);
        link.checkBatch(105, 32, 96, 45, 105);
        enet_netEmulationSetLoss(100);
        link.checkBatch(105, 0, 0, 0, 0);
        enet_netEmulationSetLoss(0);
        enet_netEmulationSetLag(0);
        enet_netEmulationSetJitter(0);
        link.checkBatch(0, packetCount, packetCount, 0, 0);
        enet_netEmulationSetLag(45);
        link.checkBatch(0, 0, 0, 0, 0); // Destroy the host with datagrams still queued.
    }
    enet_deinitialize();
    std::puts("PASS: loopback lag, jitter, and loss in both directions");
}
