// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef NETCODE_DISABLE
#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif
#include "enet.h"
#include "net_random.h"
#include "netrcon.h"
#include "netrcon_auth.h"
#include "osd.h"
#include "../../blood/src/neturi.h"

#include <chrono>
#include <cstring>
#include <deque>
#include <memory>
#include <utility>

namespace netrcon
{
namespace
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using Bytes = std::vector<uint8_t>;
using Nonce = std::array<uint8_t, 16>;

constexpr uint8_t magic[] = {0xff, 0xff, 0xff, 0xff, 'N', 'R', 'C', 1};
enum Message : uint8_t { Hello = 1, Challenge, Request, Response };
constexpr size_t headerSize = sizeof(magic) + 1;
constexpr size_t transcriptSize = headerSize + 2 * Nonce{}.size();
constexpr size_t maxCommand = 512, maxArguments = 16;
// Keep each authenticated reply below the IPv6 minimum MTU, including the
// UDP header, while leaving room for all 16 quoted player names in status.
constexpr size_t replyPartBytes = 1120, maxReplyParts = 2;
constexpr size_t replyHeaderSize = transcriptSize + 2;
constexpr auto timeout = 5s;

struct Ticket
{
    ENetAddress endpoint{};
    Nonce client{}, server{};
    Clock::time_point expires{};
};

struct Job
{
    Ticket ticket;
    Command command;
};

struct Key
{
    Digest digest{};
    bool configured = false;
};

Key serverKey, clientKey;
std::array<Ticket, 128> tickets;
std::deque<Job> jobs;
std::array<unsigned, 64> replyBuckets{};
Clock::time_point rateWindow{};
unsigned replies = 0;
neturi::Endpoint target;
bool addressOverride = false;
bool (*getConnectedAddress)(ENetAddress&) = nullptr;

struct Client
{
    ENetSocket socket = ENET_SOCKET_NULL;
    Ticket ticket;
    Clock::time_point lastHello{};
    Digest key{};
    Bytes command;
    std::array<std::string, maxReplyParts> responseParts;
    unsigned responseCount = 0, receivedParts = 0;
    bool sent = false;
#ifdef _WIN32
    bool winsock = false;
#endif

