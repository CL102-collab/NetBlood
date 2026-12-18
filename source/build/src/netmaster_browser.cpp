// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef NETCODE_DISABLE
#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif
#include "enet.h"
#include "net_random.h"
#include "netmaster.h"
#include "netmaster_internal.h"
#ifdef __EMSCRIPTEN__
#include "browser_net.h"
#endif
#include "../../blood/src/netcountry.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <sstream>
#include <utility>

#ifdef _WIN32
#include <process.h>
#else
#include <pthread.h>
#endif

namespace netmaster
{
namespace
{
#ifdef _WIN32
unsigned __stdcall runWorker(void* argument)
#else
void* runWorker(void* argument)
#endif
{
    std::unique_ptr<std::function<void()>> job(static_cast<std::function<void()>*>(argument));
    (*job)();
#ifdef _WIN32
    return 0;
#else
    return nullptr;
#endif
}
}

bool detail::startWorker(std::function<void()> job)
{
    auto* argument = new (std::nothrow) std::function<void()>(std::move(job));
    if (!argument) return false;

    // The game builds with exceptions disabled. Use native thread creation so
    // resource exhaustion can be reported to the menu or the server loop.
    bool started = false;
#ifdef _WIN32
    uintptr_t const thread = _beginthreadex(nullptr, 0, runWorker, argument, 0, nullptr);
    started = thread != 0;
    if (started) CloseHandle(reinterpret_cast<HANDLE>(thread));
#else
    pthread_attr_t attributes;
    if (pthread_attr_init(&attributes) == 0)
    {
        pthread_t thread;
        if (pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED) == 0)
            started = pthread_create(&thread, &attributes, runWorker, argument) == 0;
        pthread_attr_destroy(&attributes);
    }
#endif
    if (!started) delete argument;
    return started;
}

detail::SocketRuntime::SocketRuntime() : m_ready(true)
{
#ifdef _WIN32
    // A DNS lookup can outlive a session or game ENet shutdown.
    WSADATA data;
    m_ready = WSAStartup(MAKEWORD(2, 2), &data) == 0;
#endif
}

detail::SocketRuntime::~SocketRuntime()
{
#ifdef _WIN32
    if (m_ready) WSACleanup();
#endif
}

