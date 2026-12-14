// NBlood packet demos. Copyright (C) 2026 NBlood contributors.
// SPDX-License-Identifier: GPL-2.0-only
#include "netdemo.h"
#include "packetdemo_auto.h"
#include "packetdemo_stream.h"
#include "playerlimits.h"

#include <cstdio>
#include <cstring>
#include <limits>
#include <utility>

namespace
{
constexpr uint8_t kMagic[8] = {'N', 'B', 'P', 'K', 'D', 'E', 'M', 0x1a};
constexpr uint32_t kPacket = 0x31544b50; // PKT1, little endian
constexpr uint32_t kCheckpoint = 0x3159454b; // KEY1, seek-only packet
constexpr uint32_t kRebase = 0x31545352; // RST1, map-generation tick restart
constexpr uint32_t kEnd = 0x31444e45;    // END1, little endian
constexpr size_t kRecordHeaderBytes = 24;
constexpr size_t kMetadataFixedBytes = 28;
constexpr size_t kMaxMapNameBytes = 1024;
using packetdemo::checksum;

struct DemoState
{
    FILE *file = nullptr;
    packetdemo::Stream stream;
    uint32_t tickRate = 30;
    uint32_t lastTick = 0;
    uint64_t elapsedTicks = 0;
    bool first = true;
    std::vector<uint8_t> pending;
    uint32_t pendingTick = 0;
    uint64_t pendingElapsedTicks = 0;
    uint64_t duration = 0;
    uint64_t seekCheckpoint = 0;
    bool haveDuration = false;
};

DemoState gRecorder, gPlayback;
std::string gError;

void Put32(std::vector<uint8_t> &out, uint32_t value)
{
    for (int i = 0; i < 4; ++i) out.push_back(uint8_t(value >> (i * 8)));
}

void Put64(std::vector<uint8_t> &out, uint64_t value)
{
    Put32(out, uint32_t(value));
    Put32(out, uint32_t(value >> 32));
}

uint32_t Get32(const uint8_t *p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

uint64_t Get64(const uint8_t *p)
{
    return uint64_t(Get32(p)) | (uint64_t(Get32(p + 4)) << 32);
}

void Close(DemoState &state)
{
    if (state.file) std::fclose(state.file);
    state = DemoState{};
}

bool Fail(DemoState &state, const char *message)
{
    gError = message;
    Close(state);
    return false;
}

bool Write(DemoState &state, const uint8_t *bytes, size_t size)
{
    if (std::fwrite(bytes, 1, size, state.file) == size) return true;
    return Fail(state, "Could not write packet demo (disk full or I/O failure)");
}

bool WriteRecord(uint32_t marker, uint32_t tick, const std::vector<uint8_t> &packet)
{
    std::vector<uint8_t> header;
    Put32(header, marker);
    Put32(header, uint32_t(packet.size()));
    Put64(header, gRecorder.elapsedTicks);
    Put32(header, tick);
    uint32_t const crc = ~checksum(packet.data(), packet.size(), checksum(header.data(), header.size()));
    Put32(header, crc);
    auto &stream = gRecorder.stream;
    FILE *const file = gRecorder.file;
    bool const written = marker == kEnd
        ? stream.flush(file) && std::fwrite(header.data(), 1, header.size(), file) == header.size()
        : stream.write(file, header.data(), header.size()) && stream.write(file, packet.data(), packet.size());
    return written || Fail(gRecorder, "Could not write packet demo (disk full or I/O failure)");
}

bool ReadPending()
{
    auto &state = gPlayback;
    for (;;)
    {
        uint8_t header[kRecordHeaderBytes];
        if (auto const *error = state.stream.read(state.file, header, sizeof(header), true))
            return Fail(state, error);
        uint32_t const marker = Get32(header);
        uint32_t const size = Get32(header + 4);
        uint64_t const elapsed = Get64(header + 8);
        uint32_t const tick = Get32(header + 16);
        bool const key = marker == kCheckpoint;
        bool const end = marker == kEnd;
        if ((!end && !key && marker != kPacket && marker != kRebase)
            || (end ? size != 0 : (!size || size > kNetDemoMaxPacketBytes)) || end != state.stream.atFooter())
            return Fail(state, "Invalid packet demo record type or length");
        if ((key && (!elapsed || elapsed != state.stream.checkpointTick()))
            || (state.first && state.seekCheckpoint && !key))
            return Fail(state, "Invalid packet demo checkpoint record");
        if (state.first ? elapsed != state.seekCheckpoint : elapsed < state.elapsedTicks)
            return Fail(state, "Invalid packet demo timeline");
        if (state.haveDuration && (elapsed > state.duration || (end && elapsed != state.duration)))
            return Fail(state, "Packet demo duration disagrees with timeline");
        if (!state.first)
        {
            uint32_t const delta = marker == kRebase ? 0 : tick - state.lastTick;
            if (delta > 0x7fffffffu || elapsed - state.elapsedTicks != delta)
                return Fail(state, "Packet demo tick and timeline disagree");
        }
        std::vector<uint8_t> bytes(size);
        if (auto const *error = state.stream.read(state.file, bytes.data(), bytes.size()))
            return Fail(state, error);
        if (~checksum(bytes.data(), bytes.size(), checksum(header, 20)) != Get32(header + 20))
            return Fail(state, "Packet demo record checksum mismatch");
        if (end)
        {
            if (state.first) return Fail(state, "Packet demo contains no server messages");
            if (std::fgetc(state.file) != EOF || std::ferror(state.file))
                return Fail(state, "Unexpected data after packet demo end marker");
            Close(state);
            return false;
        }
        state.elapsedTicks = elapsed;
        state.lastTick = tick;
        state.first = false;
        if (key && elapsed != state.seekCheckpoint)
            continue;
        state.pending.swap(bytes);
        state.pendingTick = tick;
        state.pendingElapsedTicks = elapsed;
        return true;
    }
}

bool ReadDuration()
{
    fpos_t firstRecord;
    FILE *const file = gPlayback.file;
    uint8_t end[kRecordHeaderBytes];
    if (std::fgetpos(file, &firstRecord) || std::fseek(file, -long(sizeof(end)), SEEK_END)
        || std::fread(end, 1, sizeof(end), file) != sizeof(end) || std::fsetpos(file, &firstRecord)
        || Get32(end) != kEnd || Get32(end + 4) != 0 || ~checksum(end, 20) != Get32(end + 20))
        return Fail(gPlayback, "Packet demo is missing a valid end record");

    gPlayback.duration = Get64(end + 8);
    gPlayback.haveDuration = true;
    if (auto const *error = gPlayback.stream.readCheckpoints(file, gPlayback.duration))
        return Fail(gPlayback, error);
    return true;
}

void TakePending(std::vector<uint8_t> &packet)
{
    packet = std::move(gPlayback.pending);
    gPlayback.pending.clear();
}
} // namespace

bool netDemoStartRecording(const char *path, const NetDemoInfo &info, std::string &error, std::string *autoPath)
{
    error.clear();
    if (gRecorder.file || gPlayback.file)
    {
        error = "A packet demo is already recording or playing";
        return false;
    }
    gError.clear();
    if ((!autoPath && (!path || !*path)) || !info.protocolVersion || !info.tickRate || info.tickRate > 1000
        || info.localSlot < -1 || info.localSlot >= kMaxPlayers || info.mapName.empty()
        || info.mapName.size() > kMaxMapNameBytes || info.mapName.find('\0') != std::string::npos)
    {
        error = gError = "Invalid packet demo metadata";
        return false;
    }
    gRecorder.file = autoPath ? packetdemo::openAutoRecording(".nbpk", *autoPath) : std::fopen(path, "wb");
    if (!gRecorder.file)
    {
        error = gError = "Could not create packet demo";
        return false;
    }
    gRecorder.tickRate = info.tickRate;
    std::vector<uint8_t> metadata;
    Put32(metadata, info.protocolVersion);
    Put32(metadata, info.tickRate);
    Put32(metadata, info.mapCrc);
    Put32(metadata, info.contentCrc);
    Put32(metadata, uint32_t(info.localSlot));
    Put32(metadata, uint32_t(info.mapName.size()));
    Put32(metadata, 0); // reserved
    metadata.insert(metadata.end(), info.mapName.begin(), info.mapName.end());
    std::vector<uint8_t> header(kMagic, kMagic + sizeof(kMagic));
    Put32(header, kNetDemoFormatVersion);
    Put32(header, uint32_t(metadata.size()));
    Put32(header, ~checksum(metadata.data(), metadata.size()));
    if (!Write(gRecorder, header.data(), header.size()) || !Write(gRecorder, metadata.data(), metadata.size()))
    {
        error = gError;
        if (autoPath) std::remove(autoPath->c_str());
        return false;
    }
    return true;
}

bool netDemoCheckpointDue(uint32_t serverTick)
{
    auto const &state = gRecorder;
    uint32_t const delta = serverTick - state.lastTick;
    return state.file && !state.first && delta <= 0x7fffffffu
        && state.elapsedTicks <= std::numeric_limits<uint64_t>::max() - delta
        && state.elapsedTicks + delta - state.stream.checkpointTick() >= uint64_t(state.tickRate) * 5;
}

bool netDemoBeginCheckpoint(uint32_t serverTick)
{
    if (!netDemoCheckpointDue(serverTick)) return false;
    auto &state = gRecorder;
    uint64_t const elapsed = state.elapsedTicks + uint32_t(serverTick - state.lastTick);
    return state.stream.beginCheckpoint(state.file, elapsed)
        || Fail(state, "Could not write packet demo checkpoint (disk full or I/O failure)");
}

bool netDemoRecordPacket(uint32_t serverTick, const std::vector<uint8_t> &packet, bool resetClock, bool checkpointOnly)
{
    if (!gRecorder.file) return false;
    if (packet.empty() || packet.size() > kNetDemoMaxPacketBytes)
        return Fail(gRecorder, "Invalid packet demo payload length");
    if (!gRecorder.first)
    {
        uint32_t const delta = resetClock ? 0 : serverTick - gRecorder.lastTick;
        if (delta > 0x7fffffffu || gRecorder.elapsedTicks > std::numeric_limits<uint64_t>::max() - delta)
            return Fail(gRecorder, "Packet demo server time moved backwards");
        gRecorder.elapsedTicks += delta;
    }
    gRecorder.first = false;
    gRecorder.lastTick = serverTick;
    if (checkpointOnly && (resetClock || !gRecorder.elapsedTicks || gRecorder.elapsedTicks != gRecorder.stream.checkpointTick()))
        return Fail(gRecorder, "Packet demo checkpoint packet is outside a checkpoint");
    return WriteRecord(checkpointOnly ? kCheckpoint : (resetClock ? kRebase : kPacket), serverTick, packet);
}

void netDemoStopRecording()
{
    if (!gRecorder.file) return;
    if (!WriteRecord(kEnd, gRecorder.lastTick, {})) return;
    FILE *file = gRecorder.file;
    gRecorder = DemoState{};
    if (std::fclose(file)) gError = "Could not finish packet demo (disk full or I/O failure)";
}

bool netDemoIsRecording() { return gRecorder.file != nullptr; }

bool netDemoStartPlayback(const char *path, NetDemoInfo &info, std::string &error, uint64_t *durationTicks)
{
    error.clear();
    if (gRecorder.file || gPlayback.file)
    {
        error = "A packet demo is already recording or playing";
        return false;
    }
    gError.clear();
    if (!path || !*path || !(gPlayback.file = std::fopen(path, "rb")))
    {
        error = gError = "Could not open packet demo";
        return false;
    }
    uint8_t header[20];
    if (std::fread(header, 1, sizeof(header), gPlayback.file) != sizeof(header)
        || std::memcmp(header, kMagic, sizeof(kMagic)))
        Fail(gPlayback, "Not a packet demo or truncated header (use legacy playback for DEM/EDM files)");
    else if (Get32(header + 8) != kNetDemoFormatVersion)
        Fail(gPlayback, "Unsupported packet demo format version");
    else
    {
        uint32_t const size = Get32(header + 12);
        if (size < kMetadataFixedBytes + 1 || size > kMetadataFixedBytes + kMaxMapNameBytes)
            Fail(gPlayback, "Invalid packet demo metadata length");
        else
        {
            std::vector<uint8_t> metadata(size);
            if (std::fread(metadata.data(), 1, size, gPlayback.file) != size)
                Fail(gPlayback, "Truncated packet demo metadata");
            else if (~checksum(metadata.data(), size) != Get32(header + 16))
                Fail(gPlayback, "Packet demo metadata checksum mismatch");
            else
            {
                NetDemoInfo parsed;
                parsed.protocolVersion = Get32(metadata.data());
                parsed.tickRate = Get32(metadata.data() + 4);
                parsed.mapCrc = Get32(metadata.data() + 8);
                parsed.contentCrc = Get32(metadata.data() + 12);
                uint32_t const slot = Get32(metadata.data() + 16);
                parsed.localSlot = slot == 0xffffffffu ? -1 : int32_t(slot);
                uint32_t const nameBytes = Get32(metadata.data() + 20);
                parsed.mapName.assign(reinterpret_cast<const char *>(metadata.data() + kMetadataFixedBytes), size - kMetadataFixedBytes);
                if (!parsed.protocolVersion || !parsed.tickRate || parsed.tickRate > 1000
                    || (slot != 0xffffffffu && slot >= kMaxPlayers) || nameBytes != parsed.mapName.size()
                    || parsed.mapName.find('\0') != std::string::npos || Get32(metadata.data() + 24) != 0)
                    Fail(gPlayback, "Invalid packet demo metadata");
                else
                {
                    gPlayback.tickRate = parsed.tickRate;
                    if ((!durationTicks || ReadDuration()) && ReadPending())
                    {
                        info = parsed;
                        if (durationTicks) *durationTicks = gPlayback.duration;
                        return true;
                    }
                }
            }
        }
    }
    error = gError;
    return false;
}

bool netDemoNextPacket(uint64_t elapsedMs, std::vector<uint8_t> &packet, uint32_t &serverTick)
{
    if (!gPlayback.file) return false;
    if (gPlayback.pending.empty() && !ReadPending()) return false;
    // Compare without multiplying an unbounded caller timestamp by tickRate.
    uint64_t const wholeSeconds = gPlayback.pendingElapsedTicks / gPlayback.tickRate;
    uint64_t const partialMs = (gPlayback.pendingElapsedTicks % gPlayback.tickRate) * 1000;
    uint64_t const remainder = (partialMs + gPlayback.tickRate - 1) / gPlayback.tickRate;
    uint64_t const dueMs = wholeSeconds > (std::numeric_limits<uint64_t>::max() - remainder) / 1000
        ? std::numeric_limits<uint64_t>::max() : wholeSeconds * 1000 + remainder;
    if (elapsedMs < dueMs) return false;
    TakePending(packet);
    serverTick = gPlayback.pendingTick;
    return true;
}

bool netDemoNextPacketAtTick(uint64_t target, std::vector<uint8_t> &packet, uint64_t &elapsedTicks)
{
    if (!gPlayback.file || (gPlayback.pending.empty() && !ReadPending()) || target < gPlayback.pendingElapsedTicks)
        return false;

    elapsedTicks = gPlayback.pendingElapsedTicks;
    TakePending(packet);
    return true;
}

uint64_t netDemoCheckpointPosition(uint64_t target)
{
    return gPlayback.stream.checkpointPosition(target);
}

bool netDemoSeekToCheckpoint(uint64_t target)
{
    auto &state = gPlayback;
    uint64_t const elapsed = netDemoCheckpointPosition(target);
    if (!state.file || !elapsed) return false;
    if (!state.stream.seekCheckpoint(state.file, target))
        return Fail(state, "Could not seek to packet demo checkpoint");
    state.seekCheckpoint = elapsed;
    state.pending.clear();
    state.first = true;
    return ReadPending();
}

void netDemoStopPlayback() { Close(gPlayback); }
bool netDemoIsPlaying() { return gPlayback.file != nullptr; }
const std::string &netDemoLastError() { return gError; }
