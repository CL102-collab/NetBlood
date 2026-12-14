// NBlood packet demos. Copyright (C) 2026 NBlood contributors.
// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <cstdint>
#include <string>
#include <vector>

// A packet demo is a stream of accepted server messages, not UDP datagrams.
// After each Welcome the recorder starts with a full snapshot. Later snapshots
// may use deltas against earlier snapshots in the same recording.
// Recording duplicates, fragments, unvalidated packets, or client commands here
// would make playback depend on the network conditions of the original session.
struct NetDemoInfo
{
    uint32_t protocolVersion = 1;
    uint32_t mapCrc = 0;
    uint32_t contentCrc = 0;
    uint32_t tickRate = 30;
    int32_t localSlot = -1;
    std::string mapName;
};

constexpr uint32_t kNetDemoFormatVersion = 3;
constexpr uint32_t kNetDemoMaxPacketBytes = 16u * 1024u * 1024u + 4096u;

bool netDemoStartRecording(const char *path, const NetDemoInfo &info, std::string &error, std::string *autoPath = nullptr);
// resetClock marks a map-generation Welcome whose tick counter restarts. Its
// presentation time follows the preceding map without rewinding the demo clock.
// Checkpoint-only packets restore context around a regular full snapshot
// when jumping to that checkpoint. Sequential playback skips them.
bool netDemoRecordPacket(uint32_t serverTick, const std::vector<uint8_t> &packet,
                         bool resetClock = false, bool checkpointOnly = false);
bool netDemoCheckpointDue(uint32_t serverTick);
bool netDemoBeginCheckpoint(uint32_t serverTick);
void netDemoStopRecording();
bool netDemoIsRecording();

// elapsedMs is a caller-owned monotonic playback clock, starting at zero.
// A false NextPacket result can mean "not due yet", clean EOF, or failure;
// IsPlaying and LastError distinguish these cases. Packets use the ordinary
// client message/snapshot apply path; playback must not simulate the world.
// The optional duration check requires a complete recording. Tick-based
// playback uses elapsed ticks across map generations rather than server ticks.
bool netDemoStartPlayback(const char *path, NetDemoInfo &info, std::string &error, uint64_t *durationTicks = nullptr);
bool netDemoNextPacket(uint64_t elapsedMs, std::vector<uint8_t> &packet, uint32_t &serverTick);
bool netDemoNextPacketAtTick(uint64_t target, std::vector<uint8_t> &packet, uint64_t &elapsedTicks);
// Only indexed playback (with durationTicks) can seek. A position of zero
// means no checkpoint is available before or at the target.
uint64_t netDemoCheckpointPosition(uint64_t target);
bool netDemoSeekToCheckpoint(uint64_t target);
void netDemoStopPlayback();
bool netDemoIsPlaying();
const std::string &netDemoLastError();