#ifndef __EMSCRIPTEN__
namespace
{
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
using Milliseconds = std::chrono::milliseconds;

constexpr std::size_t kMaxEntries = 256, kMaxListSize = 32768;
constexpr auto kMasterTimeout = Milliseconds(5000);
constexpr auto kProbeRetry = Milliseconds(500);
constexpr auto kProbeTimeout = Milliseconds(1750);
constexpr char kChallengePrefix[] = "\\basic\\\\secure\\";
constexpr char kFinal[] = "\\final\\";

// DNS resolution can block inside the OS beyond the browser deadline. Bound
// outstanding resolver tasks across refreshes as well as within each refresh.
constexpr unsigned kMaxMasterWorkers = 32;
std::atomic<unsigned> masterWorkers{0};

struct Socket
{
    explicit Socket(ENetSocketType type) : handle(enet_socket_create(type))
    {
        if (handle == ENET_SOCKET_NULL) return;
        if (enet_socket_set_option(handle, ENET_SOCKOPT_NONBLOCK, 1) != 0)
        {
            enet_socket_destroy(handle);
            handle = ENET_SOCKET_NULL;
            return;
        }
#ifndef ENET_IPV4_ONLY
        enet_socket_set_option(handle, ENET_SOCKOPT_IPV6_V6ONLY, 0);
#endif
#ifdef SO_NOSIGPIPE
        int const enabled = 1;
        if (type == ENET_SOCKET_TYPE_STREAM)
            setsockopt(handle, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
    }

    ~Socket() { enet_socket_destroy(handle); }

    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ENetSocket handle;
};

bool waitFor(ENetSocket socket, enet_uint32 direction, Time deadline, const std::atomic<bool>& canceled)
{
    while (!canceled)
    {
        auto const now = Clock::now();
        if (now >= deadline) break;
        auto const ms = std::chrono::duration_cast<Milliseconds>(deadline - now).count();
        enet_uint32 ready = direction;
        if (enet_socket_wait(socket, &ready, std::min<int64_t>(ms + 1, 50)) != 0)
            return false;
        if (ready & direction) return true;

        int socketError;
        if (enet_socket_get_option(socket, ENET_SOCKOPT_ERROR, &socketError) != 0 || socketError)
            return false;
    }
    return false;
}

bool readTcp(ENetSocket socket, std::string& data, std::size_t capacity, Time deadline,
             const std::atomic<bool>& canceled)
{
    if (data.size() >= capacity || !waitFor(socket, ENET_SOCKET_WAIT_RECEIVE, deadline, canceled))
        return false;
    char buffer[2048];
    ENetBuffer incoming;
    incoming.data = buffer;
    incoming.dataLength = std::min(sizeof(buffer), capacity - data.size());
    int const received = enet_socket_receive(socket, nullptr, &incoming, 1);
    if (received <= 0) return false;
    data.append(buffer, received);
    return true;
}

bool sendTcp(ENetSocket socket, std::string& data, Time deadline, const std::atomic<bool>& canceled)
{
    std::size_t sent = 0;
    while (sent < data.size())
    {
        if (!waitFor(socket, ENET_SOCKET_WAIT_SEND, deadline, canceled)) return false;
        ENetBuffer outgoing;
        outgoing.data = &data[sent];
        outgoing.dataLength = data.size() - sent;
        int const count = enet_socket_send(socket, nullptr, &outgoing, 1);
        if (count < 0) return false;
        sent += count;
    }
    return true;
}

ENetAddress ipv4Address(const uint8_t bytes[4], uint16_t port)
{
    ENetAddress address{};
    address.host.s6_addr[10] = address.host.s6_addr[11] = 0xff;
    std::memcpy(&address.host.s6_addr[12], bytes, 4);
    address.port = port;
    return address;
}

bool sameAddress(const ENetAddress& first, const ENetAddress& second)
{
    return first.port == second.port && first.sin6_scope_id == second.sin6_scope_id &&
        std::memcmp(&first.host, &second.host, sizeof(first.host)) == 0;
}

bool readNumber(const std::string& input, std::size_t start, std::size_t end, unsigned maximum, unsigned& result)
{
    if (start >= end) return false;
    result = 0;
    for (std::size_t i = start; i < end; ++i)
    {
        if (input[i] < '0' || input[i] > '9') return false;
        result = result * 10 + unsigned(input[i] - '0');
        if (result > maximum) return false;
    }
    return true;
}

bool parseAddress(const std::string& text, std::size_t start, std::size_t end, ENetAddress& address)
{
    uint8_t bytes[4];
    for (unsigned i = 0; i < 4; ++i)
    {
        auto const separator = text.find(i < 3 ? '.' : ':', start);
        unsigned value;
        if (separator >= end || separator - start > 3 || !readNumber(text, start, separator, 255, value))
            return false;
        bytes[i] = uint8_t(value);
        start = separator + 1;
    }

    unsigned port;
    if (end - start > 5 || !readNumber(text, start, end, 65535, port) || port == 0 ||
        bytes[0] == 0 || bytes[0] >= 224)
        return false;
    address = ipv4Address(bytes, uint16_t(port));
    return true;
}

bool parseList(const std::string& data, std::size_t final, std::vector<ENetAddress>& output)
{
    std::size_t offset = 0;
    while (offset < final)
    {
        if (data.compare(offset, 4, "\\ip\\") != 0) return false;
        offset += 4;
        auto const end = data.find('\\', offset);
        if (end > final) return false;
        ENetAddress address;
        if (output.size() < kMaxEntries && parseAddress(data, offset, end, address) &&
            std::none_of(output.begin(), output.end(), [&](const ENetAddress& previous) {
                return sameAddress(previous, address);
            }))
            output.push_back(address);
        offset = end;
    }
    return true;
}

bool requestList(ENetAddress address, const Registration& registration, Time deadline,
                 const std::atomic<bool>& canceled, std::vector<ENetAddress>& output)
{
    Socket socket(ENET_SOCKET_TYPE_STREAM);
    int error;
    if (socket.handle == ENET_SOCKET_NULL || enet_socket_connect(socket.handle, &address) != 0 ||
        !waitFor(socket.handle, ENET_SOCKET_WAIT_SEND, deadline, canceled) ||
        enet_socket_get_option(socket.handle, ENET_SOCKOPT_ERROR, &error) != 0 || error)
        return false;

    constexpr auto prefixLength = sizeof(kChallengePrefix) - 1;
    constexpr auto challengeLength = prefixLength + 6;
    std::string greeting;
    while (greeting.size() < challengeLength)
        if (!readTcp(socket.handle, greeting, challengeLength, deadline, canceled))
            return false;
    if (greeting.compare(0, prefixLength, kChallengePrefix) != 0) return false;
    auto const validation = detail::validate(greeting.substr(prefixLength), registration.cipher);
    if (validation.empty()) return false;

    std::string request = "\\gamename\\" + registration.game + "\\enctype\\0\\validate\\" + validation +
        "\\list\\\\gamename\\" + registration.game + kFinal;
    if (!sendTcp(socket.handle, request, deadline, canceled)) return false;

    std::string list;
    while (readTcp(socket.handle, list, kMaxListSize, deadline, canceled))
    {
        auto const final = list.find(kFinal);
        if (final != std::string::npos)
        {
            std::vector<ENetAddress> addresses;
            if (!parseList(list, final, addresses)) return false;
            output = std::move(addresses);
            return true;
        }
    }
    return false;
}

bool queryMaster(const detail::Master& master, const Registration& registration, Time deadline,
                 const std::atomic<bool>& canceled, std::vector<ENetAddress>& output)
{
    detail::SocketRuntime runtime;
    if (!runtime.ready() || canceled || Clock::now() >= deadline) return false;

    addrinfo hints{};
#ifdef ENET_IPV4_ONLY
    hints.ai_family = AF_INET;
#else
    hints.ai_family = AF_UNSPEC;
#endif
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* addresses = nullptr;
    if (getaddrinfo(master.host.c_str(), nullptr, &hints, &addresses) != 0)
        return false;

    std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> resolved(addresses, freeaddrinfo);
    for (auto const* entry = addresses; entry && !canceled && Clock::now() < deadline; entry = entry->ai_next)
    {
        if (!entry->ai_addr) continue;
        ENetAddress address{};
        if (entry->ai_family == AF_INET && entry->ai_addrlen >= sizeof(sockaddr_in))
        {
            auto const* ip = reinterpret_cast<const sockaddr_in*>(entry->ai_addr);
            address = ipv4Address(reinterpret_cast<const uint8_t*>(&ip->sin_addr), master.listPort);
        }
        else if (entry->ai_family == AF_INET6 && entry->ai_addrlen >= sizeof(sockaddr_in6))
        {
            auto const* ip = reinterpret_cast<const sockaddr_in6*>(entry->ai_addr);
            address.host = ip->sin6_addr;
            address.sin6_scope_id = ip->sin6_scope_id;
            address.port = master.listPort;
        }
        else continue;

        auto const attemptEnd = std::min(deadline, Clock::now() + Milliseconds(2500));
        if (requestList(address, registration, attemptEnd, canceled, output)) return true;
    }
    return false;
}

std::string statusNonce()
{
    unsigned char bytes[16];
    if (!netSecureRandom(bytes, sizeof(bytes))) return {};

    constexpr char hex[] = "0123456789abcdef";
    std::string nonce;
    nonce.reserve(2 * sizeof(bytes));
    for (auto byte : bytes)
    {
        nonce.push_back(hex[byte >> 4]);
        nonce.push_back(hex[byte & 15]);
    }
    return nonce;
}

struct Probe
{
    explicit Probe(const ENetAddress& endpoint) : address(endpoint) {}

