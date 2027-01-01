// SPDX-License-Identifier: GPL-2.0-or-later
// Authoritative Rednukem sessions. Offline simulation and legacy demos keep
// their original input pipeline; only this module advances an online server.
#include "duke3d.h"
#include "game.h"
#include "premap.h"
#include "gamedef.h"
#include "net.h"
#include "cmdline.h"
#include "screens.h"
#include "sounds.h"
#include "demo.h"
#include "rnet.h"
#include "rnet_bot.h"
#ifdef NETBOT_BENCHMARK
#include "netbotbenchmark.h"
#include "rnet_bot_baseline.h"
#endif
#include "rnet_snapshot.h"
#include "rnet_prediction.h"
#include "rnet_content.h"
#include "rnet_social.h"
#include "rnet_sound.h"
#include "rnet_rules.h"
#include "rnet_presence.h"
#include "rnet_uri.h"
#include "rnet_demo.h"
#include "osd_netemulation.h"
#include "../../blood/src/netprotocol.h"
#include "../../blood/src/netsnapshot.h"
#include <algorithm>
#include <array>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <deque>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <limits>
#include <memory>
#include <sstream>
#ifndef NETCODE_DISABLE
#include "enet_idle.h"
#include "net_join_auth.h"
#include "netmaster.h"
#include "netrcon.h"
#ifdef __EMSCRIPTEN__
#include "browser_net.h"
#endif
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace rnet {
namespace {
constexpr uint32_t Magic = 0x314d4e52; // RNM1: deliberately distinct from Blood and lockstep.
constexpr uint32_t PacketDemoProtocol = 2;
constexpr size_t HeaderSize = 17;
constexpr size_t MaxPacketBytes = MaxMessage + 4096; // Codec and envelope overhead.
constexpr unsigned HistorySize = 32;
constexpr uint32_t HandshakeTimeoutMs = 15000;
struct Command { uint32_t sequence = 0; input_t input{}; };
struct ReceiveRate {
    uint32_t since = 0;
    unsigned count = 0;

    bool accept(uint32_t now) {
        if (now - since >= 1000) { since = now; count = 0; }
        return ++count <= 240;
    }
};
struct PendingJoin {
    ENetPeer* peer = nullptr;
    netjoin::Challenge challenge;
    ReceiveRate rate;
    uint32_t started = 0;
    bool authenticationAttempted = false;
};
struct Slot {
    ENetPeer* peer = nullptr;
    bool authenticated = false, ready = false, contentPrepared = false, hasJoined = false, bot = false;
    uint32_t joined = 0, lastInput = 0, applied = 0, acknowledged = 0;
    ReceiveRate rate;
    std::deque<Command> commands;
    input_t held{};
    uint32_t pendingBaseline = 0;
    std::shared_ptr<const std::vector<uint8_t>> baselineBytes;
};
struct State {
    uint32_t sequence = 0;
    std::shared_ptr<const std::vector<uint8_t>> bytes;
};
std::array<Slot, MAXPLAYERS> slots;
std::array<PendingJoin, MAXPLAYERS> pendingJoins;
DukePlayer_t initialPlayer;
actor_t initialPlayerActor;
std::array<State, HistorySize> history;
netmaster::Server masterReporter;
#ifdef __EMSCRIPTEN__
bool browserBridgeManagesGameSpy = false;
uint32_t browserLastHostStatus = 0;
#endif
bool initialized = false, running = false, isDedicated = false, loaded = false;
bool pumping = false, loading = false, isPlayback = false;
int capacity = MAXPLAYERS, local = 0, recordView = -1;
int minimumPlayers = 0;
int remoteReadyHumans = -1;
int32_t packetCopies = 1, snapshotRate = 20;
uint32_t generation = 0, serverTick = 0, snapshotSequence = 0, inputSequence = 0;
uint32_t discardedInputSequence = 0;
bool missingWeaponInput = false;
uint32_t connectPhaseStart = 0, playbackStart = 0, lastApplied = 0;
uint32_t recordedSnapshot = 0;
uint32_t loadedMapCrc = 0, playbackMapCrc = 0;
double nextTick = 0;
unsigned snapshotBudget = 0;
bool snapshotRequested = true;
uint32_t presentationTick = 0;
double presentationTime = 0, presentationInterval = 0;
double snapshotSpacing = 0;
std::string remote, pendingConnect, currentMap, pendingMap, lastError, pendingError, loadedMapPath;
std::string playbackFirstMap;
std::string serverName;
bool serverNameSpecified = false, rconPasswordSpecified = false;
char serverPassword[sizeof(g_netPassword)] = {};
std::string passwordRetryAddress;
bool passwordPromptQueued = false, passwordWasIncorrect = false;
bool mapQueued = false, freshMap = false, haveWelcome = false, transportConnected = false;
bool joinAuthSent = false, joinAuthRequiresProof = false;
bool recordWelcomePending = false, recordWelcomeRebase = false, playbackFinished = false;
bool recordMapPending = false;
bool autoRecordAttempted = false, automaticRecording = false;
bool serverDemoEnabled = false, serverDemoAttempted = false;
bool instantHitscanRequested = false;
bool exitLevelRequested = false;
bool minPlayersSpecified = false;
bool contentLoadPending = false;
struct PlaybackControl
{
    DemoPlayback state;
    std::string path;
    double position = 0, lastClock = 0;
    uint64_t seekTarget = 0;
    int view = -1;
    bool restart = false, checkpointWelcome = false, userSeek = false;
    bool loadedFirstMap = false;
};
PlaybackControl demoControl;
int pendingVolume = 0, pendingLevel = 0, pendingSkill = 1;
std::vector<uint8_t> welcomeBytes;
std::deque<Command> localCommands;
uint32_t received = 0, sent = 0;

bool validSlot(int p) { return p >= 0 && p < MAXPLAYERS; }
void remove(int p);
void reconcileBots(bool allowWithoutHumans = false);

int humanPlayers(bool readyOnly = false) {
    return int(std::count_if(slots.begin(), slots.end(), [readyOnly](const Slot& slot) {
        return slot.authenticated && !slot.bot && (!readyOnly || slot.ready);
    }));
}

int findRecordingView(bool humanOnly) {
    for (int p = 0; p < MAXPLAYERS; ++p)
        if (playing(p) && (!humanOnly || !slots[p].bot)) return p;
    return -1;
}

int admissionSlot() {
    // Let a bot continue to play in a reserved slot until authentication succeeds.
    for (int p = 0; p < capacity; ++p)
        if (!slots[p].authenticated && !pendingJoins[p].peer) return p;
    for (int p = capacity - 1; p >= 0; --p)
        if (slots[p].bot && !pendingJoins[p].peer) return p;
    return -1;
}
void selectDemoView(int player)
{
    screenpeek = player;
    P_UpdateScreenPal(g_player[screenpeek].ps);
    g_restorePalette = -1;
}
bool supportedGame() { return !REALITY && !DEER && !NAM && !WW2GI; }
bool demoToolMenu() { return g_currentMenu == MENU_DEMOPLAYER || g_currentMenu == MENU_PLAYDEMO; }
bool beginPlayback(const char* path, std::string& error, uint64_t* duration, NetDemoInfo& info)
{
    if (active()) { error = "Disconnect before packet demo playback."; return false; }
    if (!supportedGame()) { error = "Packet demos require Duke Nukem 3D or Redneck Rampage game data."; return false; }
    if (!netDemoStartPlayback(path, info, error, duration)) { error = "NET playback error: " + error; return false; }
    if (info.protocolVersion != PacketDemoProtocol) {
        netDemoStopPlayback(); error = "Packet demo protocol mismatch"; return false;
    }
    playbackMapCrc = info.mapCrc;
    playbackFirstMap = info.mapName;
    isPlayback = true; playbackFinished = false; local = info.localSlot; playbackStart = timerGetTicks(); lastError.clear();
    return true;
}
std::vector<uint8_t> envelope(uint8_t type, const std::vector<uint8_t>& body, uint32_t protocol) {
    netwire::Writer out;
    out.u32(Magic); out.u32(protocol); out.u32(generation); out.u32(serverTick); out.u8(type);
    out.bytes(body.data(), body.size()); return std::move(out.data);
}
bool transmit(ENetPeer* p, uint8_t type, const std::vector<uint8_t>& body, bool reliable) {
    if (!p || body.size() > MaxPacketBytes - HeaderSize) return false;
    auto bytes = envelope(type, body, Protocol);
    ENetPacket* packet = enet_packet_create(bytes.data(), bytes.size(), reliable ? ENET_PACKET_FLAG_RELIABLE : ENET_PACKET_FLAG_UNRELIABLE_FRAGMENT);
    if (!packet) return false;
    if (enet_peer_send(p, reliable ? 0 : (type == Input ? 1 : 2), packet) < 0) {
        enet_packet_destroy(packet);
        OSD_Printf("NET could not queue message type=%u bytes=%u\n", unsigned(type), unsigned(bytes.size()));
        return false;
    }
    ++sent; return true;
}
bool remember(uint8_t type, const std::vector<uint8_t>& body, bool rebase = false, bool checkpointOnly = false) {
    if (!netDemoIsRecording() || type >= PresenceFirst || (type >= ContentFirst && type < SocialFirst)
        || ((recordMapPending || (client() && recordWelcomePending)) && type != Welcome))
        return false;
    if (type != Welcome) return netDemoRecordPacket(serverTick, envelope(type, body, PacketDemoProtocol), rebase, checkpointOnly);

    netwire::Reader in(body.data(), body.size()); netwire::Writer out;
    out.u8(in.u8()); out.u8(in.u8()); out.u32(in.u32()); out.u32(in.u32());
    out.u16(in.u16()); out.u16(in.u16()); out.u16(in.u16());
    std::string name = in.text(BMAX_PATH - 1);
    // Packet demos store the authoritative result, not live weapon rules.
    if (in.u8() > 1 || !in.end()) return false;

    // Preserve the verified local cache path for offline playback.
    out.text(client() ? content::resolveMap(name.c_str()) : name.c_str(), BMAX_PATH - 1);
    out.u32(loadedMapCrc);
    if (!checkpointOnly) recordedSnapshot = 0;  // Playback clears history on a map or viewpoint change.
    return netDemoRecordPacket(serverTick, envelope(type, out.data, PacketDemoProtocol), rebase, checkpointOnly);
}
std::vector<uint8_t> welcome(int player);
void rememberState(bool checkpointOnly = false) {
    remember(RulesFirst, rules::demoState(), false, checkpointOnly);
    for (const auto& event : social::demoState()) remember(event.first, event.second, false, checkpointOnly);
    remember(audio::Baseline, audio::demoState(), false, checkpointOnly);
}
void rememberSnapshot(const State& state, uint32_t applied) {
    if (!state.sequence || !netDemoIsRecording() || recordMapPending || (client() && recordWelcomePending)) return;
    bool const checkpoint = netDemoCheckpointDue(serverTick);
    auto const& base = history[recordedSnapshot % HistorySize];
    auto const* previous = !checkpoint && recordedSnapshot && base.sequence == recordedSnapshot ? base.bytes.get() : nullptr;
    bool delta = false;
    std::vector<uint8_t> packed;
    std::string error;
    if (!netSnapshotPack(*state.bytes, previous, packed, delta, error)) return;
    netwire::Writer out;
    out.u32(state.sequence); out.u32(delta ? recordedSnapshot : 0); out.u32(applied);
    out.bytes(packed.data(), packed.size());
    if (checkpoint) {
        if (!netDemoBeginCheckpoint(serverTick)
            || !remember(Welcome, server() ? welcome(recordView) : welcomeBytes, false, true)) return;
        rememberState(true);
    }
    if (remember(Snapshot, out.data)) recordedSnapshot = state.sequence;
}
void roster() {
    connecthead = -1;
    int previous = -1, count = 0, readyHumans = 0;
    for (int i = 0; i < MAXPLAYERS; ++i) {
        connectpoint2[i] = -1;
        g_player[i].playerquitflag = playing(i);
        if (!playing(i)) continue;
        if (previous < 0) connecthead = i; else connectpoint2[previous] = i;
        previous = i; ++count;
        readyHumans += !slots[i].bot;
    }
    // The simulation's closest-player helpers require a valid sentinel even
    // when the server is empty. It is hidden and excluded from player updates.
    if (connecthead < 0) connecthead = 0;
    numplayers = count;
    g_mostConcurrentPlayers = MAXPLAYERS;
    ud.multimode = MAXPLAYERS;
    if (server()) {
        if (dedicated()) myconnectindex = screenpeek = connecthead;
        std::vector<uint8_t> const body{uint8_t(readyHumans)};
        for (auto const& slot : slots)
            if (slot.peer && slot.authenticated && slot.ready) transmit(slot.peer, ReadyHumans, body, true);
    }
}
void hidePlayer(int p) {
    int const s = g_player[p].ps->i;
    if (s >= 0 && s < MAXSPRITES && sprite[s].statnum < MAXSTATUS) {
        sprite[s].cstat = 32768; sprite[s].extra = 0;
        changespritestat(s, STAT_NETALLOC);
    }
}
bool provisionPlayers() {
    initialPlayer = *g_player[0].ps;
    auto const& initial = initialPlayer;
    spritetype const initialSprite = sprite[initial.i];
    initialPlayerActor = actor[initial.i];
    // Level setup retained the locations of extra map starts. Their hidden
    // sprites still have player 0's slot number and would move that player.
    if (DUKE)
        for (int s = headspritestat[STAT_PLAYER]; s >= 0;) {
            int const next = nextspritestat[s];
            if (s != initial.i && sprite[s].picnum == APLAYER && (sprite[s].cstat & 32768)) A_DeleteSprite(s);
            s = next;
        }
    for (int p = 1; p < MAXPLAYERS; ++p) {
        *g_player[p].ps = initial;
        int const s = insertsprite(initial.cursectnum, STAT_NETALLOC);
        if (s < 0) { fail("No free sprites for multiplayer players"); return false; }
        sprite[s] = initialSprite;
        sprite[s].statnum = STAT_NETALLOC;
        sprite[s].yvel = p; sprite[s].owner = s;
        actor[s] = initialPlayerActor;
#ifdef POLYMER
        actor[s].lightptr = nullptr; actor[s].lightId = -1;
#endif
        g_player[p].ps->i = s;
        g_player[p].ps->frag_ps = p;
        // Co-op fixed respawn must also work on maps with fewer spawn points.
        if (p >= g_playerSpawnCnt) g_playerSpawnPoints[p] = g_playerSpawnPoints[p % std::max(1, g_playerSpawnCnt)];
    }
    for (int p = 0; p < MAXPLAYERS; ++p) hidePlayer(p);
    return true;
}
void spawn(int p) {
    auto& player = *g_player[p].ps;
    changespritestat(player.i, STAT_PLAYER);
    player.gm = MODE_GAME;
    player.team = g_player[p].pteam;
    P_ResetPlayer(p, false);
    sprite[player.i].yvel = p;
    sprite[player.i].extra = player.max_player_health;
    player.last_extra = player.max_player_health;
}
void resetSlotPlayer(int p) {
    auto& player = g_player[p];
    int const body = player.ps->i;
    *player.ps = initialPlayer;
    player.ps->i = body;
    player.pteam = 0;
    player.pcolor = player.ps->palookup;
    Bmemset(player.frags, 0, sizeof(player.frags));
    Bmemcpy(actor[body].t_data, initialPlayerActor.t_data, sizeof(actor[body].t_data));
}
void clearPlayerWeapons(int body) {
    // The slot's body is reused. Its old ordnance must not adopt a new
    // player as owner or credit that player for the previous player's attack.
    for (int s = 0; s < MAXSPRITES; ++s) {
        auto const& object = sprite[s];
        if (s == body || object.statnum >= MAXSTATUS) continue;
        if (actor[s].owner == body && actor[s].extra >= 0) {
            actor[s].owner = -1;
            actor[s].extra = -1;
        }
        if (object.owner != body) continue;
        if (object.picnum == TRIPBOMB) {
            for (int laser = headspritestat[STAT_MISC]; laser >= 0;) {
                int const next = nextspritestat[laser];
                if (sprite[laser].picnum == LASERLINE && sprite[laser].hitag == object.hitag) A_DeleteSprite(laser);
                laser = next;
            }
            A_DeleteSprite(s);
        } else if (object.statnum == STAT_PROJECTILE || object.picnum == HEAVYHBOMB) A_DeleteSprite(s);
    }
    audio::deleted(body);
}
void clearHistory() {
    for (auto& state : history) state = State{};
    snapshotSequence = lastApplied = inputSequence = recordedSnapshot = 0;
    snapshotBudget = 0;
    snapshotRequested = true;
    remoteReadyHumans = -1;
    presentationTime = presentationInterval = 0;
    snapshotSpacing = 0;
    localCommands.clear();
    missingWeaponInput = false;
    clearWeaponPrediction();
    clearProjectilePresentation();
    for (auto& slot : slots) {
        slot.acknowledged = slot.applied = 0;
        slot.commands.clear(); slot.held = input_t{};
        slot.pendingBaseline = 0; slot.baselineBytes.reset();
    }
}
std::vector<uint8_t> welcome(int player) {
    netwire::Writer out;
    out.u8(uint8_t(player)); out.u8(uint8_t(capacity));
    out.u32(g_gameType); out.u32(g_scriptcrc);
    out.u16(ud.volume_number); out.u16(ud.level_number); out.u16(ud.player_skill);
    out.text(currentMap, BMAX_PATH - 1);
    out.u8(rules::instantHitscan());
    return std::move(out.data);
}
void beginJoin(int p) {
    slots[p].ready = false; slots[p].contentPrepared = false;
    transmit(slots[p].peer, Welcome, welcome(p), true);
    // The client accepts presence only after the Welcome for this generation.
    presence::sendAdvertisement(p);
    content::offer(p);
}
std::string mapPath(const std::string& requested) {
    int episode = 0, mapLevel = 0; char extra = 0;
    if ((sscanf(requested.c_str(), "E%dL%d%c", &episode, &mapLevel, &extra) == 2 ||
         sscanf(requested.c_str(), "e%dl%d%c", &episode, &mapLevel, &extra) == 2) &&
        episode > 0 && episode <= MAXVOLUMES && mapLevel > 0 && mapLevel <= MAXLEVELS &&
        g_mapInfo[(episode-1)*MAXLEVELS + mapLevel-1].filename)
        return g_mapInfo[(episode-1)*MAXLEVELS + mapLevel-1].filename;
    return requested;
}
int stockMapIndex(const std::string& path)
{
    int index = G_FindLevelByFile(path.c_str());
    if (index >= MAXLEVELS * MAXVOLUMES && !path.empty() && path.front() != '/' && path.front() != '\\')
        index = G_FindLevelByFile(("/" + path).c_str());
    return index;
}
bool load(const std::string& requested, bool reset, int volume = -1, int level = -1, int skill = -1) {
    if (requested.empty() || requested.size() >= BMAX_PATH) { fail("Invalid multiplayer map name"); return false; }
    audio::reset();
    loading = true; loaded = false; loadedMapPath.clear();
    G_CloseDemoWrite(); ud.recstat = ud.m_recstat = 0;
    myconnectindex = screenpeek = 0;
    connecthead = 0; connectpoint2[0] = -1;
    numplayers = ud.multimode = g_mostConcurrentPlayers = 1;
    // Treat the selected cached map as a user map, while preserving server
    // episode/level metadata used by exits and cinematics.
    std::string const path = client() || playback() ? content::resolveMap(requested.c_str()) : mapPath(requested);
    if (client() || playback()) {
        std::string error;
        if (path.empty() || !content::validateMapForLoad(path.c_str(), error)) {
            loading = false;
            fail("Invalid multiplayer map: " + (error.empty() ? requested : error));
            return false;
        }
    }
    int const index = stockMapIndex(path);
    if (index < MAXLEVELS * MAXVOLUMES) {
        volume = index / MAXLEVELS; level = index % MAXLEVELS;
        boardfilename[0] = 0;
    } else {
        volume = 0; level = 7;
        Bstrncpyz(boardfilename, path.c_str(), sizeof(boardfilename));
    }
    ud.m_volume_number = std::max(0, volume);
    ud.m_level_number = std::max(0, level);
    if (skill >= 0) ud.m_player_skill = skill;
    if (server()) rules::applySettings();
    if (reset || !generation || client() || playback())
        G_NewGame(ud.m_volume_number, ud.m_level_number, ud.m_player_skill);
    else { ud.volume_number = ud.m_volume_number; ud.level_number = ud.m_level_number; }
    // A new game may reset the connection list. Map preprocessing uses one
    // local bootstrap player; remaining slots are allocated after load.
    numplayers = ud.multimode = g_mostConcurrentPlayers = 1;
    connecthead = 0; connectpoint2[0] = -1;
    int const result = G_EnterLevel(reset ? MODE_GAME : MODE_EOL, !demoControl.userSeek);
    if (result) {
        loading = false;
        if (pendingError.empty()) fail("Could not load multiplayer map " + requested);
        return false;
    }
    currentMap = server() ? (loadedMapPath.empty() ? path : loadedMapPath) : requested;
    if (server()) {
        if (!provisionPlayers()) { loading = false; return false; }
        for (int p = 0; p < MAXPLAYERS; ++p) if (playing(p)) spawn(p);
        roster();
    }
    loaded = true; loading = false;
    ready2send = 1;
    nextTick = timerGetFractionalTicks();
    return true;
}
bool changeMap(bool allowWithoutHumans = false) {
    std::string map = pendingMap; bool const restart = freshMap;
    mapQueued = false;
    recordMapPending = true;
    if (map.empty()) map = currentMap;
    bots::reset();
    rules::mapChanging(restart);
    if (!load(map, restart)) return false;
    ++generation; clearHistory();
    content::mapChanged(); rules::mapStart();
    for (int p = 0; p < MAXPLAYERS; ++p) if (slots[p].authenticated) {
        if (slots[p].peer) beginJoin(p);
        else { slots[p].ready = true; spawn(p); }
    }
    reconcileBots(allowWithoutHumans);
    roster(); social::tick();
    // Wait until there is a recordable player on the new map before appending
    // its Welcome. Everyone could leave during the map load.
    recordMapPending = dedicated() && automaticRecording && netDemoIsRecording();
    if (!recordMapPending && netDemoIsRecording() && validSlot(recordView)) {
        remember(Welcome, welcome(recordView), true); rememberState();
    }
    OSD_Printf("NET map generation=%u map=%s\n", generation, currentMap.c_str());
    return true;
}
void writeInput(netwire::Writer& out, const Command& cmd) {
    out.u32(cmd.sequence); out.u32(cmd.input.bits);
    out.u16(uint16_t(cmd.input.fvel)); out.u16(uint16_t(cmd.input.svel));
    out.u32(uint32_t(cmd.input.q16avel)); out.u32(uint32_t(cmd.input.q16horz)); out.u8(uint8_t(cmd.input.extbits));
}
Command readInput(netwire::Reader& in) {
    Command cmd; cmd.sequence = in.u32(); cmd.input.bits = in.u32();
    cmd.input.fvel = int16_t(in.u16()); cmd.input.svel = int16_t(in.u16());
    cmd.input.q16avel = int32_t(in.u32()); cmd.input.q16horz = int32_t(in.u32()); cmd.input.extbits = int8_t(in.u8());
    // Bound hostile input before the simulation performs signed arithmetic.
    cmd.input.fvel = std::max<int16_t>(-8192, std::min<int16_t>(8192, cmd.input.fvel));
    cmd.input.svel = std::max<int16_t>(-8192, std::min<int16_t>(8192, cmd.input.svel));
    cmd.input.q16avel = std::max(-F16(1024), std::min(F16(1024), cmd.input.q16avel));
    cmd.input.q16horz = std::max(-F16(256), std::min(F16(256), cmd.input.q16horz));
    cmd.input.bits &= ~(1u << SK_PAUSE);
    cmd.input.extbits &= 0x3f; // Team and disconnect control are server-owned.
    return cmd;
}
void snapshots() {
    if (dedicated()) {
        bool const manualRecording = netDemoIsRecording() && !automaticRecording;
        if (std::none_of(slots.begin(), slots.end(), [manualRecording](const Slot& slot) {
                return slot.authenticated && slot.ready && (slot.peer || manualRecording);
            })) {
            recordView = -1;
            return;
        }
    }
    auto state = std::make_shared<std::vector<uint8_t>>();
    std::string error;
    if (!capture(*state, error)) { fail("Snapshot capture: " + error); return; }
    uint32_t const seq = ++snapshotSequence;
    history[seq % HistorySize] = State{seq, state};
    struct PackedSnapshot {
        const std::vector<uint8_t>* baseline = nullptr;
        bool delta = false;
        std::vector<uint8_t> bytes;
    };
    std::array<PackedSnapshot, MAXPLAYERS> packedSnapshots;
    auto packedEnd = packedSnapshots.begin();
    for (int p = 0; p < MAXPLAYERS; ++p) if (playing(p) && slots[p].peer) {
        auto& slot = slots[p];
        // One outstanding reliable baseline is sufficient: ENet retransmits
        // it. Never accumulate full worlds for a slow/unresponsive peer.
        if (!slot.acknowledged && slot.pendingBaseline) continue;
        auto const* previous = slot.acknowledged ? slot.baselineBytes.get() : nullptr;
        auto packed = std::find_if(packedSnapshots.begin(), packedEnd,
                                   [previous](const PackedSnapshot& entry) { return entry.baseline == previous; });
        if (packed == packedEnd) {
            ++packedEnd;
            packed->baseline = previous;
            if (!netSnapshotPack(*state, previous, packed->bytes, packed->delta, error)) {
                fail("Snapshot compression: " + error);
                return;
            }
        }
        netwire::Writer out;
        out.u32(seq); out.u32(packed->delta ? slot.acknowledged : 0); out.u32(slot.applied);
        out.bytes(packed->bytes.data(), packed->bytes.size());
        if (transmit(slot.peer, Snapshot, out.data, !slot.acknowledged) && !slot.acknowledged) {
            slot.pendingBaseline = seq; slot.baselineBytes = state;
        }
    }
    if (netDemoIsRecording()) {
        if (recordMapPending || !playing(recordView)) {
            recordView = findRecordingView(dedicated() && automaticRecording);
            if (recordView >= 0) {
                bool const rebase = recordMapPending;
                recordMapPending = false;
                remember(Welcome, welcome(recordView), rebase);
                rememberState();
            }
        }
        if (recordView >= 0) rememberSnapshot(history[seq % HistorySize], slots[recordView].applied);
    }
}
void failJoinPassword(bool incorrect)
{
    passwordRetryAddress = remote;
    passwordPromptQueued = true;
    passwordWasIncorrect = incorrect;
    fail(incorrect ? "Incorrect server password" : "Server password required");
}
void process(int sender, const uint8_t* bytes, size_t size, ENetPeer* source = nullptr) {
    if (size < HeaderSize || size > MaxPacketBytes || (client() && !pendingError.empty())) return;
    if (server()) {
        if (!validSlot(sender) || !source || size > 4096) return;
        auto& pending = pendingJoins[sender];
        auto& slot = slots[sender];
        if (source != pending.peer && source != slot.peer) return;
        auto& rate = source == pending.peer ? pending.rate : slot.rate;
        if (!rate.accept(timerGetTicks())) return;
    }
    netwire::Reader head(bytes, size);
    if (head.u32() != Magic) return;
    uint32_t const protocol = head.u32(), map = head.u32(), time = head.u32();
    uint8_t const type = head.u8();
    std::vector<uint8_t> body(bytes + HeaderSize, bytes + size);
    netwire::Reader in(body.data(), body.size());
    bool const handshake = type == Hello || type == Reject || type == Authenticate || type == AuthenticateProof;
    uint32_t const expectedProtocol = playback() ? PacketDemoProtocol : Protocol;
    if (protocol != expectedProtocol && (playback() || !handshake)) return;
    if (server()) {
        auto& slot = slots[sender];
        if (type == Authenticate || type == AuthenticateProof) {
            auto& pending = pendingJoins[sender];
            if (source != pending.peer || pending.authenticationAttempted) return;
            pending.authenticationAttempted = true;
            auto challenge = pending.challenge;
            pending.challenge = {};
            bool const protectedServer = serverPassword[0] != '\0';
            bool const proofSubmitted = type == AuthenticateProof;
            if (protectedServer != proofSubmitted) {
                reject(sender, protectedServer ? "A password proof is required for this server." : "This server does not require a password proof.");
                return;
            }
            uint32_t const version = in.u32();
            std::string const name = in.text(31);
            size_t const transcriptBytes = in.pos;
            netjoin::Proof proof{};
            if (proofSubmitted) in.bytes(proof.data(), proof.size());
            if (!in.end()) { reject(sender, "Invalid authentication packet"); return; }
            if (version != Protocol || protocol != Protocol) { reject(sender, "Network protocol mismatch. Update Rednukem and reconnect."); return; }
            if (proofSubmitted && !challenge.consume(timerGetTicks(), netjoin::Game::Rednukem, serverPassword,
                body.data(), transcriptBytes, proof)) {
                reject(sender, "Incorrect server password");
                return;
            }
            std::string clean = name;
            for (char& c : clean) if (uint8_t(c) < 32 || c == 127) c = ' ';
            if (slot.bot) remove(sender);
            slot.peer = source;
            slot.rate = pending.rate;
            slot.lastInput = timerGetTicks();
            pending = PendingJoin{};
            slot.authenticated = true; slot.joined = timerGetTicks();
            clean = social::normalizeName(sender, clean);
            Bstrncpyz(g_player[sender].user_name, clean.c_str(), sizeof(g_player[sender].user_name));
            rules::playerJoined(sender); social::join(sender);
            beginJoin(sender);
            OSD_Printf("NET authenticated slot=%d name=%s\n", sender, clean.c_str());
            return;
        }
        if (source != slot.peer || !slot.authenticated || map != generation) return;
        if (type == Ready) {
            if (!in.end() || !loaded || !slot.contentPrepared) return;
            if (!slot.ready) {
                bool const firstJoin = !slot.hasJoined;
                slot.hasJoined = true;
                slot.ready = true; spawn(sender); roster();
                OSD_Printf("NET joined slot=%d name=%s\n", sender, g_player[sender].user_name);
                social::ready(sender, firstJoin); rules::playerJoined(sender); audio::ready(sender);
                snapshotRequested = true;
            }
            return;
        }
        if (type == Input) {
            if (!slot.ready) return;
            unsigned count = in.u8();
            if (!count || count > 8) return;
            std::vector<Command> batch;
            for (unsigned i = 0; i < count; ++i) batch.push_back(readInput(in));
            if (!in.end()) return;
            for (auto const& cmd : batch) {
                // Lost input does not stop ENet acknowledgements/snapshots.
                // Accept forward gaps so a long input-only outage can recover;
                // the bounded queue and one command per tick cap simulation.
                if (!netwire::newer(cmd.sequence, slot.applied)) continue;
                if (!slot.commands.empty() && !netwire::newer(cmd.sequence, slot.commands.back().sequence)) continue;
                if (slot.commands.size() == 64) slot.commands.pop_front();
                slot.commands.push_back(cmd);
            }
            slot.lastInput = timerGetTicks(); return;
        }
        if (type == SnapshotAck) {
            uint32_t seq = in.u32();
            if (!in.end()) return;
            if (!seq) {
                if (slot.acknowledged) { slot.acknowledged = 0; slot.pendingBaseline = 0; slot.baselineBytes.reset(); }
            } else if (netwire::newer(seq, slot.acknowledged) &&
                       (history[seq % HistorySize].sequence == seq || slot.pendingBaseline == seq)) {
                slot.acknowledged = seq;
                if (history[seq % HistorySize].sequence == seq) slot.baselineBytes = history[seq % HistorySize].bytes;
                slot.pendingBaseline = 0;
            }
            return;
        }
        if (type >= audio::Event && type <= audio::Baseline) audio::handle(sender, type, body);
        else if (type >= ContentFirst && type < SocialFirst) content::handle(sender, type, body.data(), body.size());
        else if (type >= SocialFirst && type < RulesFirst) social::handle(sender, type, body);
        else if (type >= RulesFirst && type < PresenceFirst) rules::message(sender, type, body.data(), body.size());
        return;
    }
    if (!client() && !playback()) return;
    if (type == Hello) {
        if (!client() || joinAuthSent) return;
        uint32_t const version = in.u32(); std::string const build = in.text(128);
        if (!in.ok) { fail("Invalid server version announcement"); return; }
        if (version != Protocol || protocol != Protocol) {
            fail("Client protocol " + std::to_string(Protocol) + ", server requires " + std::to_string(version) + " (" + build + "). Update " + (version > Protocol ? "Rednukem" : "the server") + " and reconnect."); return;
        }
        uint8_t const authenticationVersion = in.u8();
        uint8_t const requirement = in.u8();
        if (authenticationVersion != JoinAuthenticationVersion || requirement > 1) {
            fail("Update the server to a Rednukem build that supports password challenges.");
            return;
        }
        netjoin::Nonce nonce{};
        bool const passwordRequired = requirement == 1;
        if (passwordRequired) in.bytes(nonce.data(), nonce.size());
        if (!in.end()) { fail("Invalid server authentication announcement"); return; }
        if (passwordRequired && !g_netPassword[0]) { failJoinPassword(false); return; }
        netwire::Writer out; out.u32(Protocol);
        out.text(szPlayerName, 31);
        if (passwordRequired) {
            auto const proof = netjoin::makeProof(netjoin::Game::Rednukem, g_netPassword, nonce, out.data.data(), out.data.size());
            out.bytes(proof.data(), proof.size());
        }
        if (!transmit(g_netClientPeer, passwordRequired ? AuthenticateProof : Authenticate, out.data, true)) {
            fail("Could not send join authentication.");
            return;
        }
        joinAuthSent = true;
        joinAuthRequiresProof = passwordRequired;
        connectPhaseStart = timerGetTicks();
        return;
    }
    if (type == Reject) {
        std::string reason = in.text(1024);
        if (in.end()) {
            if (client() && joinAuthRequiresProof && !haveWelcome && (reason == "Server password required" || reason == "Incorrect server password")) {
                failJoinPassword(reason == "Incorrect server password");
                return;
            }
            fail(reason);
        }
        return;
    }
    if (type == Welcome) {
        if (client() && !joinAuthSent) { fail("Server sent a map announcement before authentication."); return; }
        int const player = in.u8(), maximum = in.u8();
        uint32_t const variant = in.u32(), script = in.u32();
        int const volume = in.u16(), level = in.u16(), skill = in.u16();
        std::string const name = in.text(BMAX_PATH - 1);
        uint32_t const mapCrc = playback() ? in.u32() : 0;
        unsigned const instantHitscan = playback() ? 0 : in.u8();
        if (!in.end() || instantHitscan > 1 || !validSlot(player) || maximum < 1 || maximum > MAXPLAYERS || player >= maximum || volume >= MAXVOLUMES || level >= MAXLEVELS || skill > 4 || name.empty()) { fail("Invalid server map announcement"); return; }
        if (variant != uint32_t(g_gameType)) { fail("Server requires a different Rednukem game edition. Select its matching base game data."); return; }
        if (playback()) {
            if (!haveWelcome && !demoControl.checkpointWelcome
                && (mapCrc != playbackMapCrc || name != playbackFirstMap || player != local)) {
                fail("Packet demo metadata does not match the first map announcement");
                return;
            }
            demoControl.checkpointWelcome = false;
            playbackMapCrc = mapCrc;
        }
        (void)script; // Resource manifest negotiates CON before loading state.
        bool const newMap = generation != map || currentMap != name;
        local = player; capacity = maximum; generation = map; serverTick = time;
        pendingVolume = volume; pendingLevel = level; pendingSkill = skill;
        rules::setInstantHitscan(instantHitscan != 0);
        currentMap = name; haveWelcome = true; loaded = false;
        if (client()) presence::mapChanged();
        welcomeBytes = body; clearHistory();
        recordWelcomePending = netDemoIsRecording(); recordWelcomeRebase = newMap;
        if (playback()) contentReady(-1);
        return;
    }
    if (!haveWelcome || map != generation) return;
    if (type == ReadyHumans) {
        int const count = in.u8();
        if (client() && count <= capacity && in.end()) remoteReadyHumans = count;
        return;
    }
    if (type == Snapshot) {
        if (!loaded) return;
        uint32_t const seq = in.u32(), baseline = in.u32(), applied = in.u32();
        if (!in.ok || !seq || !netwire::newer(seq, lastApplied)) return;
        auto const& base = history[baseline % HistorySize];
        std::vector<uint8_t> packed(body.begin() + in.pos, body.end()), canonical;
        std::string error;
        auto const* previous = baseline && base.sequence == baseline ? base.bytes.get() : nullptr;
        if (!netSnapshotUnpack(packed, previous, canonical, error)) {
            netwire::Writer ack; ack.u32(0); send(-1, SnapshotAck, ack.data); return;
        }
        // The animation owns engine presentation state while it runs. Still
        // validate and acknowledge baselines so reliable hot-join delivery
        // cannot stall until the next map.
        bool const cinematic = rules::cinematicPlaying();
        uint32_t const tickSpan = time - presentationTick;
        double const interval = presentationTime > 0 && tickSpan <= TickRate ? tickSpan * 1000.0 / TickRate : 0;
        bool const interpolatePresentation = interval > 0 && !demoControl.state.seeking;
        bool const smoothAutomap = !cinematic && ud.overhead_on && !ud.scrollmode && screenpeek == local
            && canPredictMovement(local) && !ud.pause_on && g_player[local].ps->on_crane < 0;
        double const snapshotTime = timerGetFractionalTicks();
        auto const previousMapView = smoothAutomap ? predictedAutomapView(snapshotTime) : AutomapView{};
        bool const continuousProjectiles = presentationTime > 0 && tickSpan > 0 && tickSpan <= TickRate + 2;
        if (!cinematic) beginProjectileSnapshot(snapshotTime, continuousProjectiles);
        if (!(cinematic ? validate(canonical, error) : apply(canonical, local, interpolatePresentation, error))) {
            fail("Invalid server snapshot: " + error);
            return;
        }
        if (cinematic) {
            presentationTime = presentationInterval = 0;
        } else {
            presentationInterval = interval;
            presentationTime = timerGetFractionalTicks();
            presentationTick = time;
            if (playback() && demoControl.view >= 0) {
                if (playing(demoControl.view)) {
                    if (screenpeek != demoControl.view) selectDemoView(demoControl.view);
                } else if (!demoControl.state.seeking) {
                    demoControl.view = -1;
                }
            }
        }
        auto& snapshot = history[seq % HistorySize];
        snapshot = State{seq, std::make_shared<const std::vector<uint8_t>>(std::move(canonical))};
        uint32_t const span = time - serverTick;
        if (lastApplied && span && span <= TickRate)
        {
            double const spacing = std::max(1.0, double(span) / (seq - lastApplied));
            snapshotSpacing = snapshotSpacing > 0 ? (7 * snapshotSpacing + spacing) / 8 : spacing;
        }
        lastApplied = seq; serverTick = time;
        while (!localCommands.empty() && !netwire::newer(localCommands.front().sequence, applied)) localCommands.pop_front();
        if (missingWeaponInput && !netwire::newer(discardedInputSequence, applied)) missingWeaponInput = false;
        if (cinematic) {
            clearWeaponPrediction();
            clearProjectilePresentation();
        }
        else
        {
            updateProjectileSnapshot(local, inputSequence, applied, tickSpan, snapshotTime);
            resetWeaponPrediction(inputSequence, applied);
            for (auto const& cmd : localCommands)
            {
                predict(cmd.input, true);
                if (!missingWeaponInput) predictWeapon(cmd.input, cmd.sequence, true);
            }
            finishProjectileReplay(snapshotTime);
            if (smoothAutomap) reconcileAutomapView(previousMapView, snapshotTime);
        }
        netwire::Writer ack; ack.u32(seq); send(-1, SnapshotAck, ack.data);
        social::snapshot(seq, unsigned(localCommands.size()));
        if (!cinematic) audio::snapshot();
        if (netDemoIsRecording()) rememberSnapshot(snapshot, applied);
        if (seq == 1 || !(seq % 300))
            VLOG_F(LOG_DEBUG, "NET snapshot tick=%u sequence=%u hash=%08x local=%d", time, seq, netSnapshotHash(*snapshot.bytes), local);
        return;
    }
    bool accepted = false;
    if (loaded && type >= audio::Event && type <= audio::Baseline) accepted = audio::handle(-1, type, body);
    else if (type >= ContentFirst && type < SocialFirst) content::handle(-1, type, body.data(), body.size());
    else if (type >= SocialFirst && type < RulesFirst) accepted = social::handle(-1, type, body);
    else if (type >= RulesFirst && type < PresenceFirst) { rules::message(-1, type, body.data(), body.size()); accepted = true; }
    else if (type >= PresenceFirst) presence::handle(-1, type, body.data(), body.size());
    if (accepted) remember(type, body);
}
void finishRecording()
{
    bool const wasRecording = netDemoIsRecording() || (dedicated() && automaticRecording);
    netDemoStopRecording();
    automaticRecording = false;
    recordMapPending = false;
    if (wasRecording && !netDemoLastError().empty())
        OSD_Printf("NET recording error: %s\n", netDemoLastError().c_str());
    else
        OSD_Printf("NET recording stopped\n");
}
void remove(int p) {
    if (!validSlot(p)) return;
    bool const wasAuthenticated = slots[p].authenticated;
    bool const wasBot = slots[p].bot;
    if (wasAuthenticated) rules::playerLeft(p);
    bots::clearSlot(p);
    slots[p] = Slot{};
    // A replacement in the same slot needs a fresh recording viewpoint.
    if (dedicated() && recordView == p) recordView = -1;
    if (loaded) {
        if (minimumPlayers && wasAuthenticated) clearPlayerWeapons(g_player[p].ps->i);
        hidePlayer(p);
        if (wasBot) resetSlotPlayer(p);
    }
    if (wasAuthenticated) social::leave(p, !wasBot);
    roster();
}

void addBot(int p) {
    auto& slot = slots[p];
    slot.authenticated = true;
    slot.joined = timerGetTicks();
    slot.bot = true;
    resetSlotPlayer(p);
    auto& player = g_player[p];
    auto const name = social::normalizeName(p, "[BOT] Duke " + std::to_string(p + 1));
    Bstrncpyz(player.user_name, name.c_str(), sizeof(player.user_name));
    rules::playerJoined(p);
    social::join(p);
    slot.ready = true;
    spawn(p);
    roster();
}

void reconcileBots(bool allowWithoutHumans) {
    if (!minimumPlayers || !loaded) return;
    int count = 0, participants = 0, newcomers = 0;
    for (auto const& slot : slots) {
        if (slot.bot) ++count;
        else if (slot.authenticated) {
            // Count established humans while they load the next map.
            if (slot.ready || slot.hasJoined) ++participants;
            else ++newcomers;
        }
    }
    int const target = dedicated() && !allowWithoutHumans && participants == 0
        ? 0 : std::min(std::max(0, minimumPlayers - participants), capacity - participants - newcomers);
    if (count == target) return;
    for (int p = capacity - 1; p >= 0 && count != target; --p) {
        if (count > target && slots[p].bot) { remove(p); --count; }
        else if (count < target && !slots[p].authenticated) { addBot(p); ++count; }
    }
    snapshotRequested = true;
}

#ifdef NETBOT_BENCHMARK
bool benchmarkUserMap = false;
int benchmarkCoopBots = 0;
bool benchmarkEpisode = false;

[[noreturn]] void botBenchmarkError(const char* reason)
{
    std::fprintf(stderr, "Duke bot benchmark failed: %s\n", reason);
    Bexit(EXIT_FAILURE);
}

struct BenchmarkFrags
{
    explicit BenchmarkFrags(const DukePlayer_t& player)
        : previousKills(player.frag), previousSelfFrags(player.fraggedself) {}

    void update(const DukePlayer_t& player)
    {
        kills += uint8_t(player.frag - previousKills);
        selfFrags += uint8_t(player.fraggedself - previousSelfFrags);
        previousKills = player.frag;
        previousSelfFrags = player.fraggedself;
    }

    uint64_t kills = 0, selfFrags = 0;
    uint8_t previousKills, previousSelfFrags;
};

void traceBotBenchmark(int baselineSlot, const std::array<BenchmarkFrags, 2>& frags)
{
    for (int p = 0; p < 2; ++p) {
        auto const& player = *g_player[p].ps;
        int const weapon = player.curr_weapon;
        int const ammo = unsigned(weapon) < MAX_WEAPONS ? player.ammo_amount[weapon] : 0;
        std::printf("BOT_BENCHMARK_TRACE game=rednukem tick=%" PRIu32 " slot=%d role=%s "
                    "x=%d y=%d z=%d sector=%d health=%d weapon=%d ammo=%d score=%" PRId32
                    " kills=%" PRIu64 " self_frags=%" PRIu64 " bombs=%d"
                    " pistol=%d bullets=%d shotgun=%d grow=%d armor=%d medkit=%d\n",
                    serverTick, p, p == baselineSlot ? "baseline" : "candidate", player.pos.x,
                    player.pos.y, player.pos.z, player.cursectnum, sprite[player.i].extra, weapon, ammo,
                    rules::score(p), frags[p].kills, frags[p].selfFrags, player.ammo_amount[HANDBOMB_WEAPON],
                    player.ammo_amount[PISTOL_WEAPON], player.ammo_amount[CHAINGUN_WEAPON],
                    player.ammo_amount[SHOTGUN_WEAPON], player.ammo_amount[GROW_WEAPON],
                    player.inv_amount[GET_SHIELD], player.inv_amount[GET_FIRSTAID]);
    }
}

// Keep the normal server clock across maps but apply the simulation limit
// independently to each level. A solo run has one bot and one idle human.
[[noreturn]] void runCoopBenchmark()
{
    auto const& options = netbotbenchmark::options();
    uint32_t interval = 0;
    if (auto const* text = std::getenv("NETBOT_COOP_TRACE"))
        if (!netbotbenchmark::number(text, interval)) botBenchmarkError("invalid co-op trace interval");
    uint32_t const mask = (1u << benchmarkCoopBots) - 1;
    int const volume = ud.volume_number;
    std::array<bool, MAXLEVELS> played{};
    for (;;) {
        if (!rules::coop() || !inGame() || ud.player_skill != 3 || ud.monsters_off)
            botBenchmarkError("expected an active skill-3 co-op map with monsters");
        if (ud.volume_number != volume || unsigned(ud.level_number) >= MAXLEVELS || played[ud.level_number])
            botBenchmarkError("unexpected level transition before episode completion");
        played[ud.level_number] = true;
        for (int p = 0; p < capacity; ++p)
            if (!playing(p) || bot(p) != (p < benchmarkCoopBots))
                botBenchmarkError("unexpected co-op roster");

        std::string const arena = currentMap.substr(currentMap.find_last_of("/\\") + 1);
        std::printf("BOT_COOP_START map=%s map_crc=%08" PRIx32 " seed=%" PRIu32
                    " players=%d bots=%d skill=%d ticks=%d lives=%d sectors=%d enemies=%d\n",
                    arena.c_str(), loadedMapCrc, options.seed, capacity, benchmarkCoopBots, ud.player_skill,
                    options.ticks, rules::lives(0), numsectors, g_player[0].ps->max_actors_killed);
        std::vector<uint8_t> visited(numsectors);
        int coverage = 0, keys = 0;
        uint32_t const start = serverTick;
        auto sample = [&](bool trace) {
            for (int p = 0; p < capacity; ++p) {
                auto const& player = *g_player[p].ps;
                int const sectorNum = player.cursectnum;
                if (unsigned(sectorNum) < visited.size() && !visited[sectorNum]) {
                    visited[sectorNum] = 1;
                    ++coverage;
                }
                keys |= player.got_access;
                if (!trace) continue;
                int const weapon = player.curr_weapon;
                std::printf("BOT_COOP_TRACE map=%s tick=%" PRIu32 " slot=%d x=%d y=%d z=%d sector=%d"
                            " health=%d lives=%d down=%d out=%d keys=%d access=%d fist=%d exit=%d"
                            " weapon=%d ammo=%d kills=%d secrets=%d\n",
                            arena.c_str(), serverTick - start, p, player.pos.x, player.pos.y, player.pos.z, sectorNum,
                            sprite[player.i].extra, rules::lives(p), rules::downed(p), rules::spectating(p),
                            player.got_access, player.access_incs, player.fist_incs, player.timebeforeexit,
                            weapon, unsigned(weapon) < MAX_WEAPONS ? player.ammo_amount[weapon] : 0,
                            player.actors_killed, player.secret_rooms);
            }
        };
        sample(interval != 0);
        bool won = false, lost = false;
        for (int step = 0; step < options.ticks && !won && !lost; ++step) {
            ++serverTick;
            totalclock += TICSPERFRAME;
            if (!rules::frozen()) {
                bots::update(serverTick, mask);
                auto& commands = inputfifo[movefifoplc & (MOVEFIFOSIZ - 1)];
                for (int p = 0; p < capacity; ++p)
                    commands[p] = bot(p) ? bots::input(p) : input_t{};
                ud.pause_on = 0;
                G_DoMoveThings();
            }
            // There is nobody to watch the cutscene which some levels start with.
            rules::cutsceneSkip();
            rules::tick();
            ototalclock = totalclock;
            if (!pendingError.empty()) botBenchmarkError(pendingError.c_str());
            // Only MODE_EOL signals a completed level. With no time or
            // frag limit an unsolicited intermission means team elimination.
            int const mode = g_player[myconnectindex].ps->gm;
            won = (mode & MODE_EOL) != 0;
            lost = (mode & MODE_RESTART) || rules::intermission()
                || (benchmarkCoopBots == 1 && rules::spectating(0));
            sample(interval && ((serverTick - start) % interval == 0 || step == options.ticks - 1 || won || lost));
        }
        bool const finale = won && ud.eog && !ud.from_bonus;
        std::printf("BOT_COOP_RESULT map=%s ticks=%" PRIu32 " outcome=%s eog=%d keys=%d visited=%d\n",
                    arena.c_str(), serverTick - start, won ? "win" : lost ? "loss" : "timeout", finale, keys, coverage);
        if (!benchmarkEpisode || !won || finale) break;

        // Follow the same intermission, secret exits and inventory transfer
        // as a dedicated server. No human needs to connect between maps.
        rules::levelEnded(true);
        for (int p = 0; p < MAXPLAYERS; ++p) g_player[p].ps->gm &= ~(MODE_EOL | MODE_RESTART);
        while (rules::intermission()) {
            ++serverTick;
            rules::tick();
        }
        if (!mapQueued || freshMap) botBenchmarkError("co-op exit did not queue the next level");
        if (!changeMap(/*allowWithoutHumans=*/true)) botBenchmarkError(pendingError.c_str());
    }
    bots::stop();
    G_GameExit(" ");
}

[[noreturn]] void runBotBenchmark()
{
    if (!supportedGame() || !DUKE || RR)
        botBenchmarkError("Duke Nukem 3D game data is required");

    auto const& options = netbotbenchmark::options();
    std::string const arena = options.arena.empty() ? "E1L7.MAP" : options.arena + ".MAP";
    std::string const path = benchmarkUserMap ? "maps/" + arena : arena;
    if (benchmarkUserMap) {
        std::string error;
        if (!content::validateMapForLoad(path.c_str(), error))
            botBenchmarkError(error.c_str());
    } else if (stockMapIndex(arena) >= MAXLEVELS * MAXVOLUMES) {
        botBenchmarkError("requested stock map was not found");
    }
    rules::HostSettings settings;
    if (benchmarkCoopBots) {
        settings.mode = 0;
        settings.difficulty = 3;
    } else settings.mode = 1; // Deathmatch.
    rules::setHostSettings(settings);

    // The engine consults g_netServer while loading and simulating
    // multiplayer maps. This host has no bound address or serviced peers.
    g_netServer = enet_host_create(nullptr, 1, 3, 0, 0);
    if (!g_netServer) botBenchmarkError("could not initialize the multiplayer host");
    running = true;
    minimumPlayers = capacity = std::max(2, benchmarkCoopBots);
    bots::reset();
    baselinebots::reset();
    if (!load(path, true))
        botBenchmarkError(pendingError.c_str());
    // Level setup resets the engine RNG. Seed the spawn and match draws here.
    randomseed = static_cast<int32_t>(options.seed);
    wrandomseed = options.seed;
    std::srand(options.seed);
    ++generation;
    rules::mapStart();
    if (benchmarkCoopBots == 1) {
        // Use an ordinary player body and life rules. Never give this slot
        // a bot controller, including on subsequent maps.
        auto& idle = slots[1];
        idle.authenticated = idle.hasJoined = true;
        resetSlotPlayer(1);
        Bstrncpyz(g_player[1].user_name, "Idle", sizeof(g_player[1].user_name));
        rules::playerJoined(1);
        idle.ready = true;
        spawn(1);
        roster();
    }
    reconcileBots(/*allowWithoutHumans=*/true);
    totalclock = ototalclock = lockclock = 0;
    if (benchmarkCoopBots) runCoopBenchmark();
    if (numplayers != 2 || !bot(0) || !bot(1))
        botBenchmarkError("could not spawn both bots");

    int const baselineSlot = options.baselineSlot;
    int const candidateSlot = 1 - baselineSlot;
    auto const baselineMask = 1u << baselineSlot;
    auto const candidateMask = 1u << candidateSlot;
    char const* trace = std::getenv("NETBOT_BENCHMARK_TRACE");
    bool const tracing = trace && *trace;
    std::array<BenchmarkFrags, 2> frags{{ BenchmarkFrags(*g_player[0].ps), BenchmarkFrags(*g_player[1].ps) }};
    std::printf("BOT_BENCHMARK_START game=rednukem map=%s map_crc=%08" PRIx32 " seed=%" PRIu32
                " baseline_slot=%d ticks=%d\n", arena.c_str(), loadedMapCrc, options.seed, baselineSlot, options.ticks);
    if (tracing) traceBotBenchmark(baselineSlot, frags);

    for (int step = 0; step < options.ticks; ++step) {
        ++serverTick;
        totalclock += TICSPERFRAME;
        baselinebots::update(serverTick, baselineMask);
        bots::update(serverTick, candidateMask);
        auto& commands = inputfifo[movefifoplc & (MOVEFIFOSIZ - 1)];
        commands[baselineSlot] = baselinebots::input(baselineSlot);
        commands[candidateSlot] = bots::input(candidateSlot);
        ud.pause_on = 0;
        G_DoMoveThings();
        rules::tick();
        for (int p = 0; p < 2; ++p) frags[p].update(*g_player[p].ps);
        ototalclock = totalclock;
        if (!pendingError.empty()) botBenchmarkError(pendingError.c_str());
        if (tracing && (serverTick % (5 * TickRate) == 0 || step == options.ticks - 1))
            traceBotBenchmark(baselineSlot, frags);
    }

    std::printf("BOT_BENCHMARK_RESULT game=rednukem map=%s seed=%" PRIu32 " baseline_slot=%d"
                " ticks=%" PRIu32 " baseline=%" PRId32 " candidate=%" PRId32
                " baseline_kills=%" PRIu64 " candidate_kills=%" PRIu64
                " baseline_self_frags=%" PRIu64 " candidate_self_frags=%" PRIu64 "\n",
                arena.c_str(), options.seed, baselineSlot, serverTick, rules::score(baselineSlot), rules::score(candidateSlot),
                frags[baselineSlot].kills, frags[candidateSlot].kills, frags[baselineSlot].selfFrags, frags[candidateSlot].selfFrags);
    baselinebots::stop();
    G_GameExit(" ");
}
#endif

netmaster::ServerInfo masterServerInfo()
{
    netmaster::ServerInfo info;
    info.name = serverName;
    info.mode = rules::coop() ? "Co-op" : rules::teams() ? "Teams" : "Deathmatch";
    const size_t slash = currentMap.find_last_of("/\\");
    info.map = slash == std::string::npos ? currentMap : currentMap.substr(slash + 1);
    info.players = humanPlayers();
    info.maxPlayers = capacity;
    info.passworded = serverPassword[0] != '\0';
    return info;
}
std::string rconStatus()
{
    auto const info = masterServerInfo();
    auto const bots = std::count_if(slots.begin(), slots.end(), [](const Slot& slot) { return slot.bot; });
    std::ostringstream result;
    result << "OK status\nmap=" << currentMap << " mode=" << (rules::coop() ? "coop" : rules::teams() ? "teams" : "deathmatch")
           << " players=" << info.players + bots << " maxplayers=" << capacity << " minplayers=" << minimumPlayers << " bots=" << bots;
    for (int p = 0; p < capacity; ++p)
        if (connected(p)) result << "\nslot=" << p << " name=" << std::quoted(g_player[p].user_name) << " bot=" << bot(p);
    return result.str();
}
std::string rconKick(const std::string& target)
{
    if (target.empty() || target.find_first_not_of("0123456789") != std::string::npos)
        return "Error: Usage: kick <slot>";
    auto const slot = std::strtoul(target.c_str(), nullptr, 10);
    if (slot >= unsigned(capacity) || !connected(int(slot)) || !slots[slot].peer)
        return "Error: No connected player in that slot.";
    reject(int(slot), "Kicked by the server operator.");
    return "OK kicked slot=" + std::to_string(slot);
}
std::string executeRcon(const std::vector<std::string>& arguments)
{
    if (!server() || !dedicated()) return "Error: RCON requires a running dedicated server.";
    if (arguments.empty()) return "Error: Enter an RCON command.";
    std::string const &action = arguments[0];
    if (action == "status")
        return arguments.size() == 1 ? rconStatus() : "Error: Usage: status";
    if (action == "kick")
        return arguments.size() == 2 ? rconKick(arguments[1]) : "Error: Usage: kick <slot>";

    if (action != "map" && action != "next" && action != "restart" && action != "shuffle")
        return "Error: Unknown RCON command. Available commands are status, kick, map, next, restart, and shuffle.";
    if (action == "map" ? arguments.size() != 2 : arguments.size() != 1)
        return "Error: Usage: " + action + (action == "map" ? " <map>" : "");
    if (!inGame() || mapQueued) return "Error: The server is changing maps.";

    if (action == "map")
    {
        if (!rules::validMap(arguments[1], false)) return "Error: Map is not available.";
        queueMap(arguments[1]);
    }
    else if (action == "next") rules::nextMap();
    else if (action == "restart") queueMap(mapName(), true);
    else
    {
        if (!rules::teams()) return "Error: Shuffle requires a team game.";
        social::shuffle();
        return "OK shuffle map=" + currentMap;
    }
    return "OK " + action + " map=" + pendingMap;
}
bool rconServerAddress(ENetAddress& address)
{
    if (!client() || !g_netClientPeer || g_netClientPeer->state != ENET_PEER_STATE_CONNECTED) return false;
    address = g_netClientPeer->address;
    return true;
}
int ENET_CALLBACK masterIntercept(ENetHost* host, void*)
{
    int const rconResult = dedicated() ? netrcon::intercept(host) : 0;
    if (rconResult) return rconResult;
    return masterReporter.intercept(host, masterServerInfo);
}
enum class ServerBinding { Bound, HostCreationFailed, BindFailed };

ServerBinding bindServer(int players, uint16_t port) {
    ENetAddress address{}; address.host = ENET_HOST_ANY; address.port = port;
    // Keep one transport slot available to explain a full gameplay roster.
    g_netServer = enet_host_create(nullptr, players + 1, 3, 0, 0);
    if (!g_netServer) return ServerBinding::HostCreationFailed;
    if (enet_socket_bind(g_netServer->socket, &address) < 0) {
        enet_host_destroy(g_netServer);
        g_netServer = nullptr;
        return ServerBinding::BindFailed;
    }
    if (enet_socket_get_address(g_netServer->socket, &g_netServer->address) < 0)
        g_netServer->address = address;
    g_netServer->packetCopies = packetCopies;
    g_netServer->maximumPacketSize = MaxPacketBytes;
    g_netServer->maximumWaitingData = 2 * MaxPacketBytes;
#ifdef USE_WEBNET
    if (!enet_webnet_attach(g_netServer))
        OSD_Printf("Browser networking is unavailable on UDP port %u.\n", g_netServer->address.port);
#endif
    // Presence can wrap this callback once it attaches STUN to the same socket.
    enet_host_set_intercept(g_netServer, masterIntercept);
    capacity = players;
    minimumPlayers = std::min(minimumPlayers, capacity);
    g_networkMode = NET_SERVER;
    running = true; local = 0;
    lastError.clear(); remote.clear();
    received = sent = 0;
    return ServerBinding::Bound;
}
bool enterServerMap(const std::string& map) {
    if (!dedicated()) {
        slots[0].authenticated = slots[0].ready = true; slots[0].joined = timerGetTicks();
        std::string name = social::normalizeName(0, szPlayerName);
        Bstrncpyz(g_player[0].user_name, name.c_str(), sizeof(g_player[0].user_name));
        social::join(0);
    }
    queueMap(map, true);
    if (!changeMap() || !server()) return false;
#ifdef USE_WEBNET
    enet_webnet_set_running(g_netServer, true);
#endif
#ifdef __EMSCRIPTEN__
    browserBridgeManagesGameSpy = browserNetBridgeManagesGameSpy(g_netServer->socket);
    browserLastHostStatus = timerGetTicks() - kBrowserNetHostStatusInterval;
    if (!browserBridgeManagesGameSpy)
#endif
    {
        std::string const masterError = masterReporter.start(g_netServer, CONFIG_MasterRegistration(), CONFIG_MasterServers());
        if (!masterError.empty())
            OSD_Printf("NET master registration disabled (%s)\n", masterError.c_str());
    }
    OSD_Printf("NET server role=%s port=%u capacity=%d protocol=%u minplayers=%d\n",
        dedicated() ? "dedicated" : "listen", g_netServer->address.port, capacity, Protocol, minimumPlayers);
    return true;
}
void beginConnect() {
    std::string target = pendingConnect; pendingConnect.clear();
    disconnect();
    if (!supportedGame()) { fail("Authoritative multiplayer requires Duke Nukem 3D or Redneck Rampage game data."); return; }
    remote = target;
    uri::Endpoint dest; std::string error;
    if (!uri::parse(target.find("://") == std::string::npos ? "rednukem://" + target : target, dest, error)) { fail(error); return; }
    if (target.find("://") == std::string::npos &&
        (target.find(':') == std::string::npos || (!target.empty() && target.back() == ']')))
        dest.port = g_netPort;
    remote = uri::address(dest);
    ENetAddress address{};
    if (enet_address_set_host(&address, &dest.host[0]) < 0) { fail("Cannot resolve server " + dest.host); return; }
    address.port = dest.port;
    g_netClient = enet_host_create(nullptr, 1, 3, 0, 0);
    if (!g_netClient) { fail("Could not create client UDP socket"); return; }
    g_netClient->packetCopies = packetCopies;
    g_netClient->maximumPacketSize = MaxPacketBytes;
    g_netClient->maximumWaitingData = 2 * MaxPacketBytes;
    g_netClientPeer = enet_host_connect(g_netClient, &address, 3, ClientConnectData);
    if (!g_netClientPeer) { disconnect("Could not connect to server"); return; }
    enet_peer_timeout(g_netClientPeer, 16, 10000, 30000);
    running = true; g_networkMode = NET_CLIENT;
    connectPhaseStart = timerGetTicks(); transportConnected = false;
    loaded = false; lastError.clear(); nextTick = timerGetFractionalTicks();
    OSD_Printf("NET connecting %s\n", target.c_str());
}
void console() {
    if (!dedicated()) return;
    static std::string line;
#ifndef _WIN32
    static bool set = false;
    if (!set) { int flags = fcntl(STDIN_FILENO, F_GETFL); if (flags >= 0) fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK); set = true; }
    char bytes[1024]; ssize_t size;
    while ((size = read(STDIN_FILENO, bytes, sizeof(bytes))) > 0) for (ssize_t i = 0; i < size; ++i) {
        if (bytes[i] == '\n') { if (!line.empty()) OSD_Dispatch(line.c_str()); line.clear(); }
        else if (bytes[i] != '\r' && line.size() < 4096) line.push_back(bytes[i]);
    }
#else
    DWORD available = 0, count = 0; HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD const kind = GetFileType(input);
    if (kind == FILE_TYPE_CHAR && GetNumberOfConsoleInputEvents(input, &available) && available) {
        INPUT_RECORD events[64];
        if (ReadConsoleInputA(input, events, std::min<DWORD>(available, 64), &count))
            for (DWORD i = 0; i < count; ++i) {
                if (events[i].EventType != KEY_EVENT || !events[i].Event.KeyEvent.bKeyDown) continue;
                char const ch = events[i].Event.KeyEvent.uChar.AsciiChar;
                if (ch == '\r') { if (!line.empty()) OSD_Dispatch(line.c_str()); line.clear(); }
                else if (ch == '\b') { if (!line.empty()) line.pop_back(); }
                else if (ch >= 32 && ch != 127 && line.size() < 4096) line.push_back(ch);
            }
    } else if (kind == FILE_TYPE_PIPE && PeekNamedPipe(input, nullptr, 0, nullptr, &available, nullptr)) {
        char bytes[1024];
        if (available && ReadFile(input, bytes, std::min<DWORD>(available, sizeof(bytes)), &count, nullptr))
            for (DWORD i = 0; i < count; ++i) {
                if (bytes[i] == '\n') { if (!line.empty()) OSD_Dispatch(line.c_str()); line.clear(); }
                else if (bytes[i] != '\r' && line.size() < 4096) line.push_back(bytes[i]);
            }
    }
#endif
}
int command(osdcmdptr_t p) {
    char const* const name = p->name;
    if (!Bstrcasecmp(name, "net_status")) status();
    else if (!Bstrcasecmp(name, "net_disconnect")) disconnect();
    else if (!Bstrcasecmp(name, "net_stoprecord")) stopRecord();
    else if (!Bstrcasecmp(name, "net_record") && p->numparms == 1) record(p->parms[0]);
    else if (!Bstrcasecmp(name, "net_playback") && p->numparms == 1) play(p->parms[0]);
    else return OSDCMD_SHOWHELP;
    return OSDCMD_OK;
}

int serverNameCommand(osdcmdptr_t p)
{
    if (p->numparms > 1)
        return OSDCMD_SHOWHELP;
    if (dedicated() || (active() && !server()))
    {
        OSD_Printf("servername is available to listen hosts.\n");
        return OSDCMD_OK;
    }
    if (p->numparms == 1)
    {
        std::string const name = p->parms[0];
        auto const error = netmaster::serverNameError(name);
        if (!error.empty())
        {
            OSD_Printf("servername: %s\n", error.c_str());
            return OSDCMD_OK;
        }
        if (serverName != name)
        {
            serverName = name;
            if (server()) masterReporter.requestHeartbeat();
        }
    }
    if (serverName.empty()) OSD_Printf("Server name defaults to the IP address and port.\n");
    else OSD_Printf("Server name: %s\n", serverName.c_str());
    return OSDCMD_OK;
}
}