    ~Client()
    {
        if (socket != ENET_SOCKET_NULL) enet_socket_destroy(socket);
#ifdef _WIN32
        if (winsock) WSACleanup();
#endif
    }
};

std::unique_ptr<Client> pending;

bool hasControlCharacters(const std::string& value)
{
    return std::any_of(value.begin(), value.end(), [](unsigned char ch) { return ch < 32 || ch == 127; });
}

std::string setPassword(Key& key, const std::string& password)
{
    if (password.size() > 128 || hasControlCharacters(password))
        return "RCON passwords must be at most 128 bytes and contain no control characters.";
    key.configured = !password.empty();
    key.digest = key.configured ? authenticate(reinterpret_cast<const uint8_t*>(password.data()), password.size()) : Digest{};
    return {};
}

bool sameEndpoint(const ENetAddress& first, const ENetAddress& second)
{
    return first.port == second.port && first.sin6_scope_id == second.sin6_scope_id
        && std::memcmp(&first.host, &second.host, sizeof(first.host)) == 0;
}

bool allowChallenge(const ENetAddress& endpoint, Clock::time_point now)
{
    if (now - rateWindow >= 1s)
    {
        rateWindow = now;
        replies = 0;
        replyBuckets.fill(0);
    }
    unsigned hash = 0;
    for (auto byte : endpoint.host.s6_addr) hash = hash * 31 + byte;
    auto& count = replyBuckets[hash % replyBuckets.size()];
    if (replies >= 128 || count >= 8) return false;
    ++replies;
    ++count;
    return true;
}

Bytes packet(Message message, const Ticket& ticket)
{
    Bytes bytes(transcriptSize);
    std::copy(std::begin(magic), std::end(magic), bytes.begin());
    bytes[sizeof(magic)] = message;
    std::copy(ticket.client.begin(), ticket.client.end(), bytes.begin() + headerSize);
    std::copy(ticket.server.begin(), ticket.server.end(), bytes.begin() + headerSize + ticket.client.size());
    return bytes;
}

void sign(Bytes& packet, const Digest& key)
{
    auto const tag = authenticate(packet.data(), packet.size(), &key);
    packet.insert(packet.end(), tag.begin(), tag.end());
}

bool verify(const uint8_t* bytes, size_t size, const Digest& key)
{
    if (size < transcriptSize + Digest{}.size()) return false;
    size_t const payloadSize = size - Digest{}.size();
    auto const tag = authenticate(bytes, payloadSize, &key);
    unsigned difference = 0;
    for (size_t i = 0; i < tag.size(); ++i) difference |= tag[i] ^ bytes[payloadSize + i];
    return difference == 0;
}

bool sameClientNonce(const Ticket& ticket, const uint8_t* bytes)
{
    return std::equal(ticket.client.begin(), ticket.client.end(), bytes + headerSize);
}

bool sameTranscript(const Ticket& ticket, const uint8_t* bytes)
{
    return sameClientNonce(ticket, bytes)
        && std::equal(ticket.server.begin(), ticket.server.end(), bytes + headerSize + ticket.client.size());
}

Ticket* issueTicket(const ENetAddress& endpoint, const uint8_t* bytes, Clock::time_point now)
{
    Ticket* available = nullptr;
    for (auto& ticket : tickets)
    {
        if (now >= ticket.expires)
        {
            if (!available) available = &ticket;
        }
        else if (sameEndpoint(endpoint, ticket.endpoint))
        {
            // A repeated Hello may recover a lost challenge. One ticket per
            // endpoint prevents a single socket from reserving the pool.
            return sameClientNonce(ticket, bytes) ? &ticket : nullptr;
        }
    }
    if (!available || !netSecureRandom(available->server.data(), available->server.size())) return nullptr;
    available->endpoint = endpoint;
    std::copy_n(bytes + headerSize, available->client.size(), available->client.begin());
    available->expires = now + timeout;
    return available;
}

Command readCommand(const uint8_t* bytes, size_t size)
{
    Command command;
    while (size)
    {
        const auto* end = std::find(bytes, bytes + size, uint8_t(0));
        if (end == bytes + size || command.size() == maxArguments) return {};
        std::string token(reinterpret_cast<const char*>(bytes), end - bytes);
        if (hasControlCharacters(token)) return {};
        command.push_back(std::move(token));
        size -= (end + 1) - bytes;
        bytes = end + 1;
    }
    if (command.empty() || command.front().empty()) return {};
    for (char& ch : command.front())
        if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
    return command;
}

bool send(Client& client, Bytes bytes)
{
    ENetBuffer buffer;
    buffer.data = bytes.data();
    buffer.dataLength = bytes.size();
    return enet_socket_send(client.socket, &client.ticket.endpoint, &buffer, 1) == int(bytes.size());
}

void sendHello(Client& client, Clock::time_point now)
{
    send(client, packet(Hello, client.ticket));
    client.lastHello = now;
}

bool openSocket(Client& client)
{
#ifdef _WIN32
    // Blood may be offline, and owns its separate ENet initialization when
    // connected. Acquire Winsock directly without changing ENet's global state.
    WSADATA data;
    client.winsock = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    if (!client.winsock) return false;
#endif
    client.socket = enet_socket_create(ENET_SOCKET_TYPE_DATAGRAM);
    if (client.socket == ENET_SOCKET_NULL) return false;
    enet_socket_set_option(client.socket, ENET_SOCKOPT_IPV6_V6ONLY, 0);
    return enet_socket_set_option(client.socket, ENET_SOCKOPT_NONBLOCK, 1) == 0;
}

int consolePassword(osdcmdptr_t parameter)
{
    if (!parameter->numparms)
        OSD_Printf("RCON password is %s.\n", clientKey.configured ? "set" : "unset");
    else if (parameter->numparms == 1)
    {
        auto const error = setPassword(clientKey, parameter->parms[0]);
        if (!error.empty()) OSD_Printf("%s\n", error.c_str());
        else OSD_Printf("RCON password %s.\n", clientKey.configured ? "set" : "cleared");
    }
    else return OSDCMD_SHOWHELP;
    return OSDCMD_OK;
}

int consoleAddress(osdcmdptr_t parameter)
{
    if (parameter->numparms > 1) return OSDCMD_SHOWHELP;
    if (parameter->numparms == 1)
    {
        std::string const value = parameter->parms[0];
        if (value.empty()) addressOverride = false;
        else
        {
            std::string error;
            if (!neturi::parse("netblood://" + value, target, error))
            {
                OSD_Printf("RCON: invalid address. Use a host or host:port.\n");
                return OSDCMD_OK;
            }
            addressOverride = true;
        }
    }
    if (addressOverride)
    {
        auto const host = target.host.find(':') == std::string::npos ? target.host : "[" + target.host + "]";
        OSD_Printf("RCON address: %s:%u\n", host.c_str(), unsigned(target.port));
    }
    else
        OSD_Printf("RCON address: current multiplayer server\n");
    return OSDCMD_OK;
}

int consoleCommand(osdcmdptr_t parameter)
{
    if (!parameter->numparms) return OSDCMD_SHOWHELP;
    if (!clientKey.configured)
    {
        OSD_Printf("RCON: set rconpassword first.\n");
        return OSDCMD_OK;
    }
    if (pending)
    {
        OSD_Printf("RCON: waiting for the previous command to finish.\n");
        return OSDCMD_OK;
    }

    auto client = std::make_unique<Client>();
    if (size_t(parameter->numparms) > maxArguments) return OSDCMD_SHOWHELP;
    for (int i = 0; i < parameter->numparms; ++i)
    {
        std::string const arg = parameter->parms[i];
        if (hasControlCharacters(arg) || arg.size() + 1 > maxCommand - client->command.size())
        {
            OSD_Printf("RCON: command is too long or contains control characters.\n");
            return OSDCMD_OK;
        }
        client->command.insert(client->command.end(), arg.begin(), arg.end());
        client->command.push_back(0);
    }
    if (!openSocket(*client))
    {
        OSD_Printf("RCON: cannot open a UDP socket.\n");
        return OSDCMD_OK;
    }
    auto& endpoint = client->ticket.endpoint;
    if (addressOverride)
    {
        if (enet_address_set_host(&endpoint, &target.host[0]) < 0)
        {
            OSD_Printf("RCON: cannot resolve the server address.\n");
            return OSDCMD_OK;
        }
        endpoint.port = target.port;
    }
    else if (!getConnectedAddress || !getConnectedAddress(endpoint))
    {
        OSD_Printf("RCON: set rconaddress or join a server first.\n");
        return OSDCMD_OK;
    }
    if (!netSecureRandom(client->ticket.client.data(), client->ticket.client.size()))
    {
        OSD_Printf("RCON: cannot generate a secure request.\n");
        return OSDCMD_OK;
    }
    client->key = clientKey.digest;
    auto const now = Clock::now();
    client->ticket.expires = now + timeout;
    sendHello(*client, now);
    pending = std::move(client);
    return OSDCMD_OK;
}
}