    ENetAddress address;
    Time started = Clock::now(), sent = started;
    std::string nonce;
    bool retried = false, done = false;
};

bool sendStatus(ENetSocket socket, Probe& probe)
{
    probe.nonce = statusNonce();
    if (probe.nonce.empty()) return false;
    std::string query = "\\status\\\\echo\\" + probe.nonce + "\\";
    ENetBuffer buffer;
    buffer.data = &query[0];
    buffer.dataLength = query.size();
    probe.sent = Clock::now();
    enet_socket_send(socket, &probe.address, &buffer, 1);
    return true;
}

std::string displayField(const std::string& text)
{
    auto display = text.substr(0, 64);
    for (char& byte : display)
        if (byte < ' ' || byte > '~' || byte == '^') byte = ' ';
    return display;
}

bool parseStatus(const std::string& data, const std::string& game, const std::string& nonce, ServerInfo& output)
{
    if (data.empty() || data[0] != '\\') return false;
    bool final = false, identity = false, echo = false;
    int players = -1, maxPlayers = -1, password = -1;
    std::string map, mode, name;
    std::size_t start = 1;
    while (start < data.size())
    {
        auto const keyEnd = data.find('\\', start);
        if (keyEnd == std::string::npos) return false;
        auto const valueEnd = std::min(data.size(), data.find('\\', keyEnd + 1));
        auto const key = data.substr(start, keyEnd - start);
        auto const value = data.substr(keyEnd + 1, valueEnd - keyEnd - 1);
        unsigned count;
        if (key == "gamename") identity = value == game;
        else if (key == "echo") echo = value == nonce;
        else if (key == "final") final = value.empty();
        else if (key == "mapname") map = displayField(value);
        else if (key == "gametype") mode = displayField(value);
        else if (key == "hostname" && serverNameError(value).empty()) name = value;
        else if (key == "numplayers" && readNumber(value, 0, value.size(), 255, count)) players = int(count);
        else if (key == "maxplayers" && readNumber(value, 0, value.size(), 255, count)) maxPlayers = int(count);
        else if (key == "password")
        {
            if (value == "1" || value == "true" || value == "True") password = 1;
            else if (value == "0" || value == "false" || value == "False") password = 0;
        }
        start = valueEnd + 1;
    }
    if (!final || !identity || !echo || players < 0 || maxPlayers < 1 || players > maxPlayers || password < 0)
        return false;
    output = {std::move(mode), std::move(map), std::move(name), players, maxPlayers, password != 0};
    return true;
}

Entry makeEntry(const Probe& probe, ServerInfo info)
{
    Entry entry;
    auto const* ip = &probe.address.host.s6_addr[12];
    char endpoint[22];
    std::snprintf(endpoint, sizeof(endpoint), "%u.%u.%u.%u:%u",
                  unsigned(ip[0]), unsigned(ip[1]), unsigned(ip[2]), unsigned(ip[3]), unsigned(probe.address.port));
    entry.endpoint = endpoint;
    uint16_t const country = netCountryLookupIPv6(probe.address.host.s6_addr);
    if (country)
    {
        entry.country.push_back(char(country >> 8));
        entry.country.push_back(char(country & 255));
    }
    entry.ping = int(std::chrono::duration_cast<Milliseconds>(Clock::now() - probe.sent).count());
    entry.info = std::move(info);
    return entry;
}
}

struct Browser::Job
{
    std::mutex mutex;
    std::atomic<bool> canceled{false};
    std::vector<Entry> servers;
    std::vector<ENetAddress> announced;
    std::string failure;
    unsigned remaining = 0;
    bool foundList = false, running = true;