bool active() { return running || isPlayback; }
bool server() { return running && g_netServer != nullptr; }
bool client() { return running && g_netClient != nullptr; }
bool dedicated() { return isDedicated; }
bool playback() { return isPlayback; }
bool inGame() { return loaded && !loading && (server() || lastApplied); }
int snapshotInterpolationFraction() {
    if (demoControl.state.active && (demoControl.state.paused || demoControl.state.seeking)) return 65536;
    if (presentationInterval <= 0) return 65536;
    auto const elapsed = (timerGetFractionalTicks() - presentationTime) * demoControl.state.speed;
    return int(65536 * clamp(elapsed / presentationInterval, 0.0, 1.0));
}
int expectedSnapshotIntervalMs() {
    // Fractional rates alternate between tick intervals. Allow the longer gap.
    unsigned const ticks = snapshotSpacing > 0 ? unsigned(std::ceil(snapshotSpacing - 0.01)) : 2;
    return int((ticks * 1000 + TickRate - 1) / TickRate);
}
int movingSpriteInterpolationFraction() {
    if (!client() || presentationInterval <= 0) return snapshotInterpolationFraction();
    auto const elapsed = timerGetFractionalTicks() - presentationTime;
    return int(65536 * clamp(elapsed / expectedSnapshotIntervalMs(), 0.0, 1.0));
}
uint32_t tick() { return serverTick; }
uint32_t mapSerial() { return generation; }
int localPlayer() { return dedicated() ? -1 : local; }
int maxPlayers() { return capacity; }
bool connected(int p) { return validSlot(p) && (server() ? slots[p].authenticated : g_player[p].playerquitflag != 0); }
bool playing(int p) { return validSlot(p) && (server() ? slots[p].authenticated && slots[p].ready : g_player[p].playerquitflag != 0); }
bool bot(int p) { return server() && validSlot(p) && slots[p].bot; }
uint32_t appliedInputSequence(int p) { return server() && validSlot(p) ? slots[p].applied : 0; }
uint32_t connectedSince(int p) { return validSlot(p) ? slots[p].joined : 0; }
uint32_t ping(int p) { return server() ? (validSlot(p) && slots[p].peer ? slots[p].peer->roundTripTime : 0) : (g_netClientPeer ? g_netClientPeer->roundTripTime : 0); }
std::string address(int p) {
    char value[128] = {};
    ENetPeer* target = peer(p);
    if (target) enet_address_get_host_ip(&target->address, value, sizeof(value));
    return value;
}
std::string endpoint() { return remote; }
ENetHost* host() { return g_netServer ? g_netServer : g_netClient; }
ENetPeer* peer(int p) { return server() ? (validSlot(p) ? slots[p].peer : nullptr) : g_netClientPeer; }
std::string mapName() { return currentMap; }
bool mapLoaded(const char* path, uint32_t crc) {
    if (!loading) return true;
    if (playback() && crc != playbackMapCrc) {
        char checksums[64];
        Bsnprintf(checksums, sizeof(checksums), " (expected %08" PRIx32 ", got %08" PRIx32 ")", playbackMapCrc, crc);
        fail("Packet demo map CRC mismatch for " + std::string(path) + checksums);
        return false;
    }
    if (server()) loadedMapPath = path;
    loadedMapCrc = crc;
    return true;
}
void setDedicated(bool value) { isDedicated = value; }
void setMaxPlayers(int value) { capacity = std::max(1, std::min(MAXPLAYERS, value)); }
void send(int p, uint8_t type, const std::vector<uint8_t>& data, bool reliable, bool includeInAutoServerDemo) {
    if (server()) {
        if (p < 0) { broadcast(type, data, reliable); return; }
        if (validSlot(p) && slots[p].authenticated) {
            transmit(slots[p].peer, type, data, reliable);
            if (p == recordView && (includeInAutoServerDemo || !(dedicated() && automaticRecording))) remember(type, data);
        }
    } else if (client()) transmit(g_netClientPeer, type, data, reliable);
}
void sendUnrecorded(int p, uint8_t type, const std::vector<uint8_t>& data) {
    if (server() && validSlot(p) && slots[p].authenticated)
        transmit(slots[p].peer, type, data, true);
}
void broadcast(uint8_t type, const std::vector<uint8_t>& data, bool reliable) {
    if (!server()) { send(-1, type, data, reliable); return; }
    for (auto const& slot : slots) if (slot.authenticated && slot.peer) transmit(slot.peer, type, data, reliable);
    remember(type, data);
}
void fail(const std::string& reason) { pendingError = reason; }
void reject(int p, const std::string& reason) {
    if (!validSlot(p)) return;
    auto& pending = pendingJoins[p];
    ENetPeer* const target = slots[p].peer ? slots[p].peer : pending.peer;
    if (!target) return;
    if (target == pending.peer) {
        pending.authenticationAttempted = true;
        pending.challenge = {};
    }
    netwire::Writer out; out.text(reason, 1024);
    transmit(target, Reject, out.data, true);
    enet_peer_disconnect_later(target, 1);
}
void cancelPasswordPrompt() { passwordRetryAddress.clear(); passwordPromptQueued = false; }
bool passwordRetryPending() { return !passwordRetryAddress.empty(); }
void retryPassword() { std::string target = passwordRetryAddress; cancelPasswordPrompt(); if (!target.empty()) connect(target); }
void connect(const std::string& target) {
    // Keep the handoff's server and password while startup scripts run after an addon restart.
    if (!initialized && content::restartActive()) return;
    cancelPasswordPrompt();
    pendingConnect = target;
}
void setPassword(const char* password) {
    if (!initialized && content::restartActive()) return;
    char* const destination = server() ? serverPassword : g_netPassword;
    Bmemset(destination, 0, sizeof(g_netPassword));
    Bstrncpyz(destination, password, sizeof(g_netPassword));
}
bool canHost() { return supportedGame(); }
bool startListen(const std::string& map, int players, int minimum, int port, const char* password,
                 const rules::HostSettings& settings, std::string& error) {
    error.clear();
    if (!canHost()) { error = "Multiplayer is unavailable for this game."; return false; }
    if (!initialized || active() || host() || dedicated() || numplayers > 1 || ud.multimode > 1 ||
        !pendingConnect.empty() || !pendingError.empty()) {
        error = "Another network session is active.";
        return false;
    }
    if (players < 1 || players > MAXPLAYERS) { error = "Invalid player limit."; return false; }
    if (port < 1 || port > 65535) { error = "Invalid UDP port."; return false; }
    std::string const sessionPassword = password ? password : "";
    if (sessionPassword.size() >= sizeof(g_netPassword) ||
        std::any_of(sessionPassword.begin(), sessionPassword.end(), [](unsigned char ch) { return ch < 32 || ch == 127; })) {
        error = "Invalid server password.";
        return false;
    }
    if (map.empty() || map.size() >= BMAX_PATH || map.find('\0') != std::string::npos) {
        error = "Invalid map name.";
        return false;
    }
    std::string const path = mapPath(map);
    if (VOLUMEONE && path == map) { error = "Select a shareware episode map."; return false; }
    auto const mapFile = kopen4load(path.c_str(), VOLUMEONE);
    if (mapFile == buildvfs_kfd_invalid) { error = "Map not found."; return false; }
    kclose(mapFile);

    int const previousCapacity = capacity;
    if (bindServer(players, uint16_t(port)) != ServerBinding::Bound) { error = ListenPortBindError; return false; }
    minimumPlayers = DUKE ? std::max(0, std::min(minimum, capacity)) : 0;
    cancelPasswordPrompt();
    setPassword(sessionPassword.c_str());
    rules::setHostSettings(settings);
    if (enterServerMap(map)) return true;

    std::string reason;
    reason.swap(pendingError);
    disconnect(reason);
    capacity = previousCapacity;
    G_BackToMenu();
    error = "Could not load the map.";
    return false;
}
void queueMap(const std::string& map, bool restart) {
    if (!server()) { OSD_Printf("Only the server operator can change maps. Use callvote.\n"); return; }
    pendingMap = map; freshMap = restart; mapQueued = true;
}
void contentReady(int p) {
    if (server()) { if (validSlot(p)) slots[p].contentPrepared = true; return; }
    if (!haveWelcome || (loaded && !loading)) return;
    if (rules::cinematicPlaying()) { contentLoadPending = true; return; }
    contentLoadPending = false;
    std::string name = currentMap;
    bool const demoMenu = demoControl.state.active && demoToolMenu();
    if (load(name, true, pendingVolume, pendingLevel, pendingSkill)) {
        if (demoControl.state.active) {
            if (demoControl.userSeek || demoControl.loadedFirstMap) g_levelTextTime = 0;
            demoControl.loadedFirstMap = true;
        }
        myconnectindex = screenpeek = local;
        g_player[local].ps->gm = MODE_GAME | (demoMenu ? MODE_MENU : 0);
        resetPrediction();
        if (recordWelcomePending) { remember(Welcome, welcomeBytes, recordWelcomeRebase); recordWelcomePending = false; }
        rules::sendLocalAutoAimPreference();
        send(-1, Ready, {});
        OSD_Printf("NET content ready map=%s local=%d\n", currentMap.c_str(), local);
    }
    (void)p;
}
void startup() {
    initialized = true; social::init(); rules::startup();
#ifdef NETBOT_BENCHMARK
    if (netbotbenchmark::active()) runBotBenchmark();
#endif
    content::startup(); presence::startup();
    if (g_networkMode == NET_SERVER && pendingConnect.empty()) {
        if (!supportedGame()) { G_GameExit("Authoritative multiplayer requires Duke Nukem 3D or Redneck Rampage game data."); return; }
        if (!DUKE && minimumPlayers) { G_GameExit("-minplayers requires Duke Nukem 3D game data."); return; }
        auto const binding = bindServer(capacity, g_netPort);
        if (binding != ServerBinding::Bound) {
            std::string const message = dedicated() && binding == ServerBinding::BindFailed
                ? "Could not bind UDP port " + std::to_string(g_netPort) +
                    ". The selected port might be already occupied by another program."
                : "Could not create server UDP socket";
            if (dedicated()) LOG_F(ERROR, "%s", message.c_str());
            G_GameExit(message.c_str());
            return;
        }
        rules::setInstantHitscan(instantHitscanRequested);
        rules::setExitLevel(exitLevelRequested);
        setPassword(g_netPassword);
        Bmemset(g_netPassword, 0, sizeof(g_netPassword));
        std::string name = boardfilename;
        if (name.empty() && !rules::rotation().empty()) name = rules::rotation().front();
        if (name.empty()) {
            int index = ud.m_volume_number * MAXLEVELS + ud.m_level_number;
            if (index >= 0 && index < MAXLEVELS * MAXVOLUMES && g_mapInfo[index].filename) name = g_mapInfo[index].filename;
        }
        enterServerMap(name);
    }
    if (!pendingConnect.empty()) beginConnect();
}
static void resetSession(const std::string& reason, bool returnToMain) {
    bool const wasLoaded = loaded;
    bots::stop();
    // End the listen host's level music too. Clients may still have a level
    // track during a map change, when only Welcome stays set.
    if ((server() && !dedicated() && wasLoaded) || (client() && haveWelcome && g_musicIndex != MUS_INTRO))
        S_StopMusic();
    cancelPasswordPrompt();
    Bmemset(serverPassword, 0, sizeof(serverPassword));
    if (dedicated() && automaticRecording) finishRecording();
    else netDemoStopRecording();
    presence::detachHost(); rules::shutdown(); content::shutdown(); netDemoStopPlayback();
    netrcon::resetServer();
    masterReporter.stop();
    autoRecordAttempted = automaticRecording = serverDemoAttempted = false;
    if (host()) {
        for (size_t p = 0; p < host()->peerCount; ++p) if (host()->peers[p].state == ENET_PEER_STATE_CONNECTED) enet_peer_disconnect_now(&host()->peers[p], 0);
        enet_host_destroy(host());
    }
    g_netServer = g_netClient = nullptr; g_netClientPeer = nullptr;
    running = loaded = isPlayback = haveWelcome = transportConnected = false;
    joinAuthSent = joinAuthRequiresProof = false;
    loadedMapCrc = playbackMapCrc = 0;
    playbackFirstMap.clear();
    demoControl = PlaybackControl{};
    mapQueued = contentLoadPending = playbackFinished = recordMapPending = false; welcomeBytes.clear(); recordView = -1; recordWelcomePending = false;
    minimumPlayers = 0;
    pendingJoins = {};
    for (auto& slot : slots) slot = Slot{};
    clearHistory(); social::init(); audio::reset(); currentMap.clear(); generation = serverTick = 0;
    myconnectindex = screenpeek = local = 0;
    connecthead = 0; connectpoint2[0] = -1;
    numplayers = ud.multimode = g_mostConcurrentPlayers = 1;
    for (int p = 0; p < MAXPLAYERS; ++p) g_player[p].playerquitflag = p == 0;
    g_networkMode = NET_CLIENT;
    if (returnToMain && initialized && !dedicated()) {
        if (wasLoaded) P_SetGamePalette(g_player[0].ps, BASEPAL, 0);
        g_player[0].ps->gm = MODE_MENU; Menu_Open(0); Menu_Change(MENU_MAIN);
    }
    if (!reason.empty()) { lastError = reason; OSD_Printf("NET error: %s\n", reason.c_str()); }
}
void disconnect(const std::string& reason) { resetSession(reason, true); }
void shutdown() { presence::shutdown(); disconnect(); content::shutdown(); initialized = false; }