std::string setServerPassword(const std::string& password)
{
    auto const error = setPassword(serverKey, password);
    if (error.empty()) resetServer();
    return error;
}

int intercept(ENetHost* host)
{
    const auto* bytes = host->receivedData;
    size_t const size = host->receivedDataLength;
    if (size < headerSize || std::memcmp(bytes, magic, sizeof(magic)) != 0) return 0;
    if (!serverKey.configured || size < transcriptSize) return 1;

    auto const now = Clock::now();
    auto endpoint = host->receivedAddress;
    if (bytes[sizeof(magic)] == Hello && size == transcriptSize && allowChallenge(endpoint, now))
    {
        if (auto* ticket = issueTicket(endpoint, bytes, now))
        {
            auto challenge = packet(Challenge, *ticket);
            enet_host_send_raw(host, &endpoint, challenge.data(), challenge.size());
        }
    }
    else if (bytes[sizeof(magic)] == Request && size <= transcriptSize + Digest{}.size() + maxCommand
             && size > transcriptSize + Digest{}.size() && jobs.size() < 8)
    {
        for (auto& ticket : tickets)
        {
            if (now >= ticket.expires || !sameEndpoint(endpoint, ticket.endpoint) || !sameTranscript(ticket, bytes))
                continue;
            Ticket const used = ticket;
            ticket.expires = {};
            if (!verify(bytes, size, serverKey.digest)) break;
            auto command = readCommand(bytes + transcriptSize, size - transcriptSize - Digest{}.size());
            jobs.push_back({used, std::move(command)});
            break;
        }
    }
    return 1;
}