    void finish(std::string reason)
    {
        std::lock_guard<std::mutex> lock(mutex);
        failure = std::move(reason);
        running = false;
    }

    void publishList(bool success, const std::vector<ENetAddress>& addresses)
    {
        std::lock_guard<std::mutex> lock(mutex);
        --remaining;
        foundList |= success;
        announced.insert(announced.end(), addresses.begin(), addresses.end());
    }

    void launchMaster(const std::shared_ptr<Job>& job, const detail::Master& master, const Registration& registration,
                      Time deadline)
    {
        if (masterWorkers.fetch_add(1) < kMaxMasterWorkers &&
            detail::startWorker([job, master, registration, deadline] {
                std::vector<ENetAddress> addresses;
                bool const success = queryMaster(master, registration, deadline, job->canceled, addresses);
                job->publishList(success, addresses);
                --masterWorkers;
            }))
            return;

        --masterWorkers;
        publishList(false, {});
    }

    void readStatus(ENetSocket socket, const std::string& game, std::vector<Probe>& probes)
    {
        // Bound each drain so unwanted UDP traffic cannot delay timeouts.
        for (int i = 0; i < 64 && !canceled; ++i)
        {
            char packet[1024];
            ENetAddress source{};
            ENetBuffer buffer;
            buffer.data = packet;
            buffer.dataLength = sizeof(packet);
            int const size = enet_socket_receive(socket, &source, &buffer, 1);
            if (size <= 0) break;
            auto const probe = std::find_if(probes.begin(), probes.end(), [&](const Probe& expected) {
                return !expected.done && sameAddress(source, expected.address);
            });
            if (probe == probes.end() || probe->nonce.empty()) continue;

            ServerInfo info;
            if (parseStatus(std::string(packet, size), game, probe->nonce, info))
            {
                probe->done = true;
                auto entry = makeEntry(*probe, std::move(info));
                std::lock_guard<std::mutex> lock(mutex);
                servers.push_back(std::move(entry));
            }
        }
    }