static void resetDemoTool(const std::string& error)
{
    bool const demoMenu = demoToolMenu();
    S_StopMusic();
    resetSession(error, !demoMenu);
    demoControl.state.error = error;
    if (demoMenu) {
        g_player[0].ps->gm = MODE_MENU;
        Menu_Open(0);
    }
}

static void pumpDemoTool()
{
    if (demoControl.restart) {
        auto controls = std::move(demoControl);
        resetSession({}, false);
        std::string error;
        if (!playDemo(controls.path.c_str(), error)) { resetDemoTool(error); return; }
        demoControl.state.paused = controls.state.paused;
        demoControl.state.speed = controls.state.speed;
        demoControl.state.seeking = true;
        demoControl.view = controls.view;
        demoControl.userSeek = controls.userSeek;
        demoControl.seekTarget = std::min(controls.seekTarget, demoControl.state.duration);
        if (uint64_t const checkpoint = netDemoCheckpointPosition(demoControl.seekTarget)) {
            if (!netDemoSeekToCheckpoint(demoControl.seekTarget)) { resetDemoTool(netDemoLastError()); return; }
            demoControl.checkpointWelcome = true;
            demoControl.state.position = checkpoint;
        }
    }

    auto& state = demoControl.state;
    double const now = timerGetFractionalTicks();
    if (!state.paused && !state.seeking) {
        double const elapsed = std::max(0.0, now - demoControl.lastClock);
        demoControl.position += elapsed * state.speed * state.tickRate / 1000.0;
    }
    demoControl.lastClock = now;

    uint64_t const position = demoControl.position >= double(state.duration) ? state.duration : uint64_t(demoControl.position);
    uint64_t const target = state.seeking ? demoControl.seekTarget : position;
    std::vector<uint8_t> packet;
    uint64_t elapsed;
    for (unsigned budget = 128; budget && pendingError.empty(); --budget) {
        if (!netDemoNextPacketAtTick(target, packet, elapsed)) {
            state.position = target;
            if (state.seeking) {
                demoControl.position = double(target);
                demoControl.lastClock = timerGetFractionalTicks();
                state.seeking = false;
                demoControl.userSeek = false;
            }
            break;
        }
        state.position = elapsed;
        process(-1, packet.data(), packet.size());
        if (!haveWelcome && pendingError.empty()) fail("Packet demo does not begin with a Welcome message.");
    }
}

