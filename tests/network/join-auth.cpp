// SPDX-License-Identifier: GPL-2.0-only
#include "net_join_auth.h"
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>

namespace
{
using netjoin::Challenge;
using netjoin::Game;
using netjoin::Proof;
using Transcript = std::array<uint8_t, 4>;

constexpr uint32_t started = 100;
constexpr uint32_t now = started + 1;
constexpr Transcript transcript{{1, 2, 3, 4}};
constexpr Transcript changedTranscript{{1, 2, 3, 5}};
const std::string password = "join fixture passphrase";

void check(bool passed, const char* message)
{
    if (passed) return;
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(EXIT_FAILURE);
}

Challenge issue(uint32_t at = started)
{
    Challenge challenge;
    check(challenge.issue(at), "could not issue a join challenge");
    return challenge;
}

Proof prove(const Challenge& challenge, Game game, const std::string& credential = password)
{
    return netjoin::makeProof(game, credential, challenge.nonce, transcript.data(), transcript.size());
}

bool consume(Challenge& challenge, Game game, const Proof& proof,
             uint32_t at = now, const Transcript& data = transcript)
{
    return challenge.consume(at, game, password, data.data(), data.size(), proof);
}

std::string hexProof(const Proof& proof)
{
    constexpr char digits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(2 * proof.size());
    for (auto byte : proof)
    {
        hex.push_back(digits[byte >> 4]);
        hex.push_back(digits[byte & 15]);
    }
    return hex;
}
}

int main()
{
    constexpr netjoin::Nonce nonce{{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}};
    constexpr std::array<uint8_t, 6> vectorTranscript{{0, 1, 0, 0x7f, 0x80, 0xff}};
    const struct { Game game; const char* expected; } known[] = {
        {Game::NBlood, "4bdb50c155d254980277988f123763ac6f9eb95c2d3c4f21f28be0a8741d8f99"},
        {Game::Rednukem, "8e1815c1a9145000091af1a125f5284ea55f33ed6e8bd13989f08fc05738d2ae"},
    };
    for (auto const& vector : known)
    {
        auto const proof = netjoin::makeProof(vector.game, password, nonce, vectorTranscript.data(), vectorTranscript.size());
        check(hexProof(proof) == vector.expected, "join proof differs from its reference digest");
    }

    for (Game game : {Game::NBlood, Game::Rednukem})
    {
        auto accepted = issue();
        auto const firstNonce = accepted.nonce;
        auto const proof = prove(accepted, game);
        check(consume(accepted, game, proof), "a fresh proof must validate");
        check(!consume(accepted, game, proof), "a used challenge must reject the same proof");

        auto another = issue();
        check(firstNonce != another.nonce, "distinct challenges reused a nonce");
        check(!consume(another, game, proof), "a proof must be bound to the challenge that issued it");
        check(!consume(another, game, prove(another, game)), "an unsuccessful attempt must consume its challenge");

        auto changed = issue();
        check(!consume(changed, game, prove(changed, game), now, changedTranscript),
              "a proof must be bound to the original join transcript");

        auto incorrect = issue();
        check(!consume(incorrect, game, prove(incorrect, game, "wrong password")),
              "a proof made with another password must fail");

        auto expiring = issue();
        check(consume(expiring, game, prove(expiring, game), started + 14999),
              "an unused challenge expired early");
        auto expired = issue();
        check(!consume(expired, game, prove(expired, game), started + 15000),
              "an expired challenge accepted a proof");

        auto wrapped = issue(std::numeric_limits<uint32_t>::max() - 10);
        check(consume(wrapped, game, prove(wrapped, game), 10), "timer wrap invalidated a fresh challenge");
    }

    auto otherGame = issue();
    check(!consume(otherGame, Game::Rednukem, prove(otherGame, Game::NBlood)),
          "a proof from one game must fail in the other game's domain");
    std::puts("PASS: join challenge authentication");
}
