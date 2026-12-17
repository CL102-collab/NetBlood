// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace netauth
{
using Digest = std::array<uint8_t, 32>;

inline bool equal(const Digest& digest, const uint8_t* bytes)
{
    unsigned difference = 0;
    for (size_t i = 0; i < digest.size(); ++i)
        difference |= digest[i] ^ bytes[i];
    return difference == 0;
}

// BLAKE2s-256, with its native keyed mode (RFC 7693).
inline Digest authenticate(const uint8_t* bytes, size_t length, const Digest* key = nullptr)
{
    constexpr uint32_t iv[] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                               0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    constexpr uint8_t schedule[10][16] = {
        { 0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15},
        {14, 10,  4,  8,  9, 15, 13,  6,  1, 12,  0,  2, 11,  7,  5,  3},
        {11,  8, 12,  0,  5,  2, 15, 13, 10, 14,  3,  6,  7,  1,  9,  4},
        { 7,  9,  3,  1, 13, 12, 11, 14,  2,  6,  5, 10,  4,  0, 15,  8},
        { 9,  0,  5,  7,  2,  4, 10, 15, 14,  1, 11, 12,  6,  8,  3, 13},
        { 2, 12,  6, 10,  0, 11,  8,  3,  4, 13,  7,  5, 15, 14,  1,  9},
        {12,  5,  1, 15, 14, 13,  4, 10,  0,  7,  6,  3,  9,  2,  8, 11},
        {13, 11,  7, 14, 12,  1,  3,  9,  5,  0, 15,  4,  8,  6,  2, 10},
        { 6, 15, 14,  9, 11,  3,  0,  8, 12,  2, 13,  7,  1,  4, 10,  5},
        {10,  2,  8,  4,  7,  6,  1,  5, 15, 11,  9, 14,  3, 12, 13,  0},
    };
    uint32_t state[8];
    std::copy_n(iv, 8, state);
    state[0] ^= 0x01010020 | (key ? 0x2000 : 0);
    uint64_t bytesProcessed = 0;

    auto compress = [&](const uint8_t* block, size_t size, bool last) {
        bytesProcessed += size;
        uint32_t message[16] = {};
        for (size_t i = 0; i < size; ++i)
            message[i / 4] |= uint32_t(block[i]) << (8 * (i % 4));

        uint32_t work[16];
        std::copy_n(state, 8, work);
        std::copy_n(iv, 8, work + 8);
        work[12] ^= uint32_t(bytesProcessed);
        work[13] ^= uint32_t(bytesProcessed >> 32);
        if (last) work[14] = ~work[14];

        auto rotate = [](uint32_t value, unsigned count) { return (value >> count) | (value << (32 - count)); };
        auto mix = [&](int a, int b, int c, int d, uint32_t x, uint32_t y) {
            work[a] += work[b] + x;
            work[d] = rotate(work[d] ^ work[a], 16);
            work[c] += work[d];
            work[b] = rotate(work[b] ^ work[c], 12);
            work[a] += work[b] + y;
            work[d] = rotate(work[d] ^ work[a], 8);
            work[c] += work[d];
            work[b] = rotate(work[b] ^ work[c], 7);
        };
        for (auto const& order : schedule)
        {
            mix(0, 4,  8, 12, message[order[ 0]], message[order[ 1]]);
            mix(1, 5,  9, 13, message[order[ 2]], message[order[ 3]]);
            mix(2, 6, 10, 14, message[order[ 4]], message[order[ 5]]);
            mix(3, 7, 11, 15, message[order[ 6]], message[order[ 7]]);
            mix(0, 5, 10, 15, message[order[ 8]], message[order[ 9]]);
            mix(1, 6, 11, 12, message[order[10]], message[order[11]]);
            mix(2, 7,  8, 13, message[order[12]], message[order[13]]);
            mix(3, 4,  9, 14, message[order[14]], message[order[15]]);
        }
        for (size_t i = 0; i < 8; ++i)
            state[i] ^= work[i] ^ work[i + 8];
    };

    if (key)
    {
        uint8_t block[64] = {};
        std::copy(key->begin(), key->end(), block);
        compress(block, sizeof(block), length == 0);
    }
    while (length > 64)
    {
        compress(bytes, 64, false);
        bytes += 64;
        length -= 64;
    }
    if (length || !key) compress(bytes, length, true);

    Digest digest;
    for (size_t i = 0; i < digest.size(); ++i)
        digest[i] = uint8_t(state[i / 4] >> (8 * (i % 4)));
    return digest;
}
}