void pump() {
#ifdef NETBOT_BENCHMARK
    if (netbotbenchmark::active()) return;
#endif
    if (!initialized || pumping) return;
    pumping = true;
    netrcon::pumpClient();
    if (host()) {
        host()->packetCopies = std::max(1, std::min(8, packetCopies));
        constexpr uint32_t ReceiveBudgetMs = 8;
        uint32_t const receiveStarted = timerGetTicks();
        ENetEvent event{}; unsigned budget = 256;
        // Applying and recording snapshots can take longer than receiving them.
        // Give input and rendering a turn even when the receive queue stays busy.
        while (budget-- && host() && timerGetTicks() - receiveStarted < ReceiveBudgetMs
               && enet_host_service(host(), &event, 0) > 0) {
            if (event.type == ENET_EVENT_TYPE_CONNECT) {
                if (server()) {
                    event.peer->data = nullptr;
                    int const p = admissionSlot();
                    if (p < 0) { netwire::Writer out; out.text("Server full", 1024); transmit(event.peer, Reject, out.data, true); enet_peer_disconnect_later(event.peer, 2); continue; }
                    auto& pending = pendingJoins[p];
                    pending.peer = event.peer;
                    pending.started = timerGetTicks();
                    bool const versioned = (event.data & 0xffff0000u) == ValidationRevisionTag;
                    bool const supportsProof = versioned && (event.data & JoinProofConnectBit);
                    uint16_t const validationRevision = versioned ? uint16_t(event.data) & ~JoinProofConnectBit : 0;
                    event.peer->data = reinterpret_cast<void*>(intptr_t(p + 1));
                    enet_peer_timeout(event.peer, 16, 10000, 30000);
                    // Legacy clients send a credential after Hello, so reject before sending it.
                    if (validationRevision < ValidationRevision || !supportsProof) {
                        reject(p, validationRevision < ValidationRevision
                            ? "Update Rednukem to join (validation revision " + std::to_string(ValidationRevision) + " required)."
                            : "Update Rednukem to join servers that support password challenges.");
                        continue;
                    }
                    bool const passwordRequired = serverPassword[0] != '\0';
                    if (passwordRequired && !pending.challenge.issue(pending.started)) {
                        reject(p, "Server could not generate a password challenge.");
                        continue;
                    }
                    netwire::Writer out; out.u32(Protocol); out.text(s_buildRev, 128);
                    out.u8(JoinAuthenticationVersion);
                    out.u8(passwordRequired ? 1 : 0);
                    if (passwordRequired) out.bytes(pending.challenge.nonce.data(), pending.challenge.nonce.size());
                    transmit(event.peer, Hello, out.data, true);
                } else {
                    transportConnected = true;
                    connectPhaseStart = timerGetTicks();
                    OSD_Printf("NET transport connected\n");
                }
            } else if (event.type == ENET_EVENT_TYPE_RECEIVE) {
                ++received;
                int p = server() ? int(intptr_t(event.peer->data)) - 1 : -1;
                process(p, event.packet->data, event.packet->dataLength, event.peer);
                enet_packet_destroy(event.packet);
            } else if (event.type == ENET_EVENT_TYPE_DISCONNECT || event.type == ENET_EVENT_TYPE_DISCONNECT_TIMEOUT) {
                if (server()) {
                    int const p = int(intptr_t(event.peer->data)) - 1;
                    if (!validSlot(p)) continue;
                    if (pendingJoins[p].peer == event.peer) pendingJoins[p] = PendingJoin{};
                    else if (slots[p].peer == event.peer) remove(p);
                }
                else if (pendingError.empty()) fail(lastError.empty() ? "Server disconnected" : lastError);
            }
        }
        if (server()) for (int p = 0; p < capacity; ++p) {
            auto const& pending = pendingJoins[p];
            if (pending.peer && !pending.authenticationAttempted && timerGetTicks() - pending.started > HandshakeTimeoutMs)
                reject(p, "Authentication timed out");
        }
    }
    if (server() && dedicated()) netrcon::pumpServer(g_netServer, executeRcon);
    if (client() && !haveWelcome && pendingError.empty() && timerGetTicks() - connectPhaseStart > HandshakeTimeoutMs) {
        if (!transportConnected)
            fail("No response from server. Check its address and UDP port forwarding; STUN cannot bypass restrictive NAT or CGNAT.");
        else if (!joinAuthSent)
            fail("Server did not announce join authentication.");
        else
            fail("Server did not complete join authentication.");
    }
    if (playback() && !rules::cinematicPlaying()) {
        if (demoControl.state.active) pumpDemoTool();
        else {
            std::vector<uint8_t> packet; uint32_t time; unsigned budget = 128;
            while (pendingError.empty() && budget-- && netDemoNextPacket(timerGetTicks() - playbackStart, packet, time))
                process(-1, packet.data(), packet.size());
        }
        if (playback() && !netDemoIsPlaying()) {
            if (!netDemoLastError().empty()) fail(netDemoLastError());
            else {
                if (!playbackFinished) OSD_Printf("NET playback finished tick=%u sequence=%u\n", serverTick, lastApplied);
                playbackFinished = true;
                if (demoControl.state.active) demoControl.state.paused = true;
            }
        }
    }
    content::pump(); presence::pump(); console();
    if (server()) {
        masterReporter.setPublicPort(presence::stunPort());
        masterReporter.pump();
#ifdef __EMSCRIPTEN__
        uint32_t const now = timerGetTicks();
        if (browserBridgeManagesGameSpy && now - browserLastHostStatus >= kBrowserNetHostStatusInterval) {
            browserLastHostStatus = now;
            browserNetPublishHostStatus(g_netServer->socket, masterServerInfo());
        }
#endif
    }
    if (host()) enet_host_flush(host());
    pumping = false;
    if (!pendingError.empty()) {
        std::string error; error.swap(pendingError);
        std::string const retryAddress = passwordRetryAddress;
        bool const prompt = passwordPromptQueued;
        if (demoControl.state.active) resetDemoTool(error);
        else disconnect(error);
        if (prompt && !dedicated()) { passwordRetryAddress = retryAddress; passwordPromptQueued = true; }
    }
}
void updateConnections() {
    if (!initialized) return;
    if (passwordPromptQueued) {
        passwordPromptQueued = false;
        Menu_NetworkPasswordPrompt(passwordWasIncorrect);
    }
    presence::applyPendingJoin();
    if (!pendingConnect.empty()) beginConnect();
}

