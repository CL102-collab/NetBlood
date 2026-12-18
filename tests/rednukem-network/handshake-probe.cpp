// SPDX-License-Identifier: GPL-2.0-only
// Real ENet peer: malformed/unauthorized requests must fail before joining.
#define UNREFERENCED_PARAMETER(value) ((void)(value))
#define ENET_IMPLEMENTATION
#include "enet.h"
#include "net_join_auth.h"
#include "netprotocol.h"
#include "../../source/rr/src/rnet.h"
#include <cstdio>
#include <cstdlib>
#include <string>

int main(int argc, char** argv)
{
    if (argc != 4 || enet_initialize()) return 2;
    std::string const mode = argv[2];
    bool const legacyValidation = mode == "legacy-validation";
    bool const legacyAuth = mode == "legacy-auth";
    bool const retryMalformed = mode == "retry-after-malformed";
    bool const olderProtocol = mode == "older-version";
    bool const newerProtocol = mode == "newer-version";
    uint32_t const protocolVersion = legacyValidation ? 2 : rnet::Protocol;
    ENetHost* host = enet_host_create(nullptr, 1, 3, 0, 0);
    if (!host) return 2;
    ENetAddress address{};
    address.port = uint16_t(std::atoi(argv[1]));
    char loopback[] = "127.0.0.1";
    enet_address_set_host(&address, loopback);
    // Older clients use the protocol number as ENet connect data.
    uint32_t const connectData = legacyValidation ? protocolVersion
        : legacyAuth ? rnet::ValidationRevisionTag | rnet::ValidationRevision : rnet::ClientConnectData;
    ENetPeer* peer = enet_host_connect(host, &address, 3, connectData);
    uint32_t const deadline = enet_time_get() + 10000;
    std::string rejection;
    bool unexpectedHandshake = false;
    while (peer && int32_t(deadline - enet_time_get()) > 0 && rejection.empty() && !unexpectedHandshake)
    {
        ENetEvent event{};
        if (enet_host_service(host, &event, 100) <= 0) continue;
        if (event.type != ENET_EVENT_TYPE_RECEIVE) continue;
        netwire::Reader message(event.packet->data, event.packet->dataLength);
        uint32_t const magic = message.u32(), protocol = message.u32(), map = message.u32(), tick = message.u32();
        uint8_t const type = message.u8();
        if (magic == 0x314d4e52 && protocol == protocolVersion && type == rnet::Hello)
        {
            message.u32(); message.text(128);
            netjoin::Nonce nonce{};
            if (legacyValidation || legacyAuth || message.u8() != rnet::JoinAuthenticationVersion
                || message.u8() != 1 || !message.bytes(nonce.data(), nonce.size()) || !message.end())
            {
                unexpectedHandshake = true;
                enet_packet_destroy(event.packet);
                break;
            }
            uint32_t const version = olderProtocol ? protocolVersion - 1
                : newerProtocol ? protocolVersion + 1 : protocolVersion;
            bool const plaintext = mode == "plaintext" || mode == "missing-password";
            netwire::Writer reply;
            reply.u32(magic); reply.u32(version); reply.u32(map); reply.u32(tick);
            reply.u8(plaintext ? rnet::Authenticate : rnet::AuthenticateProof);
            if (mode != "malformed")
            {
                size_t const transcriptOffset = reply.data.size();
                reply.u32(version);
                reply.text("Untrusted", 31);
                if (plaintext)
                    reply.text(mode == "plaintext" ? argv[3] : "", 128);
                else
                {
                    auto const proof = netjoin::makeProof(netjoin::Game::Rednukem, retryMalformed ? argv[3] : "incorrect", nonce,
                        reply.data.data() + transcriptOffset, reply.data.size() - transcriptOffset);
                    reply.bytes(proof.data(), proof.size());
                }
            }
            if (retryMalformed)
            {
                // A valid proof queued after the truncated one must not authorize this connection.
                ENetPacket* truncated = enet_packet_create(reply.data.data(), reply.data.size() - 1, ENET_PACKET_FLAG_RELIABLE);
                enet_peer_send(peer, 0, truncated);
            }
            ENetPacket* packet = enet_packet_create(reply.data.data(), reply.data.size(), ENET_PACKET_FLAG_RELIABLE);
            enet_peer_send(peer, 0, packet);
            enet_host_flush(host);
        }
        else if (magic == 0x314d4e52 && type == rnet::Reject)
            rejection = message.text(1024);
        else if (magic == 0x314d4e52 && type == rnet::Welcome)
            unexpectedHandshake = true;
        enet_packet_destroy(event.packet);
    }
    enet_peer_disconnect_now(peer, 0);
    enet_host_destroy(host);
    enet_deinitialize();
    std::string const expected = mode == "malformed" || retryMalformed ? "Invalid authentication"
        : olderProtocol || newerProtocol ? "protocol mismatch"
        : mode == "missing-password" || mode == "plaintext" ? "password proof is required"
        : legacyValidation || legacyAuth ? "Update Rednukem" : "Incorrect server password";
    if (unexpectedHandshake || rejection.find(expected) == std::string::npos
        || (legacyValidation && rejection.find("validation revision 1") == std::string::npos))
    {
        std::fprintf(stderr, "FAIL mode=%s unexpected-handshake=%d rejection=%s\n", mode.c_str(), unexpectedHandshake, rejection.c_str());
        return 1;
    }
    std::printf("PASS mode=%s rejection=%s\n", mode.c_str(), rejection.c_str());
    return 0;
}
