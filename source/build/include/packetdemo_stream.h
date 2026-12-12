// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz.h"
#undef MINIZ_NO_ZLIB_COMPATIBLE_NAMES

namespace packetdemo
{
inline uint32_t checksum(const uint8_t *data, size_t size, uint32_t crc = 0xffffffffu)
{
    static const auto table = [] {
        std::array<uint32_t, 256> result{};
        for (uint32_t index = 0; index < result.size(); ++index)
        {
            uint32_t value = index;
            for (int bit = 0; bit < 8; ++bit)
                value = (value >> 1) ^ (0xedb88320u & (0u - (value & 1u)));
            result[index] = value;
        }
        return result;
    }();
    for (size_t i = 0; i < size; ++i)
        crc = table[(crc ^ data[i]) & 255] ^ (crc >> 8);
    return crc;
}

// Blocks compress across packet boundaries. The END1 footer stays outside
// the stream so the player can get the duration without decoding any packets.
class Stream
{
    static constexpr uint32_t kBlock = 0x314b4c42; // BLK1
    static constexpr uint32_t kEnd = 0x31444e45;   // END1
    static constexpr size_t kBlockBytes = 256u * 1024u;
    static constexpr size_t kFooterBytes = 24;
    std::vector<uint8_t> buffer, packed;
    size_t position = 0;
    bool footer = false;

    static uint32_t get32(const uint8_t *p)
    {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    }

    static void put32(uint8_t *p, uint32_t value)
    {
        for (int i = 0; i < 4; ++i) p[i] = uint8_t(value >> (i * 8));
    }

    const char *readBlock(FILE *file, bool allowFooter)
    {
        uint8_t header[16];
        if (footer || std::fread(header, 1, 4, file) != 4)
            return "Truncated packet demo block or missing end marker";
        uint32_t const marker = get32(header);
        position = 0;
        if (marker == kEnd && allowFooter)
        {
            buffer.resize(kFooterBytes);
            std::memcpy(buffer.data(), header, 4);
            if (std::fread(buffer.data() + 4, 1, kFooterBytes - 4, file) != kFooterBytes - 4)
                return "Truncated packet demo end marker";
            footer = true;
            return nullptr;
        }
        if (marker != kBlock || std::fread(header + 4, 1, sizeof(header) - 4, file) != sizeof(header) - 4)
            return "Invalid packet demo block header";
        uint32_t const plainSize = get32(header + 4), storedSize = get32(header + 8);
        if (!storedSize || storedSize > plainSize || plainSize > kBlockBytes)
            return "Invalid packet demo block length";

        bool const compressed = storedSize < plainSize;
        auto &stored = compressed ? packed : buffer;
        stored.resize(storedSize);
        if (std::fread(stored.data(), 1, stored.size(), file) != stored.size())
            return "Truncated packet demo block payload";
        if (~checksum(stored.data(), stored.size(), checksum(header, 12)) != get32(header + 12))
            return "Packet demo block checksum mismatch";
        if (compressed)
        {
            buffer.resize(plainSize);
            mz_ulong decoded = plainSize, consumed = storedSize;
            if (mz_uncompress2(buffer.data(), &decoded, stored.data(), &consumed) != MZ_OK
                || decoded != plainSize || consumed != storedSize)
                return "Invalid compressed packet demo block";
        }
        return nullptr;
    }

public:
    bool flush(FILE *file)
    {
        if (buffer.empty()) return true;
        packed.resize(buffer.size() - 1);
        mz_ulong packedSize = packed.size();
        bool const compressed = !packed.empty()
            && mz_compress2(packed.data(), &packedSize, buffer.data(), buffer.size(), MZ_BEST_SPEED) == MZ_OK;
        uint8_t const *data = compressed ? packed.data() : buffer.data();
        size_t const size = compressed ? packedSize : buffer.size();
        uint8_t header[16];
        put32(header, kBlock);
        put32(header + 4, uint32_t(buffer.size()));
        put32(header + 8, uint32_t(size));
        put32(header + 12, ~checksum(data, size, checksum(header, 12)));
        if (std::fwrite(header, 1, sizeof(header), file) != sizeof(header) || std::fwrite(data, 1, size, file) != size)
            return false;
        buffer.clear();
        return true;
    }

    bool write(FILE *file, const uint8_t *bytes, size_t size)
    {
        while (size)
        {
            size_t const count = std::min(size, kBlockBytes - buffer.size());
            buffer.insert(buffer.end(), bytes, bytes + count);
            if (buffer.size() == kBlockBytes && !flush(file)) return false;
            bytes += count;
            size -= count;
        }
        return true;
    }

    const char *read(FILE *file, uint8_t *bytes, size_t size, bool allowFooter = false)
    {
        while (size)
        {
            if (position == buffer.size())
                if (auto const *error = readBlock(file, allowFooter)) return error;
            size_t const count = std::min(size, buffer.size() - position);
            std::memcpy(bytes, buffer.data() + position, count);
            position += count;
            bytes += count;
            size -= count;
            allowFooter = false;
        }
        return nullptr;
    }

    bool atFooter() const { return footer && position == buffer.size(); }
};
} // namespace packetdemo