static bool startRecord(const char* path, bool automatic);

static void updateServerDemos()
{
    if (!serverDemoEnabled || !dedicated() || !server()) return;

    // Keep established humans counted while they load the next map. Run this
    // after bot fill so a human's departure need not split the recording.
    int joinedHumans = 0, playingBots = 0;
    for (auto const& slot : slots) {
        joinedHumans += slot.hasJoined;
        playingBots += slot.bot && slot.ready;
    }
    if (!joinedHumans || joinedHumans + playingBots < 2) {
        if (automaticRecording) finishRecording();
        serverDemoAttempted = false;
        return;
    }

    if (automaticRecording && !netDemoIsRecording()) finishRecording();
    if (!serverDemoAttempted && !netDemoIsRecording() && inGame() && numplayers >= 2 && humanPlayers(true) > 0) {
        serverDemoAttempted = true;
        startRecord(nullptr, true);
    }
}

static void maybeStartAutorecord()
{
    if (!g_demoAutorecord || autoRecordAttempted || netDemoIsRecording() || dedicated() || playback()
        || !inGame() || !playing(local))
        return;

    int const readyHumans = server() ? humanPlayers(true) : remoteReadyHumans;
    // Older servers only announce the connected human count in Presence.
    if ((readyHumans >= 0 ? readyHumans : presence::remoteHumanPlayerCount()) < 2 || numplayers < 2) return;
    autoRecordAttempted = true;
    startRecord(nullptr, true);
}

