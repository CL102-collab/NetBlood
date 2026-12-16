// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef NETCODE_DISABLE
#include "enet.h"
#include "netmaster.h"
#include "netmaster_internal.h"

#ifdef __has_include
# if __has_include("netmaster_defaults.generated.h")
#  include "netmaster_defaults.generated.h"
# endif
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <numeric>

namespace netmaster
{
namespace
{
constexpr uint32_t kHeartbeatInterval = 5 * 60 * 1000;
constexpr uint32_t kDnsRetryInterval = 30 * 1000;
constexpr uint32_t kDnsRefreshInterval = 30 * 60 * 1000;
constexpr std::size_t kMaxMasters = 16;
constexpr std::size_t kGameNameLimit = 20;
constexpr std::size_t kChallengeLength = 6;

bool alnum(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

bool hexDigit(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool portNumber(const std::string& value, uint16_t& port)
{
    if (value.empty() || value.size() > 5) return false;
    unsigned number = 0;
    for (char c : value)
    {
        if (c < '0' || c > '9') return false;
        number = number * 10 + unsigned(c - '0');
    }
    if (number == 0 || number > UINT16_MAX) return false;
    port = uint16_t(number);
    return true;
}

bool parseMaster(const std::string& token, detail::Master& master)
{
    std::size_t port = token.find(':');
    if (token.front() == '[')
    {
#ifdef ENET_IPV4_ONLY
        return false;
#else
        const auto bracket = token.find(']');
        if (bracket == std::string::npos) return false;
        master.host = token.substr(1, bracket - 1);
        in6_addr address{};
        if (inet_pton(AF_INET6, master.host.c_str(), &address) != 1) return false;
        port = bracket + 1;
#endif
    }
    else
    {
        master.host = token.substr(0, port);
        if (master.host.empty() || master.host.size() > 253 ||
            !std::all_of(master.host.begin(), master.host.end(), [](char c) { return alnum(c) || c == '.' || c == '-'; }))
            return false;
    }

    if (port == token.size() || port == std::string::npos) return true;
    if (token[port] != ':') return false;
    const auto second = token.find(':', ++port);
    if (!portNumber(token.substr(port, second == std::string::npos ? second : second - port), master.listPort)) return false;
    return second == std::string::npos || portNumber(token.substr(second + 1), master.heartbeatPort);
}

bool validCipher(const std::string& cipher)
{
    return cipher.size() == kChallengeLength && std::all_of(cipher.begin(), cipher.end(), alnum);
}

bool sameEndpoint(const ENetAddress& first, const ENetAddress& second)
{
    return first.port == second.port && first.sin6_scope_id == second.sin6_scope_id &&
           std::memcmp(&first.host, &second.host, sizeof(first.host)) == 0;
}

void send(ENetHost* host, ENetAddress address, std::string packet)
{
    enet_host_send_raw(host, &address, reinterpret_cast<enet_uint8*>(&packet[0]), packet.size());
}

std::string statusText(std::string text, std::size_t limit)
{
    if (text.size() > limit) text.resize(limit);
    for (char& c : text)
    {
        if (c == '\\') c = '/';
        else if (c < ' ' || c > '~') c = '?';
    }
    return text;
}

struct MasterLookup
{
    std::mutex mutex;
    std::vector<ENetAddress> available;
    std::atomic<bool> cancelled{false};
    bool done = false;
};

void resolveMasters(const std::shared_ptr<MasterLookup>& lookup, std::vector<detail::Master> masters)
{
    detail::SocketRuntime sockets;
    if (sockets.ready())
    {
        for (auto& master : masters)
        {
            if (lookup->cancelled) break;
            // 333networks registers the source IPv4 address of the heartbeat.
            // Prefer a usable A record even when the master also has an AAAA record.
            addrinfo hints{};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            addrinfo* addresses = nullptr;
            if (getaddrinfo(master.host.c_str(), nullptr, &hints, &addresses) != 0) continue;
            const auto* address = reinterpret_cast<const sockaddr_in*>(addresses->ai_addr);
            ENetAddress endpoint{};
            endpoint.host.s6_addr[10] = endpoint.host.s6_addr[11] = 0xff;
            std::memcpy(&endpoint.host.s6_addr[12], &address->sin_addr, 4);
            endpoint.port = master.heartbeatPort;
            freeaddrinfo(addresses);
            std::lock_guard<std::mutex> guard(lookup->mutex);
            lookup->available.push_back(endpoint);
        }
    }
    std::lock_guard<std::mutex> guard(lookup->mutex);
    lookup->done = true;
}
}

namespace detail
{
std::vector<Master> parseMasters(const char* config)
{
    const std::string list = config ? config : "";
    constexpr char separators[] = ", \t\r\n";
    std::vector<Master> masters;
    auto start = list.find_first_not_of(separators);
    while (start != std::string::npos && masters.size() < kMaxMasters)
    {
        const auto end = list.find_first_of(separators, start);
        Master master;
        if (parseMaster(list.substr(start, end == std::string::npos ? end : end - start), master))
        {
            const auto duplicate = std::find_if(masters.begin(), masters.end(), [&](const Master& existing) {
                return existing.host == master.host && existing.listPort == master.listPort &&
                       existing.heartbeatPort == master.heartbeatPort;
            });
            if (duplicate == masters.end()) masters.push_back(std::move(master));
        }
        start = list.find_first_not_of(separators, end);
    }
    return masters;
}

std::string registrationError(const Registration& registration)
{
    const auto& game = registration.game;
    if (game.empty() && registration.cipher.empty())
        return "Set MasterGameName and MasterGameCipher in [Network].";
    if (game.empty() || game.size() > kGameNameLimit ||
        !std::all_of(game.begin(), game.end(), [](char c) { return alnum(c) || c == '_'; }))
        return "MasterGameName must be 1-20 letters, digits or underscores.";
    if (!validCipher(registration.cipher))
        return "MasterGameCipher must be six letters or digits.";
    return {};
}

// GameSpy v0 enctype 0. See 333networks' GameSpy0/algorithm.cpp and
// Luigi Auriemma's gsmsalg for the protocol's validation transform.
std::string validate(const std::string& challenge, const std::string& cipher)
{
    if (challenge.size() != kChallengeLength || !validCipher(cipher)) return {};

    std::array<uint8_t, 256> permutation;
    std::iota(permutation.begin(), permutation.end(), 0);
    uint8_t second = 0;
    for (unsigned i = 0; i < permutation.size(); ++i)
    {
        second = uint8_t(second + permutation[i] + cipher[i % cipher.size()]);
        std::swap(permutation[i], permutation[second]);
    }

    std::array<uint8_t, kChallengeLength> scrambled;
    uint8_t first = 0;
    second = 0;
    for (unsigned i = 0; i < scrambled.size(); ++i)
    {
        first = uint8_t(first + challenge[i] + 1);
        second = uint8_t(second + permutation[first]);
        std::swap(permutation[first], permutation[second]);
        uint8_t index = uint8_t(permutation[first] + permutation[second]);
        scrambled[i] = uint8_t(challenge[i] ^ permutation[index]);
    }

    constexpr char base64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string response;
    for (unsigned i = 0; i < scrambled.size(); i += 3)
    {
        const unsigned block = (unsigned(scrambled[i]) << 16) | (unsigned(scrambled[i + 1]) << 8) | scrambled[i + 2];
        for (int shift = 18; shift >= 0; shift -= 6) response += base64[(block >> shift) & 63];
    }
    return response;
}
}

Registration registrationWithDefaults(const Registration& configured, Game game)
{
    if (!configured.game.empty() || !configured.cipher.empty()) return configured;
#ifdef NBLOOD_MASTER_DEFAULT_GAMENAME
    if (game == Game::NBlood) return {NBLOOD_MASTER_DEFAULT_GAMENAME, NBLOOD_MASTER_DEFAULT_CIPHER};
    return {REDNUKEM_MASTER_DEFAULT_GAMENAME, REDNUKEM_MASTER_DEFAULT_CIPHER};
#else
    (void)game;
    return {};
#endif
}

struct Server::State
{
    ENetHost* host = nullptr;
    Registration registration;
    std::vector<detail::Master> masters;
    std::vector<ENetAddress> targets, refreshedTargets;
    std::shared_ptr<MasterLookup> lookup;
    uint16_t boundPort = 0, publicPort = 0;
    uint32_t lastHeartbeat = 0, lastLookup = 0, rateWindow = 0;
    unsigned replies = 0;
    std::array<unsigned, 64> replyBuckets{};
    bool heartbeatRequested = false;

    uint16_t port() const { return publicPort ? publicPort : boundPort; }

    ~State() { if (lookup) lookup->cancelled = true; }

    void beacon(ENetAddress endpoint) const
    {
        send(host, endpoint, "\\heartbeat\\" + std::to_string(port()) + "\\gamename\\" + registration.game);
    }

    bool allowReply(const ENetAddress& endpoint)
    {
        const uint32_t now = enet_time_get();
        if (now - rateWindow >= 1000)
        {
            rateWindow = now;
            replies = 0;
            replyBuckets.fill(0);
        }
        // Bound replies globally and per address; a source cannot bypass the
        // limit by varying only its UDP port.
        uint32_t hash = 0;
        const auto* bytes = reinterpret_cast<const uint8_t*>(&endpoint.host);
        for (std::size_t i = 0; i < sizeof(endpoint.host); ++i) hash = hash * 31 + bytes[i];
        auto& bucket = replyBuckets[hash % replyBuckets.size()];
        if (replies >= 128 || bucket >= 8) return false;
        ++replies;
        ++bucket;
        return true;
    }

    void resolve(uint32_t now)
    {
        lastLookup = now;
        auto job = std::make_shared<MasterLookup>();
        if (detail::startWorker([job, names = masters]() mutable { resolveMasters(job, std::move(names)); }))
            lookup = std::move(job);
    }
};

Server::Server() = default;
Server::~Server() = default;

std::string Server::start(ENetHost* host, const Registration& registration, const char* masters)
{
    stop();
    if (!host) return {};
    auto names = detail::parseMasters(masters);
    ENetAddress local{};
    if (names.empty() || enet_socket_get_address(host->socket, &local) != 0 || !local.port) return {};
    auto error = detail::registrationError(registration);
    if (!error.empty()) return error;

    m_state.reset(new State);
    m_state->host = host;
    m_state->registration = registration;
    m_state->masters = std::move(names);
    m_state->boundPort = local.port;
    m_state->lastHeartbeat = m_state->rateWindow = enet_time_get();
    m_state->resolve(m_state->lastHeartbeat);
    return {};
}

void Server::setPublicPort(uint16_t port)
{
    if (!m_state || m_state->publicPort == port) return;
    const uint16_t previous = m_state->port();
    m_state->publicPort = port;
    m_state->heartbeatRequested |= previous != m_state->port();
}

void Server::requestHeartbeat()
{
    if (m_state) m_state->heartbeatRequested = true;
}

void Server::pump()
{
    if (!m_state) return;
    State& state = *m_state;
    const uint32_t now = enet_time_get();
    if (state.lookup)
    {
        std::vector<ENetAddress> available;
        bool done;
        {
            std::lock_guard<std::mutex> guard(state.lookup->mutex);
            state.lookup->available.swap(available);
            done = state.lookup->done;
        }
        for (const ENetAddress& destination : available)
        {
            if (std::any_of(state.refreshedTargets.begin(), state.refreshedTargets.end(), [&](const ENetAddress& endpoint) {
                    return sameEndpoint(endpoint, destination);
                })) continue;
            state.refreshedTargets.push_back(destination);
            if (std::none_of(state.targets.begin(), state.targets.end(), [&](const ENetAddress& endpoint) {
                    return sameEndpoint(endpoint, destination);
                }))
            {
                state.targets.push_back(destination);
                if (!state.heartbeatRequested) state.beacon(destination);
            }
        }
        if (done)
        {
            if (!state.refreshedTargets.empty()) state.targets.swap(state.refreshedTargets);
            state.refreshedTargets.clear();
            state.lookup.reset();
        }
    }

    if (state.heartbeatRequested || now - state.lastHeartbeat >= kHeartbeatInterval)
    {
        for (const ENetAddress& destination : state.targets) state.beacon(destination);
        state.lastHeartbeat = now;
        state.heartbeatRequested = false;
    }
    // Keep serving challenges while DNS refresh is in progress.
    const uint32_t lookupInterval = state.targets.empty() ? kDnsRetryInterval : kDnsRefreshInterval;
    if (!state.lookup && now - state.lastLookup >= lookupInterval)
        state.resolve(now);
}

void Server::stop()
{
    m_state.reset();
}

int Server::intercept(ENetHost* host, ServerInfo (*getInfo)())
{
    if (!m_state || host != m_state->host || host->receivedDataLength == 0 ||
        host->receivedDataLength > 80 || host->receivedData[0] != '\\') return 0;

    State& state = *m_state;
    std::string request(reinterpret_cast<const char*>(host->receivedData), host->receivedDataLength);
    if (request.back() == '\0') request.pop_back();
    const ENetAddress source = host->receivedAddress;
    if (request.compare(0, 8, "\\secure\\") == 0)
    {
        if (request.size() == 15 && request.back() == '\\') request.pop_back();
        // A federated master can verify a relayed listing from its own
        // checker socket. GameSpy validation uses a public per-game key.
        if (request.size() == 14 && state.allowReply(source))
        {
            const std::string response = detail::validate(request.substr(8), state.registration.cipher);
            if (!response.empty()) send(host, source, "\\validate\\" + response + "\\final\\");
        }
        return 1;
    }

    std::string echo;
    constexpr char echoPrefix[] = "\\status\\\\echo\\";
    constexpr std::size_t prefixLength = sizeof(echoPrefix) - 1;
    if (request.compare(0, prefixLength, echoPrefix) == 0)
    {
        if (request.size() != prefixLength + 33 || request.back() != '\\') return 1;
        echo = request.substr(prefixLength, 32);
        if (!std::all_of(echo.begin(), echo.end(), hexDigit)) return 1;
    }
    else if (request != "\\status\\" && request != "\\info\\" && request != "\\basic\\")
        return 0;

    if (!state.allowReply(source)) return 1;
    const ServerInfo info = getInfo();
    const std::string hostname = serverNameError(info.name).empty() ? info.name : "";
    std::string response = "\\gamename\\" + state.registration.game + "\\location\\0\\hostname\\" + hostname +
                           "\\hostport\\" + std::to_string(state.port()) + "\\gametype\\" + statusText(info.mode, 32) +
                           "\\mapname\\" + statusText(info.map, 64) + "\\numplayers\\" + std::to_string(info.players) +
                           "\\maxplayers\\" + std::to_string(info.maxPlayers) + "\\password\\" + (info.passworded ? "True" : "False");
    if (!echo.empty()) response += "\\echo\\" + echo;
    send(host, source, response + "\\queryid\\1.1\\final\\");
    return 1;
}
}
#endif