void pumpServer(ENetHost* host, Execute execute)
{
    while (host && serverKey.configured && !jobs.empty())
    {
        Job job = std::move(jobs.front());
        jobs.pop_front();
        if (Clock::now() >= job.ticket.expires) continue;
        auto answer = job.command.empty() ? "Error: malformed RCON command." : execute(job.command);
        constexpr char truncated[] = "\n[output truncated]";
        if (answer.size() > replyPartBytes * maxReplyParts)
        {
            answer.resize(replyPartBytes * maxReplyParts - sizeof(truncated) + 1);
            answer += truncated;
        }
        auto const parts = std::max<size_t>(1, (answer.size() + replyPartBytes - 1) / replyPartBytes);
        for (size_t i = 0; i < parts; ++i)
        {
            auto response = packet(Response, job.ticket);
            response.push_back(uint8_t(i));
            response.push_back(uint8_t(parts));
            auto const start = answer.begin() + i * replyPartBytes;
            auto const end = start + std::min(replyPartBytes, answer.size() - i * replyPartBytes);
            response.insert(response.end(), start, end);
            sign(response, serverKey.digest);
            enet_host_send_raw(host, &job.ticket.endpoint, response.data(), response.size());
        }
    }
}

void resetServer()
{
    tickets = {};
    jobs.clear();
    rateWindow = {};
    replies = 0;
    replyBuckets.fill(0);
}

void registerConsole(bool (*connectedAddress)(ENetAddress&))
{
    getConnectedAddress = connectedAddress;
    OSD_RegisterFunction("rconpassword", "rconpassword [password]: set the remote console password for this session", consolePassword);
    OSD_RegisterFunction("rconaddress", "rconaddress [host[:port]]: choose a server, or use an empty string for the current server", consoleAddress);
    OSD_RegisterFunction("rcon", "rcon <command> [arguments]: run a dedicated server command", consoleCommand);
}

void pumpClient()
{
    if (!pending) return;
    auto& client = *pending;
    auto const now = Clock::now();
    if (now >= client.ticket.expires)
    {
        OSD_Printf("RCON: no authenticated reply. Check the server address and password.\n");
        pending.reset();
        return;
    }
    if (!client.sent && now - client.lastHello >= 750ms) sendHello(client, now);

    uint8_t bytes[replyHeaderSize + Digest{}.size() + replyPartBytes];
    for (int budget = 0; budget < 8; ++budget)
    {
        ENetAddress endpoint{};
        ENetBuffer buffer;
        buffer.data = bytes;
        buffer.dataLength = sizeof(bytes);
        int const size = enet_socket_receive(client.socket, &endpoint, &buffer, 1);
        if (size <= 0) break;
        if (size_t(size) < transcriptSize || !sameEndpoint(endpoint, client.ticket.endpoint)
            || std::memcmp(bytes, magic, sizeof(magic)) != 0 || !sameClientNonce(client.ticket, bytes))
            continue;
        if (!client.sent && size_t(size) == transcriptSize && bytes[sizeof(magic)] == Challenge)
        {
            std::copy_n(bytes + headerSize + client.ticket.client.size(), client.ticket.server.size(), client.ticket.server.begin());
            auto request = packet(Request, client.ticket);
            request.insert(request.end(), client.command.begin(), client.command.end());
            sign(request, client.key);
            client.sent = send(client, std::move(request));
        }
        else if (client.sent && bytes[sizeof(magic)] == Response && size_t(size) >= replyHeaderSize + Digest{}.size()
                 && sameTranscript(client.ticket, bytes)
                 && verify(bytes, size, client.key))
        {
            unsigned const part = bytes[transcriptSize], count = bytes[transcriptSize + 1];
            if (part >= count || count > maxReplyParts || (client.responseCount && count != client.responseCount)) continue;
            client.responseCount = count;
            client.responseParts[part].assign(reinterpret_cast<char*>(bytes + replyHeaderSize), size - replyHeaderSize - Digest{}.size());
            client.receivedParts |= 1u << part;
            if (client.receivedParts == (1u << count) - 1)
            {
                std::string answer;
                for (auto const& piece : client.responseParts) answer += piece;
                OSD_Printf("RCON: %s\n", answer.c_str());
                pending.reset();
                return;
            }
        }
    }
}
}
#endif