bool waitForIdleServer() {
    if (!server() || !loaded || mapQueued) return false;
    double const remaining = std::ceil(nextTick - timerGetFractionalTicks());
    return enetWaitForIdleHost(g_netServer, uint32_t(std::max(0.0, remaining)));
}

void gameTick() {
    if (!initialized) return;
    updateConnections();
    if (contentLoadPending && !rules::cinematicPlaying()) contentReady(-1);
    if (mapQueued && server() && !loading) changeMap();
    if (!active() || loading) return;
    if (server()) reconcileBots();
    updateServerDemos();
    maybeStartAutorecord();
    constexpr auto MillisecondsPerSecond = 1000.0;
    constexpr auto TickInterval = MillisecondsPerSecond / TickRate;
    constexpr uint32_t TickCatchUpBudget = 8;
    constexpr uint32_t InputJitterTicks = 3;
    const auto now = timerGetFractionalTicks();
    // Keep a bounded window of due ticks so consecutive slow frames can
    // still advance more than one simulation tick per frame.
    nextTick = std::max(nextTick, now - (TickCatchUpBudget - 1) * TickInterval);
    if (now < nextTick) return;

    if (server() && loaded) {
        auto const dueTicks = std::min(TickCatchUpBudget, 1 + uint32_t((now - nextTick) / TickInterval));
        auto const maxQueuedInputs = dueTicks + InputJitterTicks;
        // Keep inputs the server can catch up on, plus a short jitter buffer.
        // Acknowledge skipped inputs cumulatively when applying the next retained input.
        for (auto& slot : slots)
            if (slot.commands.size() > maxQueuedInputs)
                slot.commands.erase(slot.commands.begin(), slot.commands.end() - maxQueuedInputs);
    }

    auto budget = TickCatchUpBudget;
    while (budget-- && now >= nextTick) {
        nextTick += TickInterval;
        if (!server()) {
            G_TickQuotes();
            // Start the HUD countdown once the map's first snapshot is available.
            if (inGame() && g_levelTextTime > 0) --g_levelTextTime;
        }
        if (!dedicated() && !playback() && loaded && (server() || lastApplied)) {
            if (RRRA && g_player[local].ps->on_motorcycle) P_GetInputMotorcycle(local);
            else if (RRRA && g_player[local].ps->on_boat) P_GetInputBoat(local);
            else P_GetInput(local);
            social::scoreboardInput();
            Command cmd; cmd.sequence = ++inputSequence; cmd.input = localInput;
            netwire::Writer encoded; writeInput(encoded, cmd);
            netwire::Reader decoded(encoded.data.data(), encoded.data.size()); cmd = readInput(decoded);
            if (g_player[local].ps->gm & (MODE_MENU | MODE_TYPE)) cmd.input = input_t{};
            if (client()) {
                localCommands.push_back(cmd);
                if (localCommands.size() > 64) {
                    // A missing trigger or release can change every weapon
                    // frame after it. Resume when a snapshot covers the gap.
                    missingWeaponInput = true;
                    discardedInputSequence = localCommands.front().sequence;
                    localCommands.pop_front();
                    suspendWeaponProjection();
                }
                netwire::Writer out; size_t const count = std::min<size_t>(8, localCommands.size()); out.u8(uint8_t(count));
                for (size_t i = localCommands.size() - count; i < localCommands.size(); ++i) writeInput(out, localCommands[i]);
                send(-1, Input, out.data, false);
                predict(cmd.input, false);
                if (!missingWeaponInput) predictWeapon(cmd.input, cmd.sequence, false);
            } else { slots[local].held = cmd.input; slots[local].applied = cmd.sequence; }
        } else if (!dedicated() && playback() && inGame()
                   && !(g_player[local].ps->gm & (MODE_MENU | MODE_TYPE | MODE_SENDTOWHOM))
                   && OSD_GetRowsCur() <= 0) {
            // Read viewer controls without applying input to the recorded view.
            CONTROL_ProcessBinds();
            ControlInfo ignored;
            CONTROL_GetInput(&ignored);
            social::scoreboardInput();
        }
        if (server() && loaded) {
            ++serverTick;
            bool const advance = !rules::frozen();
            uint32_t botMask = 0;
            if (advance && minimumPlayers)
                for (int p = 0; p < capacity; ++p)
                    if (bot(p) && playing(p)) botMask |= 1u << p;
            if (botMask) bots::update(serverTick, botMask);
            for (int p = 0; p < MAXPLAYERS; ++p) {
                auto& slot = slots[p];
                input_t input = slot.held;
                if (botMask & (1u << p)) input = bots::input(p);
                else if (slot.peer) {
                    if (!slot.commands.empty()) {
                        auto const cmd = slot.commands.front();
                        slot.commands.pop_front();
                        input = slot.held = cmd.input;
                        slot.applied = cmd.sequence;
                        // Relative turn and look deltas belong to this command only.
                        slot.held.q16avel = slot.held.q16horz = 0;
                    } else if (timerGetTicks() - slot.lastInput > 250) input = slot.held = input_t{};
                }
                inputfifo[movefifoplc & (MOVEFIFOSIZ - 1)][p] = playing(p) ? input : input_t{};
            }
            if (advance) { ud.pause_on = 0; audio::beginTick(); G_DoMoveThings(); audio::endTick(); }
            rules::tick(); social::tick();
            snapshotBudget += unsigned(clamp(snapshotRate, 1, int(TickRate)));
        }
        if (server()) ototalclock = totalclock;
        // Service the transport between catch-up ticks without dispatching game events.
        if (budget && now >= nextTick && host()) enet_host_service(host(), nullptr, 0);
    }
    // Keep fractional credit across ticks. If catching up, only publish the
    // latest state so queued snapshots cannot prolong the stall.
    if (server() && loaded && (snapshotRequested || snapshotBudget >= TickRate)) {
        snapshotBudget = snapshotRequested ? 0 : snapshotBudget % TickRate;
        snapshotRequested = false;
        snapshots();
    }
    // Send newly generated inputs and snapshots before a render or idle can delay them.
    if (host()) enet_host_flush(host());
}
void draw() {
    if (dedicated()) return;
    rules::draw();
    if (active() && loaded) social::draw();
    if (client() && !inGame()) {
        printext256(16, std::max(16, ydim / 2), whitecol, blackcol, "CONNECTING / LOADING SERVER CONTENT", 0);
    }
    if (!lastError.empty() && !active() && !(demoToolMenu() && !demoControl.state.error.empty()))
        printext256(8, std::max(16, ydim / 2), whitecol, blackcol, lastError.c_str(), 1);
}
void status() {
    rules::status();
    unsigned count = 0; for (int p = 0; p < MAXPLAYERS; ++p) count += connected(p);
    char population[40] = {};
    if (server()) Bsnprintf(population, sizeof(population), " minplayers=%d bots=%u", minimumPlayers, count - unsigned(humanPlayers()));
    OSD_Printf("NET status role=%s tick=%u map_generation=%u players=%u local=%d map=%s state=%s rx=%u tx=%u view=%d%s\n",
        playback() ? "playback" : server() ? (dedicated() ? "dedicated" : "server") : client() ? "client" : "offline",
        serverTick, generation, count, localPlayer(), currentMap.c_str(), inGame() ? "playing" : "loading", received, sent, screenpeek,
        population);
    for (int p = 0; p < MAXPLAYERS; ++p) if (connected(p)) {
        auto const& v = *g_player[p].ps;
        OSD_Printf("NET player slot=%d x=%d y=%d z=%d health=%d name=%s ready=%d ack=%u team=%d%s\n", p, v.pos.x, v.pos.y, v.pos.z,
            (unsigned)v.i < MAXSPRITES ? sprite[v.i].extra : 0, g_player[p].user_name, playing(p), slots[p].applied, g_player[p].pteam,
            server() ? (bot(p) ? " bot=1" : " bot=0") : "");
    }
    if (lastApplied && history[lastApplied % HistorySize].sequence == lastApplied)
        OSD_Printf("NET snapshot tick=%u sequence=%u hash=%08x local=%d\n", serverTick, lastApplied, netSnapshotHash(*history[lastApplied % HistorySize].bytes), local);
    auto const& demo = demoControl.state;
    if (demo.active)
        OSD_Printf("NET demo position=%" PRIu64 " duration=%" PRIu64 " paused=%d seeking=%d speed=%g\n",
                   demo.position, demo.duration, demo.paused, demo.seeking, demo.speed);
}
static bool startRecord(const char* path, bool automatic) {
    if (!inGame() || playback()) { OSD_Printf("Join a live game before recording.\n"); return false; }
    if (netDemoIsRecording()) { OSD_Printf("NET record error: A packet demo is already recording or playing\n"); return false; }
    recordView = dedicated() ? findRecordingView(automatic) : local;
    if (recordView < 0) { OSD_Printf("Recording needs an active player's viewpoint.\n"); return false; }
    NetDemoInfo info; info.protocolVersion = PacketDemoProtocol; info.tickRate = TickRate; info.localSlot = recordView;
    info.mapName = client() ? content::resolveMap(currentMap.c_str()) : currentMap;
    info.mapCrc = loadedMapCrc;

    std::string filename = path ? path : "";
    auto const extension = Bstrrchr(filename.c_str(), '.');
    if (!filename.empty() && filename.back() != '/' && filename.back() != '\\'
        && (!extension || Bstrcasecmp(extension, ".rnpd")))
        filename += ".rnpd";

    std::string error;
    if (!netDemoStartRecording(filename.c_str(), info, error, automatic ? &filename : nullptr)) {
        OSD_Printf("NET record error: %s\n", error.c_str());
        return false;
    }
    recordedSnapshot = 0;
    if (remember(Welcome, server() ? welcome(recordView) : welcomeBytes)) {
        rememberState();
        if (server()) snapshots();
        else rememberSnapshot(history[lastApplied % HistorySize], inputSequence);
    }
    if (!netDemoIsRecording() || !recordedSnapshot) {
        error = netDemoLastError();
        netDemoStopRecording();
        if (automatic) std::remove(filename.c_str());
        OSD_Printf("NET recording error: %s\n", error.empty() ? "Could not write the recording baseline." : error.c_str());
        return false;
    }
    automaticRecording = automatic;
    OSD_Printf("NET recording %s%s\n", filename.c_str(), automatic ? " (automatic)" : "");
    if (!dedicated()) G_AddUserQuote("Demo recording started");
    return true;
}
bool record(const char* path) {
    if (automaticRecording && netDemoIsRecording()) {
        OSD_Printf("NET an automatic recording is already active.\n");
        return false;
    }
    return startRecord(path, false);
}
void stopRecord() {
    if (automaticRecording && netDemoIsRecording()) {
        if (dedicated()) {
            OSD_Printf("NET automatic recording continues with at least two participants, including at least one human.\n");
            return;
        }
        OSD_Printf("NET automatic recording continues until disconnect.\n");
        return;
    }
    finishRecording();
}
bool play(const char* path) {
    NetDemoInfo info; std::string error;
    if (!beginPlayback(path, error, nullptr, info)) { OSD_Printf("%s\n", error.c_str()); return false; }
    OSD_Printf("NET playback %s\n", path); return true;
}
bool canPlayDemos() { return supportedGame() && !dedicated(); }
bool playDemo(const char* path, std::string& error)
{
    NetDemoInfo info;
    uint64_t duration = 0;
    if (!beginPlayback(path, error, &duration, info)) return false;

    demoControl = PlaybackControl{};
    demoControl.state.active = demoControl.state.seeking = true;
    demoControl.state.duration = duration;
    demoControl.state.tickRate = info.tickRate;
    demoControl.path = path;
    demoControl.lastClock = timerGetFractionalTicks();
    return true;
}
void stopDemo()
{
    if (demoControl.state.active) resetDemoTool({});
}
DemoPlayback demoPlayback() { return demoControl.state; }
void cycleDemoView()
{
    if (!playback() || !inGame() || numplayers < 2 || demoControl.state.seeking) return;

    const int next = playing(screenpeek) ? connectpoint2[screenpeek] : -1;
    demoControl.view = next >= 0 ? next : connecthead;
    selectDemoView(demoControl.view);
}
void seekDemo(uint64_t position)
{
    auto& state = demoControl.state;
    if (!state.active) return;
    state.seeking = true;
    demoControl.userSeek = true;
    g_levelTextTime = 0;
    demoControl.seekTarget = std::min(position, state.duration);
    demoControl.restart = demoControl.seekTarget < state.position || (playbackFinished && demoControl.seekTarget == 0)
        || netDemoCheckpointPosition(demoControl.seekTarget) > state.position;
}
void setDemoPaused(bool paused)
{
    auto& state = demoControl.state;
    if (!state.active) return;
    if (!paused && playbackFinished) seekDemo(0);
    if (paused) demoControl.position = double(state.position);
    state.paused = paused;
    demoControl.lastClock = timerGetFractionalTicks();
}
void setDemoSpeed(double speed)
{
    if (demoControl.state.active && std::isfinite(speed))
        demoControl.state.speed = clamp(speed, 0.125, 8.0);
}
void registerCommands() {
    netrcon::registerConsole(rconServerAddress);
    for (const char* name : {"net_status", "net_disconnect", "net_stoprecord", "net_playback"})
        OSD_RegisterFunction(name, name, command);
    OSD_RegisterFunction("net_record", "net_record <path>: record a multiplayer demo (adds .rnpd if needed)", command);
    OSD_RegisterFunction("servername", "servername [\"name\"]: show or set the listen server name (up to 20 characters, \"\" resets)", serverNameCommand);
    static osdcvardata_t vars[] = {
        {"net_packetcopies", "Total UDP datagrams per send (1-8, default 1)", (void*)&packetCopies, CVAR_INT, 1, 8},
        {"net_snapshotrate", "Server snapshots per second", (void*)&snapshotRate, CVAR_INT, 1, 30},
    };
    for (auto& var : vars) OSD_RegisterCvar(&var, osdcmd_cvar_set);
    OSD_RegisterNetEmulationCommands();
    social::registerCommands(); audio::registerCommands(); rules::registerCommands(); presence::registerCommands();
}
bool earlyArguments(int& argc, const char* const*& argv, int& code) {
    std::string error;
    if (!content::earlyArguments(argc, argv, error)) {
        if (!error.empty()) { initprintf("%s\n", error.c_str()); code = 1; return true; }
    }
    bool done = presence::earlyArguments(argc, argv, code);
    if (!done) content::captureArguments(argc, argv);
    return done;
}
bool argument(int argc, const char* const* argv, int& i) {
    if (presence::parseArgument(argc, argv, i)) return true;
    if (rules::parseArgument(argc, argv, i)) { ++i; return true; }
    const char* arg = argv[i]; if (arg[0] != '-') return false;
#ifdef NETBOT_BENCHMARK
    if (!Bstrcasecmp(arg, "-botbenchmarkcoop")) {
        uint32_t count = 0;
        if (++i >= argc || benchmarkCoopBots || !netbotbenchmark::number(argv[i], count) || count < 1 || count > 4)
            botBenchmarkError("-botbenchmarkcoop requires 1 to 4 bots");
        benchmarkCoopBots = int(count);
        ++i;
        return true;
    }
    if (!Bstrcasecmp(arg, "-botbenchmarkepisode")) {
        benchmarkEpisode = true;
        ++i;
        return true;
    }
    bool const userMap = !Bstrcasecmp(arg, "-botbenchmarkusermap");
    if (userMap || !Bstrcasecmp(arg, "-botbenchmarkmap")) {
        if (++i >= argc || !netbotbenchmark::selectArena(argv[i]))
            botBenchmarkError("the benchmark map selector requires a map filename");
        benchmarkUserMap = userMap;
        ++i;
        return true;
    }
    if (!Bstrcasecmp(arg, "-botbenchmark")) {
        if (argc - i < 4 || netbotbenchmark::active() || !netbotbenchmark::parse(argv[i + 1], argv[i + 2], argv[i + 3])) {
            std::fprintf(stderr, "Usage: -botbenchmark SEED BASELINE_SLOT TICKS\n");
            Bexit(EXIT_FAILURE);
        }
        isDedicated = true;
        g_networkMode = NET_SERVER;
        g_noSetup = g_noLogo = g_noAutoLoad = true;
        i += 4;
        return true;
    }
#endif
    if (!Bstrcasecmp(arg, "-dedicated")) {
        isDedicated = true; g_networkMode = NET_SERVER; g_noSetup = g_noLogo = true; ++i; return true;
    }
    if (!Bstrcasecmp(arg, "-recordserverdemos")) {
        serverDemoEnabled = true; ++i; return true;
    }
    if (!Bstrcasecmp(arg, "-instanthitscan")) {
        instantHitscanRequested = true; ++i; return true;
    }
    if (!Bstrcasecmp(arg, "-exitlevel")) {
        exitLevelRequested = true; ++i; return true;
    }
    if (!Bstrcasecmp(arg, "-server")) {
        g_networkMode = NET_SERVER; g_noSetup = g_noLogo = true; ++i;
        if (i < argc && argv[i][0] >= '0' && argv[i][0] <= '9') { int n = std::atoi(argv[i++]); if (n < 1 || n > MAXPLAYERS) G_GameExit("Server capacity must be 1..16"); setMaxPlayers(n); }
        return true;
    }
    constexpr char minPlayersOption[] = "-minplayers";
    constexpr size_t minPlayersOptionLength = sizeof(minPlayersOption) - 1;
    if (!Bstrncasecmp(arg, minPlayersOption, minPlayersOptionLength) &&
        (arg[minPlayersOptionLength] == '\0' || arg[minPlayersOptionLength] == '=')) {
        const char* value = arg[minPlayersOptionLength] == '=' ? arg + minPlayersOptionLength + 1 : nullptr;
        ++i;
        if (!value && i < argc) value = argv[i++];
        char* end = nullptr;
        long const number = value ? std::strtol(value, &end, 10) : -1;
        if (number < 0 || !end || end == value || *end) {
            std::fprintf(stderr, "-minplayers requires a nonnegative integer.\n");
            Bexit(EXIT_FAILURE);
        }
        minimumPlayers = int(std::min<long>(number, MAXPLAYERS));
        minPlayersSpecified = true;
        return true;
    }
    if (!Bstrcasecmp(arg, "-client") || !Bstrcasecmp(arg, "-connect")) {
        if (++i >= argc) G_GameExit("Missing server address");
        pendingConnect = argv[i++]; g_noSetup = g_noLogo = true; return true;
    }
    if (!Bstrcasecmp(arg, "-port")) {
        if (++i >= argc) G_GameExit("Missing UDP port");
        char* end = nullptr; long value = std::strtol(argv[i++], &end, 10);
        if (!end || *end || value < 1 || value > 65535) G_GameExit("Invalid UDP port");
        g_netPort = uint16_t(value); return true;
    }
    if (!Bstrcasecmp(arg, "-password")) {
        if (++i >= argc || std::strlen(argv[i]) >= sizeof(g_netPassword)) G_GameExit("Missing or overly long server password");
        Bstrncpyz(g_netPassword, argv[i++], sizeof(g_netPassword)); return true;
    }
    constexpr char rconPasswordOption[] = "-rconpassword";
    constexpr size_t rconOptionLength = sizeof(rconPasswordOption) - 1;
    if (!Bstrncasecmp(arg, rconPasswordOption, rconOptionLength) && (arg[rconOptionLength] == '\0' || arg[rconOptionLength] == '='))
    {
        char const *value = arg[rconOptionLength] == '=' ? arg + rconOptionLength + 1 : nullptr;
        ++i;
        if (!value && i < argc && argv[i][0] != '-') value = argv[i++];
        std::string const error = value ? netrcon::setServerPassword(value) : "Missing password.";
        if (!error.empty())
        {
            std::fprintf(stderr, "-rconpassword: %s\n", error.c_str());
            Bexit(EXIT_FAILURE);
        }
        rconPasswordSpecified = true;
        return true;
    }
    constexpr char serverNameOption[] = "-servername";
    constexpr size_t optionLength = sizeof(serverNameOption) - 1;
    if (!Bstrncasecmp(arg, serverNameOption, optionLength) && (arg[optionLength] == '\0' || arg[optionLength] == '='))
    {
        const char* value = arg[optionLength] == '=' ? arg + optionLength + 1 : nullptr;
        ++i;
        if (!value && i < argc && argv[i][0] != '-') value = argv[i++];
        if (!value)
        {
            std::fprintf(stderr, "Missing argument for -servername.\n");
            Bexit(EXIT_FAILURE);
        }
        std::string const name = value;
        auto const error = netmaster::serverNameError(name);
        if (!error.empty())
        {
            std::fprintf(stderr, "-servername: %s\n", error.c_str());
            Bexit(EXIT_FAILURE);
        }
        serverName = name;
        serverNameSpecified = true;
        return true;
    }
    return false;
}

