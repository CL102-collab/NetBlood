// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "net_auth.h"
#include "net_random.h"

#include <string>
#include <vector>

namespace netjoin
{
enum class Game : uint8_t { NBlood = 1, Rednukem = 2 };
using Nonce = std::array<uint8_t, 16>;
using Proof = netauth::Digest;

inline Proof makeProof(Game game, const std::string& password, const Nonce& nonce,
                       const uint8_t* transcript, size_t transcriptBytes)
{
    // Keep join proofs distinct from RCON authentication and from the other
    // game's join packets, even if an operator uses the same password.
    constexpr char domain[] = "NetBlood join password v1";
    std::vector<uint8_t> message(domain, domain + sizeof(domain) - 1);
    message.reserve(message.size() + 1 + nonce.size() + transcriptBytes);
    message.push_back(static_cast<uint8_t>(game));
    message.insert(message.end(), nonce.begin(), nonce.end());
    if (transcriptBytes) message.insert(message.end(), transcript, transcript + transcriptBytes);

    auto const key = netauth::authenticate(reinterpret_cast<const uint8_t*>(password.data()), password.size());
    return netauth::authenticate(message.data(), message.size(), &key);
}

class Challenge
{
public:
    Nonce nonce{};

    bool issue(uint32_t now)
    {
        issuedAt = now;
        pending = netSecureRandom(nonce.data(), nonce.size());
        return pending;
    }

    bool consume(uint32_t now, Game game, const std::string& password,
                 const uint8_t* transcript, size_t transcriptBytes, const Proof& proof)
    {
        if (!pending) return false;
        pending = false;
        if (now - issuedAt >= 15000 || password.empty()) return false;
        return netauth::equal(makeProof(game, password, nonce, transcript, transcriptBytes), proof.data());
    }

private:
    uint32_t issuedAt = 0;
    bool pending = false;
};
}
