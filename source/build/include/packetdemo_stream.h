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

// Blocks compress across packet boundaries. A checkpoint starts a fresh block
// whose header exposes its timeline position without inflating the payload.
class Stream
{
    static constexpr uint32_t kBlock = 0x314b4c42; // BLK1
    static constexpr uint32_t kKeyBlock = 0x314c424b; // KBL1
    static constexpr uint32_t kEnd = 0x31444e45;   // END1
    static constexpr size_t kBlockBytes = 256u * 1024u;
    static constexpr size_t kHeaderBytes = 16;
    static constexpr size_t kKeyHeaderBytes = 24;
    static constexpr size_t kFooterBytes = 24;
    struct Checkpoint { uint64_t elapsed; fpos_t offset; };
    std::vector<uint8_t> buffer, packed;
    std::vector<Checkpoint> checkpoints;
    size_t position = 0;
    uint64_t checkpoint = 0;
    bool writeKeyHeader = false;
    bool footer = false;

    static uint32_t get32(const uint8_t *p)
    {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    }

    static void put32(uint8_t *p, uint32_t value)
    {
        for (int i = 0; i < 4; ++i) p[i] = uint8_t(value >> (i * 8));
    }

    static uint64_t keyPosition(const uint8_t *header)
    {
        return uint64_t(get32(header + 16)) | (uint64_t(get32(header + 20)) << 32);
    }

    static uint32_t headerChecksum(const uint8_t *header, bool key)
    {
        uint32_t const crc = checksum(header, 12);
        return key ? checksum(header + 16, 8, crc) : crc;
    }

    static bool validLengths(uint32_t plainSize, uint32_t storedSize)
    {
        return storedSize && storedSize <= plainSize && plainSize <= kBlockBytes;
    }

    const Checkpoint *findCheckpoint(uint64_t target) const
    {
        auto const after = std::upper_bound(checkpoints.begin(), checkpoints.end(), target,
            [](uint64_t elapsed, Checkpoint const &key) { return elapsed < key.elapsed; });
        return after == checkpoints.begin() ? nullptr : &*(after - 1);
    }