    void run(const std::shared_ptr<Job>& job, const Registration& registration,
             const std::vector<detail::Master>& masters)
    {
        detail::SocketRuntime runtime;
        if (!runtime.ready())
        {
            finish("Could not start browser networking");
            return;
        }
        Socket socket(ENET_SOCKET_TYPE_DATAGRAM);
        if (socket.handle == ENET_SOCKET_NULL)
        {
            finish("Could not open a server query socket");
            return;
        }

        Time const masterDeadline = Clock::now() + kMasterTimeout;
        remaining = unsigned(masters.size());
        for (const auto& master : masters) launchMaster(job, master, registration, masterDeadline);

        std::vector<Probe> probes;
        bool anyList = false;
        while (!canceled)
        {
            std::vector<ENetAddress> addresses;
            bool waitingForMasters;
            {
                std::lock_guard<std::mutex> lock(mutex);
                waitingForMasters = remaining != 0 && Clock::now() < masterDeadline;
                anyList = foundList;
                addresses.swap(announced);
            }
            for (auto const& address : addresses)
            {
                if (canceled || probes.size() == kMaxEntries) break;
                if (std::any_of(probes.begin(), probes.end(), [&](const Probe& probe) {
                    return sameAddress(address, probe.address);
                })) continue;
                probes.emplace_back(address);
                if (!sendStatus(socket.handle, probes.back()))
                {
                    finish("Could not generate a server query token");
                    return;
                }
            }

            readStatus(socket.handle, registration.game, probes);
            auto const now = Clock::now();
            bool waitingForProbes = false;
            for (auto& probe : probes)
            {
                if (probe.done) continue;
                if (now - probe.started >= kProbeTimeout)
                {
                    probe.done = true;
                    continue;
                }
                waitingForProbes = true;
                if (!probe.retried && now - probe.started >= kProbeRetry)
                {
                    probe.retried = true;
                    if (!sendStatus(socket.handle, probe))
                    {
                        finish("Could not generate a server query token");
                        return;
                    }
                }
            }
            if (!waitingForMasters && !waitingForProbes) break;
            enet_uint32 ready = ENET_SOCKET_WAIT_RECEIVE;
            if (enet_socket_wait(socket.handle, &ready, 20) != 0)
            {
                finish("Could not receive server status");
                return;
            }
        }

        if (!anyList) finish("No master server returned a list");
        else if (servers.empty() && !probes.empty()) finish("No listed servers responded");
        else finish({});
    }
};

void Browser::refresh(const Registration& registration, const char* masters)
{
    cancel();
    auto job = std::make_shared<Job>();
    m_job = job;
    auto const names = detail::parseMasters(masters);
    if (names.empty())
    {
        job->finish("No master servers configured");
        return;
    }
    auto registrationError = detail::registrationError(registration);
    if (!registrationError.empty())
    {
        job->finish(std::move(registrationError));
        return;
    }

    if (!detail::startWorker([job, names, registration] { job->run(job, registration, names); }))
        job->finish("Could not start the server browser");
}

void Browser::cancel()
{
    if (m_job) m_job->canceled = true;
    m_job.reset();
}

bool Browser::pending() const
{
    if (!m_job) return false;
    std::lock_guard<std::mutex> lock(m_job->mutex);
    return m_job->running;
}

std::string Browser::error() const
{
    if (!m_job) return {};
    std::lock_guard<std::mutex> lock(m_job->mutex);
    return m_job->failure;
}

std::vector<Entry> Browser::entries() const
{
    if (!m_job) return {};
    std::lock_guard<std::mutex> lock(m_job->mutex);
    return m_job->servers;
}
#else
struct Browser::Job
{
    Job() : request(browserNetRequestDirectory())
    {
        if (request <= 0)
            failure = "Could not start the browser server directory";
    }