void validateArguments()
{
#ifdef NETBOT_BENCHMARK
    if (benchmarkCoopBots && !netbotbenchmark::active())
        botBenchmarkError("-botbenchmarkcoop requires -botbenchmark");
    if (benchmarkEpisode && (!benchmarkCoopBots || benchmarkUserMap))
        botBenchmarkError("-botbenchmarkepisode requires -botbenchmarkcoop and stock maps");
    if (!netbotbenchmark::options().arena.empty() && !netbotbenchmark::active())
        botBenchmarkError("the benchmark map selector requires -botbenchmark");
    if (netbotbenchmark::active() && !pendingConnect.empty())
        botBenchmarkError("cannot connect to another server");
#endif
    if (minPlayersSpecified && (!dedicated() || !pendingConnect.empty()))
    {
        std::fprintf(stderr, "-minplayers requires -dedicated.\n");
        Bexit(EXIT_FAILURE);
    }
    if (exitLevelRequested && (!dedicated() || !pendingConnect.empty()))
    {
        std::fprintf(stderr, "-exitlevel requires -dedicated.\n");
        Bexit(EXIT_FAILURE);
    }
    if (instantHitscanRequested && (!dedicated() || !pendingConnect.empty()))
    {
        std::fprintf(stderr, "-instanthitscan requires -dedicated.\n");
        Bexit(EXIT_FAILURE);
    }
    if (rconPasswordSpecified && (!dedicated() || !pendingConnect.empty()))
    {
        std::fprintf(stderr, "-rconpassword requires -dedicated.\n");
        Bexit(EXIT_FAILURE);
    }
    if (serverDemoEnabled && (!dedicated() || !pendingConnect.empty()))
    {
        std::fprintf(stderr, "-recordserverdemos requires -dedicated.\n");
        Bexit(EXIT_FAILURE);
    }
    if (serverNameSpecified && (!dedicated() || !pendingConnect.empty()))
    {
        std::fprintf(stderr, "-servername requires -dedicated. Use the servername console command for a listen host.\n");
        Bexit(EXIT_FAILURE);
    }
}
} // namespace rnet

#endif // NETCODE_DISABLE