    const char *readBlock(FILE *file, bool atRecordStart)
    {
        uint8_t header[kKeyHeaderBytes];
        if (footer || std::fread(header, 1, 4, file) != 4)
            return "Truncated packet demo block or missing end marker";
        uint32_t const marker = get32(header);
        position = 0;
        if (marker == kEnd && atRecordStart)
        {
            buffer.resize(kFooterBytes);
            std::memcpy(buffer.data(), header, 4);
            if (std::fread(buffer.data() + 4, 1, kFooterBytes - 4, file) != kFooterBytes - 4)
                return "Truncated packet demo end marker";
            footer = true;
            return nullptr;
        }
        bool const key = marker == kKeyBlock;
        size_t const headerBytes = key ? kKeyHeaderBytes : kHeaderBytes;
        if ((!key && marker != kBlock) || std::fread(header + 4, 1, headerBytes - 4, file) != headerBytes - 4)
            return "Invalid packet demo block header";
        uint32_t const plainSize = get32(header + 4), storedSize = get32(header + 8);
        if (!validLengths(plainSize, storedSize))
            return "Invalid packet demo block length";
        if (key)
        {
            checkpoint = keyPosition(header);
            if (!atRecordStart || !checkpoint) return "Invalid packet demo checkpoint block";
        }

        bool const compressed = storedSize < plainSize;
        auto &stored = compressed ? packed : buffer;
        stored.resize(storedSize);
        if (std::fread(stored.data(), 1, stored.size(), file) != stored.size())
            return "Truncated packet demo block payload";
        if (~checksum(stored.data(), stored.size(), headerChecksum(header, key)) != get32(header + 12))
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
    // Collect offsets using block headers only. ReadBlock checks the CRC when
    // playback reads a selected block, including its indexed timestamp.
    const char *readCheckpoints(FILE *file, uint64_t duration)
    {
        fpos_t start, offset;
        if (std::fgetpos(file, &start)) return "Could not locate packet demo data";
        while (!std::fgetpos(file, &offset))
        {
            uint8_t header[kKeyHeaderBytes];
            if (std::fread(header, 1, 4, file) != 4) break;
            uint32_t const marker = get32(header);
            if (marker == kEnd)
            {
                if (std::fread(header + 4, 1, kFooterBytes - 4, file) == kFooterBytes - 4
                    && std::fgetc(file) == EOF && !std::ferror(file) && !std::fsetpos(file, &start))
                    return nullptr;
                break;
            }
            bool const key = marker == kKeyBlock;
            size_t const headerBytes = key ? kKeyHeaderBytes : kHeaderBytes;
            if ((!key && marker != kBlock) || std::fread(header + 4, 1, headerBytes - 4, file) != headerBytes - 4)
                break;
            uint32_t const storedSize = get32(header + 8);
            if (!validLengths(get32(header + 4), storedSize)) break;
            if (key)
            {
                uint64_t const elapsed = keyPosition(header);
                if (!elapsed || elapsed > duration || (!checkpoints.empty() && elapsed <= checkpoints.back().elapsed))
                    return "Invalid packet demo checkpoint timeline";
                checkpoints.push_back({ elapsed, offset });
            }
            if (std::fseek(file, long(storedSize), SEEK_CUR)) break;
        }
        return "Invalid packet demo block layout";
    }

    uint64_t checkpointPosition(uint64_t target) const
    {
        auto const *key = findCheckpoint(target);
        return key ? key->elapsed : 0;
    }

    bool seekCheckpoint(FILE *file, uint64_t target)
    {
        auto const *key = findCheckpoint(target);
        if (!key || std::fsetpos(file, &key->offset)) return false;
        buffer.clear();
        position = 0;
        checkpoint = 0;
        footer = false;
        return true;
    }

    bool beginCheckpoint(FILE *file, uint64_t elapsed)
    {
        if (!flush(file)) return false;
        checkpoint = elapsed;
        writeKeyHeader = true;
        return true;
    }

    uint64_t checkpointTick() const { return checkpoint; }

    bool flush(FILE *file)
    {
        if (buffer.empty()) return true;
        packed.resize(buffer.size() - 1);
        mz_ulong packedSize = packed.size();
        bool const compressed = !packed.empty()
            && mz_compress2(packed.data(), &packedSize, buffer.data(), buffer.size(), MZ_BEST_SPEED) == MZ_OK;
        uint8_t const *data = compressed ? packed.data() : buffer.data();
        size_t const size = compressed ? packedSize : buffer.size();
        uint8_t header[kKeyHeaderBytes];
        put32(header, writeKeyHeader ? kKeyBlock : kBlock);
        put32(header + 4, uint32_t(buffer.size()));
        put32(header + 8, uint32_t(size));
        put32(header + 16, uint32_t(checkpoint));
        put32(header + 20, uint32_t(checkpoint >> 32));
        put32(header + 12, ~checksum(data, size, headerChecksum(header, writeKeyHeader)));
        size_t const headerBytes = writeKeyHeader ? kKeyHeaderBytes : kHeaderBytes;
        if (std::fwrite(header, 1, headerBytes, file) != headerBytes || std::fwrite(data, 1, size, file) != size)
            return false;
        buffer.clear();
        writeKeyHeader = false;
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

    const char *read(FILE *file, uint8_t *bytes, size_t size, bool atRecordStart = false)
    {
        while (size)
        {
            if (position == buffer.size())
                if (auto const *error = readBlock(file, atRecordStart)) return error;
            size_t const count = std::min(size, buffer.size() - position);
            std::memcpy(bytes, buffer.data() + position, count);
            position += count;
            bytes += count;
            size -= count;
            atRecordStart = false;
        }
        return nullptr;
    }

    bool atFooter() const { return footer && position == buffer.size(); }
};
} // namespace packetdemo