    ~Job()
    {
        if (request > 0)
            browserNetCancelDirectory(request);
    }

    void update()
    {
        if (request <= 0)
            return;

        int const size = browserNetPollDirectory(request, buffer.data(), buffer.size());
        if (size == 0)
            return;
        request = 0;
        if (size < 0 || size > static_cast<int>(buffer.size()))
        {
            failure = "Could not load the browser server directory";
            return;
        }

        std::istringstream rows(std::string(buffer.data(), size - 1));
        for (std::string line; std::getline(rows, line);)
        {
            std::istringstream columns(line);
            Entry entry;
            std::string players, capacity, passworded;
            if (!std::getline(columns, entry.endpoint, '\t')
                || !std::getline(columns, entry.info.name, '\t')
                || !std::getline(columns, entry.info.map, '\t')
                || !std::getline(columns, entry.info.mode, '\t')
                || !std::getline(columns, players, '\t')
                || !std::getline(columns, capacity, '\t')
                || !std::getline(columns, passworded, '\t')
                || !std::getline(columns, entry.webSocketUrl)
                || entry.endpoint.empty() || entry.webSocketUrl.empty())
                continue;
            entry.info.players = std::atoi(players.c_str());
            entry.info.maxPlayers = std::atoi(capacity.c_str());
            entry.info.passworded = passworded == "1";
            servers.push_back(std::move(entry));
        }
    }

    int request;
    std::vector<char> buffer = std::vector<char>(128 * 1024);
    std::string failure;
    std::vector<Entry> servers;
};

void Browser::refresh(const Registration&, const char*)
{
    cancel();
    m_job = std::make_shared<Job>();
}

void Browser::cancel()
{
    m_job.reset();
}

bool Browser::pending() const
{
    if (!m_job)
        return false;
    m_job->update();
    return m_job->request > 0;
}

std::string Browser::error() const
{
    return m_job ? m_job->failure : std::string{};
}

std::vector<Entry> Browser::entries() const
{
    return m_job ? m_job->servers : std::vector<Entry>{};
}
#endif
}
#endif
