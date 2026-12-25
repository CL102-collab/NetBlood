//-------------------------------------------------------------------------
/*
Copyright (C) 2010-2019 EDuke32 developers and contributors
Copyright (C) 2019 Nuke.YKT

This file is part of NBlood.

NBlood is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License version 2
as published by the Free Software Foundation.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301, USA.
*/
//-------------------------------------------------------------------------
#include "build.h"
#include "mmulti.h"
#include "pragmas.h"
#ifndef NETCODE_DISABLE
#ifdef __EMSCRIPTEN__
#include "browser_net.h"
#endif
#include "enet.h"
#include "enet_idle.h"
#include "net_join_auth.h"
#include "netrcon.h"
#include "netstun_client.h"
#endif
#include "compat.h"
#include "config.h"
#include "controls.h"
#include "credits.h"
#include "asound.h"
#include "levels.h"
#include "demo.h"
#include "globals.h"
#include "menu.h"
#include "network.h"
#include "netchat.h"
#include "netserver.h"
#include "neturi.h"
#include "netcoop.h"
#include "player.h"
#include "osd.h"
#include "seq.h"
#include "sfx.h"
#include "sound.h"
#include "view.h"
#include "weapon.h"

bool         gStartNewGame = 0;
PACKETMODE   gPacketMode   = PACKETMODE_1;
ClockTicks   gNetFifoClock = 0;
int          gNetFifoTail  = 0;
int          gNetFifoHead[kMaxPlayers];
int          gPredictTail       = 0;
int          gNetFifoMasterTail = 0;
GINPUT       gFifoInput[256][kMaxPlayers];
int          myMinLag[kMaxPlayers];
int          otherMinLag = 0;
int          myMaxLag    = 0;
unsigned int gChecksum[4];
unsigned int gCheckFifo[256][kMaxPlayers][4];
int          gCheckHead[kMaxPlayers];
int          gSendCheckTail     = 0;
int          gCheckTail         = 0;
int          gInitialNetPlayers = 0;
int          gBufferJitter      = 1;
int          gPlayerReady[kMaxPlayers];
bool         bNoResend  = true;
bool         gRobust    = false;
bool         bOutOfSync = false;
bool         ready2send = false;

NETWORKMODE gNetMode = NETWORK_NONE;
char        gNetAddress[254]; // Full DNS hostname (253 bytes) plus terminator.
// PORT-TODO: Use different port?
int gNetPort = kNetDefaultPort;
char gNetStunServer[300] = "auto";
char gNetPassword[129] = {};
char gNetMasterServers[netmaster::kMasterConfigSize];
netmaster::Registration gNetMasterRegistration;
int32_t gDemoAutorecord = 1;
bool gRecordServerDemos = false;


PKT_STARTGAME gPacketStartGame;

#include "blood.h"
#include "inifile.h"
#include "levels.h"
#include "misc.h"
#include "netcontent.h"
#include "netaddon_engine.h"
#include "netaddon_restart.h"
#include "netbot.h"
#ifdef NETBOT_BENCHMARK
#include "netbot_baseline.h"
#include "netbotbenchmark.h"
#endif
#include "netcompat.h"
#include "netcontentreport.h"
#include "netdemo.h"
#include "netevents.h"
#include "netlag.h"
#include "netlagcomp.h"
#include "netmap.h"
#include "netpassword.h"
#include "netpredict.h"
#include "netprotocol.h"
#include "netcinematic.h"
#include "netintermission.h"
#include "netcountry.h"
#include "netteams.h"
#include "netvote.h"
#include "netsnapshot.h"
#include "timer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <vector>
#ifndef NETCODE_DISABLE
#ifdef _WIN32
#include <process.h>
#else
#include <pthread.h>
#endif
#endif

extern void MenuSetupEpisodeInfo(void);

int gNetPacketCopies = 1;
int gNetSnapshotRate = 20;
static_assert(kWeaponMax == netwire::WeaponCount, "Update the wire weapon range when adding weapons");
static_assert(netmap::MaxBytes == netwire::MaxMapBytes, "Map storage and wire limits must agree");
static_assert(MAXPLAYERNAME - 1 == netscoreboard::MaxName, "Scoreboard names must fit the player profile");
static_assert(sizeof(gNetPassword) == netpassword::MaxBytes + 1, "Password storage must fit the wire limit");
namespace
{
using Bytes = std::vector<uint8_t>;
// The usual manifest frame is unchanged for exact-content peers. A distinct
// frame precedes the manifest when the peers need to compare gameplay data.
constexpr uint32_t kCompatibleContentOffer = 0x3143424e; // NBC1
constexpr char kIncompatibleMapArtwork[] = "Game content mismatch: this map requires matching artwork.";
std::string stunOption, clientPublicEndpoint, connectionError;
bool hasStunOption = false, clientTransportConnected = false;
std::string passwordOption, serverPassword, clientPasswordError;
bool hasPasswordOption = false;
std::string serverName;
uint32_t clientConnectStarted = 0;

bool stunEndpoint(const char* value, neturi::Endpoint& endpoint, std::string& error)
{
    std::string uri = value;
    if (Bstrncasecmp(value, "netblood://", sizeof("netblood://") - 1)) uri = "netblood://" + uri;
    if (!neturi::parse(uri, endpoint, error)) return false;
    std::string authority = uri.substr(sizeof("netblood://") - 1);
    if (!authority.empty() && authority.back() == '/') authority.pop_back();
    bool const explicitPort = authority[0] == '[' ? authority.find("]:") != std::string::npos : authority.find(':') != std::string::npos;
    if (!explicitPort) endpoint.port = 3478;
    return true;
}
struct CachedSnapshot
{
    uint32_t id = 0;
    Bytes    state;
};
struct MapWindow
{
    unsigned pendingPackets = 0;
};
struct ClientSlot
{
#ifndef NETCODE_DISABLE
    ENetPeer *peer = nullptr;
    netjoin::Challenge joinChallenge;
    bool joinChallengeOffered = false;
#endif
    uint32_t              generation = 0, received[netwire::TypeCount] = {}, snapshotAck = 0, fullSnapshotTime = 0;
    uint32_t              mapDownloadNext = 0;
    uint32_t              mapWindowEnd = 0;
    bool                  mapDownloadStarted = false;
    bool                  mapRequestPending = false;
    bool                  contentOffered = false, addonOffered = false, addonReady = false;
    size_t                addonFile = netaddon::MaxFiles;
    uint32_t              addonNext = 0, addonEnd = 0;
    bool                  addonPending = false;
    std::shared_ptr<MapWindow> addonWindow;
    bool                  authenticated = false, rejected = false;
    bool                  compatibilityOffered = false;
    uint32_t              contentFingerprint = 0;
    uint8_t               differentArtGroups = 0;
    std::shared_ptr<MapWindow> mapWindow;
    bool                  admitted = false, active = false, ready = false, pendingReady = false, pendingDrop = false, pendingLoops = false;
    bool                  bot = false;
    bool                  pendingJoinNotice = false;
    int                   sentPresencePlayers = -1;
    uint8_t               autoAimPreference = 1;
    netwire::CommandQueue commands;
    GINPUT                lastInput     = {};
    uint32_t              lastInputTime = 0;
    NetLagCompensationTime lastViewTime;
    uint32_t              lastViewServerTick = 0;
    bool                  lastViewValid = false;
    uint64_t              joinOrder = 0;
    uint64_t              joinedAtMillis = 0;
    uint16_t              country = 0;
    int                   team = -1;
    netvote::Cooldown     voteCooldown;
    std::string           voteIdentity;
    netcoop::LifeState     coopLives;
    bool                  coopDowned = false;
    uint8_t               coopGiveUpTicks = 0;
    uint32_t              spawnProtectionEnd = 0;
    uint32_t              voteRequestWindow = 0, voteRequests = 0;
};
ClientSlot                   slots[kMaxPlayers];
int                          minimumPlayers = 0;
struct CoopReconnect { std::string identity; netcoop::LifeState lives; bool downed; };
std::deque<CoopReconnect>     coopReconnects;
int                          listenCoopLives = 0;
int                          listenAutoAim = 0;
int                          listenSpawnProtectionSeconds = 0;
uint64_t                     nextJoinOrder = 0;
netscoreboard::State          scoreboard;
netintermission::State        intermission;
uint32_t                     intermissionReceived = 0, intermissionHeartbeat = 0;
uint32_t                     scoreboardHeartbeat = 0;
bool                         scoreboardDirty = true;
netcinematic::Barrier         cinematicBarrier;
netcinematic::State           serverCinematic, clientCinematic;
std::deque<netcinematic::Descriptor> cinematicQueue, pendingOutros;
uint32_t                     nextCinematicId = 0, localCinematicId = 0, localCinematicStart = 0;
bool                         localCinematicFinished = false, localCinematicOpened = false;
netcinematic::HoldToSkip      cinematicSkip;
uint32_t                     session = 0, mapGeneration = 0, sendSequence = 0, serverTick = 0, snapshotId = 0, commandSequence = 0;
uint32_t                     clientSlotGeneration = 0, clientReceived[netwire::TypeCount] = {}, clientSnapshot = 0, clientMapCRC = 0, lastSnapshotTime = 0;
uint32_t                     nextTickTime = 0, lastSnapshotTick = 0, playbackStart = 0;
uint32_t                             lastTickTime = 0, lastTickInterval = 0;
bool                         initialized = false, clientLoaded = false, clientSnapshotReady = false, servicing = false, demoPlayback = false, serverInTick = false;
size_t                       pendingClientBytes = 0;
unsigned                     snapshotBudget     = 0;
uint32_t                     contentCRC         = 0;
bool                         clientContentChecked = false;
bool                         clientContentPrompt = false;
uint32_t                     clientContentOffer = 0;
unsigned                     clientContentAssetCount = 0;
uint8_t                      clientDifferentArtGroups = 0;
std::string                  addonProfileError, serverAddonTransferId, clientAddonTransferId, clientAddonId;
Bytes                        serverAddonManifest;
netaddon::Profile            clientAddonProfile;
netaddon::Cache              clientAddonCache;
bool                         clientAddonReceived = false, clientAddonReady = false, clientDownloadingAddon = false;
size_t                       clientAddonFile = 0;
uint32_t                     clientAddonNext = 0, clientAddonWindowEnd = 0, clientAddonProgressTime = 0;
uint64_t                     clientAddonBytes = 0, clientAddonTotal = 0;
NetDemoInfo                  replayInfo;
bool                         replayFirstWelcome  = false;
bool                         playbackEndReported = false;
struct PacketDemoControl
{
    NetDemoPlayback state;
    std::string path;
    Bytes checkpointSnapshot;
    double progress = 0.;
    double lastClock = 0.;
    uint64_t seekTarget = 0;
    int welcomeSlot = -1;
    int viewSlot = -1;
    bool rewind = false;
    bool finished = false;
    bool loadingMap = false;
};
PacketDemoControl packetDemo;
void failPacketDemo(std::string error)
{
    netClosePacketDemo();
    LOG_F(ERROR, "NET demo playback failed: %s", error.c_str());
    packetDemo.state.error = std::move(error);
}
int                          recordSlot          = -1;
bool                         recordNeedsWelcome = false, recordResetClock = false;
bool                         autoRecording = false, autoRecordAttempted = false;
CachedSnapshot               recordingBaseline;
uint64_t                     sentMessages = 0, receivedMessages = 0, malformedMessages = 0, duplicateMessages = 0;
std::deque<CachedSnapshot>   snapshotCache;
std::deque<netwire::Command> commandHistory;
std::deque<Bytes>            pendingClientPackets;
Bytes                        lastWelcome;
struct ClientSnapshotInfo
{
    netwire::Header header;
    uint32_t ack[kMaxPlayers] = {};
    uint16_t mask = 0;
};
ClientSnapshotInfo           lastClientSnapshot;
Bytes                        serverMapBytes, clientMapBytes;
GAMEOPTIONS                  clientMapOptions = {};
netwire::ServerRules          clientServerRules;
int                          clientPresencePlayers = -1;
netvote::Vote                 mapVote;
NetServerVoteAction           voteAction = NetServerVoteAction::Restart;
size_t                       voteMapIndex = 0;
uint32_t                     voteId = 0, voteCaller = 0, voteHeartbeat = 0;
netwire::VoteState            voteState = netwire::VoteState::Idle;
std::string                  voteTarget;
netwire::VoteStatusPayload    clientVote;
netwire::VoteOptionsPayload   clientVoteOptions;
uint32_t                     clientVoteReceived = 0;
struct VoteCooldownEntry { std::string identity; netvote::Cooldown cooldown; };
std::deque<VoteCooldownEntry> voteCooldowns;
uint32_t                     clientMapSize = 0, clientMapProgressTime = 0;
bool                         clientDownloadingMap = false, mapDownloadDisconnected = false;
std::string                  mapDownloadError;
bool                         clientVersionReceived = false;
enum class JoinPolicy { NotReceived, Open, Password };
JoinPolicy                   clientJoinPolicy = JoinPolicy::NotReceived;
#ifndef NETCODE_DISABLE
netjoin::Nonce               clientJoinNonce{};
#endif
std::vector<std::string>      clientVersionError;
struct ClientLevelOverride
{
    int       episode, level;
    LEVELINFO original;
};
std::vector<ClientLevelOverride> clientLevelOverrides;
bool                             clientRegistrySaved = false;
int                              clientEpisodeCount = 0, clientLevelCounts[kMaxEpisodes] = {};
char                             clientEpisodeTitles[kMaxEpisodes][32] = {};
void                             restoreClientLevels()
{
    if (!clientRegistrySaved)
        return;
    for (auto &entry : clientLevelOverrides) gEpisodeInfo[entry.episode].levelsInfo[entry.level] = entry.original;
    for (int n = 0; n < kMaxEpisodes; n++)
    {
        gEpisodeInfo[n].nLevels = clientLevelCounts[n];
        Bstrncpyz(gEpisodeInfo[n].title, clientEpisodeTitles[n], sizeof(gEpisodeInfo[n].title));
    }
    gEpisodeCount = clientEpisodeCount;
    clientLevelOverrides.clear();
    clientRegistrySaved = false;
    MenuSetupEpisodeInfo();
}

#ifndef NETCODE_DISABLE
ENetHost     *host           = nullptr;
ENetPeer     *serverPeer     = nullptr;
netmaster::Server masterServer;
netstun::Client stun;
struct StunLookup
{
    std::mutex mutex;
    bool done = false;
    std::vector<neturi::Endpoint> names;
    std::vector<ENetAddress> endpoints;
    std::string error;
};
std::shared_ptr<StunLookup> stunLookup;
std::vector<neturi::Endpoint> stunLookupNames;
bool stunLookupRetry = false;
uint32_t stunLookupFailedAt = 0;
std::string stunSetupError, stunLastStatus, stunLastError, serverPublicEndpoint, advertisedPublicEndpoint;
int stunEndpointColorIndex = 0;
constexpr char PublicEndpointScheme[] = "netblood://";
#ifdef __EMSCRIPTEN__
constexpr uint32_t kBrowserStunPollInterval = 250;
uint32_t browserStunLastPoll = 0;
uint16_t browserStunLastPort = 0;
std::string browserLocalEndpoint;
bool browserBridgeManagesGameSpy = false;
uint32_t browserLastHostStatus = 0;
#endif

netmaster::ServerInfo masterServerInfo()
{
    netmaster::ServerInfo info;
    info.name = serverName;
    info.players = netServerHumanPlayerCount();
    info.maxPlayers = gInitialNetPlayers;
    info.passworded = netServerHasPassword();
    switch (gGameOptions.nGameType)
    {
    case kGameTypeCoop: info.mode = "Co-op"; break;
    case kGameTypeBloodBath: info.mode = "Bloodbath"; break;
    case kGameTypeTeams: info.mode = "Teams"; break;
    }
    if (gGameStarted)
    {
        const char *map = gGameOptions.zLevelName;
        for (const char *ch = map; *ch; ++ch)
            if (*ch == '/' || *ch == '\\')
                map = ch + 1;
        info.map = map;
    }
    else
        info.map = "Lobby";
    return info;
}

int interceptServerDatagram(ENetHost *owner, void *)
{
    if (gDedicated)
    {
        int const handled = netrcon::intercept(owner);
        if (handled) return handled;
    }
    int const handled = stun.intercept(owner);
    return handled ? handled : masterServer.intercept(owner, masterServerInfo);
}

std::string numericAddress(ENetAddress address)
{
    char text[64];
    if (enet_address_get_host_ip(&address, text, sizeof(text)) != 0) return {};
    const unsigned char* bytes = address.host.s6_addr;
    bool mapped = bytes[10] == 255 && bytes[11] == 255;
    for (int n = 0; n < 10; ++n) mapped &= bytes[n] == 0;
    if (mapped) Bsnprintf(text, sizeof(text), "%u.%u.%u.%u", bytes[12], bytes[13], bytes[14], bytes[15]);
    return text;
}

std::string numericEndpoint(const ENetAddress& address)
{
    std::string const name = numericAddress(address);
    if (name.empty()) return {};
    return (name.find(':') == std::string::npos ? name : "[" + name + "]") + ":" + std::to_string(address.port);
}

void resolveStunLookup(std::shared_ptr<StunLookup> const& lookup)
{
    std::vector<ENetAddress> endpoints;
    std::string error;
#ifdef _WIN32
    // Disconnect can release ENet's Winsock reference while DNS is blocked.
    // This worker owns a separate reference until all resolver calls finish.
    WSADATA data;
    bool const networkingReady = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    if (!networkingReady) error = "Cannot initialize Windows networking for STUN DNS lookup.";
#else
    bool const networkingReady = true;
#endif
    if (networkingReady)
    {
        for (auto& name : lookup->names)
        {
            ENetAddress address = {};
            if (enet_address_set_host(&address, &name.host[0]) == 0)
            {
                address.port = name.port;
                endpoints.push_back(address);
            }
        }
    }
#ifdef _WIN32
    if (networkingReady) WSACleanup();
#endif
    std::lock_guard<std::mutex> lock(lookup->mutex);
    lookup->endpoints = std::move(endpoints);
    lookup->error = std::move(error);
    lookup->done = true;
}

#ifdef _WIN32
unsigned __stdcall runStunLookup(void* argument)
#else
void* runStunLookup(void* argument)
#endif
{
    std::unique_ptr<std::shared_ptr<StunLookup>> owner(static_cast<std::shared_ptr<StunLookup>*>(argument));
    resolveStunLookup(*owner);
#ifdef _WIN32
    return 0;
#else
    return nullptr;
#endif
}

void beginStunLookup(uint32_t now)
{
    if (stunLookup || stunLookupNames.empty() || !host) return;
    auto lookup = std::make_shared<StunLookup>();
    lookup->names = stunLookupNames;
    auto* argument = new (std::nothrow) std::shared_ptr<StunLookup>(lookup);
    bool started = false;
    if (argument)
    {
        // std::thread throws on creation failure, but this game is built with
        // -fno-exceptions. These APIs report exhaustion without terminating it.
#ifdef _WIN32
        uintptr_t const thread = _beginthreadex(nullptr, 0, runStunLookup, argument, 0, nullptr);
        started = thread != 0;
        if (started) CloseHandle(reinterpret_cast<HANDLE>(thread));
#else
        pthread_attr_t attributes;
        if (pthread_attr_init(&attributes) == 0)
        {
            if (pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED) == 0)
            {
                pthread_t thread;
                started = pthread_create(&thread, &attributes, runStunLookup, argument) == 0;
            }
            pthread_attr_destroy(&attributes);
        }
#endif
    }
    if (started)
    {
        stunLookup = std::move(lookup);
        stunLookupRetry = false;
    }
    else
    {
        delete argument;
        stunSetupError = "Cannot start STUN DNS worker. Retrying in 30 seconds; direct connections remain available.";
        stunLookupRetry = true;
        stunLookupFailedAt = now;
    }
}

std::string currentStunStatus()
{
#ifdef __EMSCRIPTEN__
    if (netIsServer())
        return serverPublicEndpoint.empty() ? "no public address from the browser bridge" : "mapped by the browser bridge";
#endif
    if (stunLookup) return stunSetupError.empty() ? "resolving STUN servers" : "retrying STUN DNS lookup";
    if (stunLookupRetry) return "STUN DNS unavailable (retry pending)";
    if (!stunSetupError.empty()) return "STUN discovery unavailable";
    return stun.status();
}

std::string currentStunError() { return stunSetupError.empty() ? stun.error() : stunSetupError; }

void startStun()
{
#ifdef __EMSCRIPTEN__
    browserStunLastPoll = timerGetTicks() - kBrowserStunPollInterval;
#else
    if (!netIsServer() || !*gNetStunServer || !Bstrcasecmp(gNetStunServer, "off")) return;
    std::vector<neturi::Endpoint> names;
    if (!Bstrcasecmp(gNetStunServer, "auto"))
    {
        for (const char* name : { "stun.l.google.com", "stun1.l.google.com", "stun2.l.google.com" })
        {
            neturi::Endpoint endpoint;
            endpoint.host = name;
            endpoint.port = 19302;
            names.push_back(endpoint);
        }
    }
    else
    {
        neturi::Endpoint endpoint;
        std::string error;
        if (!stunEndpoint(gNetStunServer, endpoint, error))
        {
            stunSetupError = error;
            return;
        }
        names.push_back(endpoint);
    }
    uint32_t const now = timerGetTicks();
    if (!stun.start(host, now))
    {
        stunSetupError = stun.error();
        return;
    }
    // DNS can take seconds when offline. The worker owns only its result; it
    // never touches the game/socket, and disconnect need not wait for the OS.
    stunLookupNames = std::move(names);
    beginStunLookup(now);
#endif
}

void updateStun()
{
#ifdef __EMSCRIPTEN__
    if (!netIsServer()) return;
    uint32_t const now = timerGetTicks();
    if (now - browserStunLastPoll < kBrowserStunPollInterval) return;
    browserStunLastPoll = now;

    ENetAddress local{}, mapped{};
    bool const available = browserNetGetHostAddresses(host->socket, local, mapped);
    browserLocalEndpoint = available ? numericEndpoint(local) : "";
    uint16_t const port = available ? mapped.port : 0;
    masterServer.setPublicPort(port);
    if (port)
    {
        if (browserStunLastPort && browserStunLastPort != port)
            stunEndpointColorIndex = (stunEndpointColorIndex + 1) % kNetStunEndpointColors;
        browserStunLastPort = port;
        serverPublicEndpoint = PublicEndpointScheme + numericEndpoint(mapped);
    }
    else
        serverPublicEndpoint.clear();
#else
    uint32_t const now = timerGetTicks();
    if (stunLookupRetry && now - stunLookupFailedAt >= 30000) beginStunLookup(now);
    if (stunLookup)
    {
        auto lookup = stunLookup;
        std::lock_guard<std::mutex> lock(lookup->mutex);
        if (lookup->done)
        {
            std::string error = lookup->error;
            if (lookup->endpoints.empty())
            {
                if (error.empty()) error = "Could not resolve STUN servers.";
                error += " Retrying in 30 seconds; direct connections remain available.";
            }
            else stun.configure(lookup->endpoints, now, error);
            stunSetupError = error;
            stunLookupRetry = !error.empty();
            if (stunLookupRetry) stunLookupFailedAt = now;
            stunLookup.reset();
        }
    }
    stun.pump(now);
    ENetAddress observed;
    unsigned portChanges = 0;
    std::string discovered = stun.discoveredAddress(observed, &portChanges) ? numericEndpoint(observed) : "";
    // The master list uses IPv4 endpoints. An IPv6 mapping says nothing
    // about the corresponding public IPv4 port.
    if (netIsServer()) masterServer.setPublicPort(!discovered.empty() && discovered.front() != '[' ? observed.port : 0);
    if (!discovered.empty()) discovered.insert(0, PublicEndpointScheme);
    if (serverPublicEndpoint != discovered)
    {
        serverPublicEndpoint = discovered;
        stunEndpointColorIndex = portChanges % kNetStunEndpointColors;
        if (!discovered.empty()) LOG_F(INFO, "NET STUN discovered %s (incoming reachability is not verified)", discovered.c_str());
    }
    std::string const status = currentStunStatus();
    if (stunLastStatus != status)
    {
        if (stun.active() || stunLookup || !stunSetupError.empty()) LOG_F(INFO, "NET STUN %s", status.c_str());
        stunLastStatus = status;
    }
    std::string const error = currentStunError();
    if (stunLastError != error)
    {
        if (!error.empty()) LOG_F(WARNING, "NET STUN: %s", error.c_str());
        stunLastError = error;
    }
#endif
}
constexpr int ControlChannel = 0, CommandChannel = 1, SnapshotChannel = 2;
// Negotiating a fourth channel identifies peers that understand live presence
// counts. Their messages still use the ordered control channel after Welcome.
constexpr int kPresenceChannelCount = 4;
#endif
uint16_t playerMask()
{
    uint16_t mask = 0;
    for (int p = 0; p < kMaxPlayers; p++)
        if (slots[p].active)
            mask |= uint16_t(1u << p);
    return mask;
}
uint16_t activeBotMask()
{
    uint16_t mask = 0;
    for (int p = 0; p < kMaxPlayers; ++p)
        if (slots[p].bot && slots[p].active) mask |= uint16_t(1u << p);
    return mask;
}
int activeBotCount()
{
    return std::count_if(std::begin(slots), std::end(slots), [](const ClientSlot& client) { return client.bot; });
}
void rebuildRoster()
{
    connecthead  = -1;
    numplayers   = 0;
    int previous = -1;
    for (int p = 0; p < kMaxPlayers; p++)
    {
        connectpoint2[p] = -1;
        if (!slots[p].active)
            continue;
        if (previous < 0)
            connecthead = p;
        else
            connectpoint2[previous] = p;
        previous = p;
        numplayers++;
    }
    gNetPlayers = numplayers;
}
const Bytes *findSnapshot(uint32_t id)
{
    for (auto &c : snapshotCache)
        if (c.id == id)
            return &c.state;
    return nullptr;
}
void cacheSnapshot(uint32_t id, const Bytes &data)
{
    snapshotCache.push_back({ id, data });
    size_t bytes = 0;
    for (auto &c : snapshotCache) bytes += c.state.size();
    while (snapshotCache.size() > 64 || bytes > 64u * 1024u * 1024u)
    {
        bytes -= snapshotCache.front().state.size();
        snapshotCache.pop_front();
    }
}
GINPUT toInput(const netwire::Command &c)
{
    GINPUT i           = {};
    i.syncFlags.byte   = c.sync;
    i.forward          = c.forward;
    i.q16turn          = netwire::normalizeTurn(c.turn);
    i.strafe           = c.strafe;
    i.buttonFlags.byte = c.buttons;
    i.keyFlags.word    = c.keys;
    i.useFlags.byte    = c.use;
    i.newWeapon        = c.weapon;
    i.q16mlook         = c.mlook;
    return i;
}
netwire::Command fromInput(const GINPUT &i, uint32_t sequence)
{
    netwire::Command c;
    c.sequence = sequence;
    c.sync     = i.syncFlags.byte & 63;
    c.forward  = ClipRange(i.forward, -2048, 2048);
    c.turn     = netwire::normalizeTurn(i.q16turn);
    c.strafe   = ClipRange(i.strafe, -2048, 2048);
    c.buttons  = i.buttonFlags.byte & 63;
    c.keys     = i.keyFlags.word & ~0x7000;
    c.use      = i.useFlags.byte & 15;
    c.weapon   = unsigned(i.newWeapon) < netwire::WeaponCount ? i.newWeapon : 0;
    c.mlook    = ClipRange(i.q16mlook, -(127 << 14), 127 << 14);
    return c;
}
Bytes envelope(uint32_t type, const Bytes &body)
{
    netwire::Header h;
    h.type       = type;
    h.session    = session;
    h.generation = mapGeneration;
    h.sequence   = ++sendSequence;
    return netwire::encode(h, body);
}
#ifndef NETCODE_DISABLE
void ENET_CALLBACK releaseMapPacket(void *opaque)
{
    auto *packet = static_cast<ENetPacket *>(opaque);
    auto *window = static_cast<std::shared_ptr<MapWindow> *>(packet->userData);
    --(*window)->pendingPackets;
    delete window;
}
bool sendTo(ENetPeer *peer, uint32_t type, const Bytes &body, bool reliable = true, std::shared_ptr<MapWindow> window = {})
{
    if (!peer)
        return false;
    Bytes wire = envelope(type, body);
    if (wire.empty())
        return false;
    const int   channel = type == netwire::Commands ? CommandChannel : type == netwire::Snapshot && !reliable ? SnapshotChannel : ControlChannel;
    enet_uint32 flags   = reliable ? ENET_PACKET_FLAG_RELIABLE : ENET_PACKET_FLAG_UNRELIABLE_FRAGMENT;
    ENetPacket *packet  = enet_packet_create(wire.data(), wire.size(), flags);
    if (!packet)
        return false;
    if (window)
    {
        auto *reference = new (std::nothrow) std::shared_ptr<MapWindow>(window);
        if (!reference)
        {
            enet_packet_destroy(packet);
            return false;
        }
        ++window->pendingPackets;
        packet->userData = reference;
        packet->freeCallback = releaseMapPacket;
    }
    if (enet_peer_send(peer, channel, packet) < 0)
    {
        enet_packet_destroy(packet);
        return false;
    }
    sentMessages++;
    return true;
}
void updatePresencePlayers()
{
    int const players = netServerHumanPlayerCount();
    netwire::Writer writer;
    for (auto& client : slots)
    {
        if (!client.peer || !client.ready || client.pendingDrop || client.peer->channelCount < kPresenceChannelCount
            || client.sentPresencePlayers == players) continue;
        if (writer.data.empty()) writer.u8(uint8_t(players));
        if (sendTo(client.peer, netwire::PresencePlayers, writer.data)) client.sentPresencePlayers = players;
    }
}
bool sendAutoAimPreference(uint8_t mode)
{
    netwire::Writer writer;
    netwire::writeAutoAimPreference(writer, clientSlotGeneration, mode);
    return sendTo(serverPeer, netwire::AutoAimPreference, writer.data);
}
void sendReject(ENetPeer *peer, const char *why)
{
    // disconnect_later still permits queued incoming traffic. Once rejected,
    // a peer cannot retry Hello or finish admission on this connection.
    for (auto& client : slots)
        if (client.peer == peer) client.rejected = true;
    netwire::Writer w;
    w.text(why, 160);
    sendTo(peer, netwire::Reject, w.data);
    enet_peer_disconnect_later(peer, 1);
}

bool rconPlayerConnected(const ClientSlot& client)
{
    return client.peer && client.admitted && !client.rejected && !client.pendingDrop;
}

std::string rconStatus()
{
    auto const info = masterServerInfo();
    auto const count = std::count_if(std::begin(slots), std::end(slots), rconPlayerConnected);
    char const* mode = gGameOptions.nGameType == kGameTypeCoop ? "coop"
        : gGameOptions.nGameType == kGameTypeTeams ? "teams" : "bloodbath";
    std::string reply = "OK status\nmap=" + info.map + " mode=" + mode
        + " players=" + std::to_string(count) + " maxplayers=" + std::to_string(info.maxPlayers);
    for (int p = 0; p < kMaxPlayers; ++p)
    {
        if (!rconPlayerConnected(slots[p])) continue;
        reply += "\nslot=" + std::to_string(p) + " name=\"";
        for (const char* ch = gProfile[p].name; *ch; ++ch)
        {
            if (*ch == '\\' || *ch == '"') reply += '\\';
            reply += static_cast<unsigned char>(*ch) < 32 || *ch == 127 ? ' ' : *ch;
        }
        reply += '"';
    }
    return reply;
}

std::string rconKick(const std::string& target)
{
    if (target.empty() || target.find_first_not_of("0123456789") != std::string::npos)
        return "Error: Usage: kick <slot>";
    auto const slot = std::strtoul(target.c_str(), nullptr, 10);
    if (slot >= kMaxPlayers || !rconPlayerConnected(slots[slot]))
        return "Error: No connected player in that slot.";

    auto& client = slots[slot];
    sendReject(client.peer, "Kicked by a server administrator.");
    client.ready = client.pendingReady = false;
    client.pendingDrop = true;
    LOG_F(INFO, "NET RCON kicked slot=%lu", slot);
    return "OK kicked slot=" + std::to_string(slot);
}

std::string executeRconCommand(const std::vector<std::string>& args)
{
    if (args.empty()) return "Error: Missing command.";
    auto const& command = args[0];
    if (command == "status")
        return args.size() == 1 ? rconStatus() : "Error: Usage: status";
    if (command == "kick")
        return args.size() == 2 ? rconKick(args[1]) : "Error: Usage: kick <slot>";

    NetServerVoteAction action;
    if (command == "next") action = NetServerVoteAction::Next;
    else if (command == "restart") action = NetServerVoteAction::Restart;
    else if (command == "shuffle") action = NetServerVoteAction::Shuffle;
    else if (command == "map") action = NetServerVoteAction::Map;
    else return "Error: Unknown command. Available commands: status, kick, map, next, shuffle, restart.";

    if (command == "map" && args.size() != 2) return "Error: Usage: map <mapname>";
    if (command != "map" && args.size() != 1) return "Error: Usage: " + command;
    std::string error;
    if (!netServerApplyRconAction(action, args.size() == 2 ? args[1] : std::string(), error))
        return "Error: " + error;
    return "OK " + command + " map=" + gGameOptions.zLevelName;
}

void sendPublicEndpoint(ENetPeer* peer)
{
    netwire::Writer writer;
    writer.text(serverPublicEndpoint, 300);
    sendTo(peer, netwire::PublicEndpoint, writer.data);
}

void updatePublicEndpoint()
{
    if (!netIsServer() || serverPublicEndpoint == advertisedPublicEndpoint) return;
    for (const auto& client : slots)
        if (client.ready || client.pendingReady) sendPublicEndpoint(client.peer);
    advertisedPublicEndpoint = serverPublicEndpoint;
}
bool sendConnectionPacket(ENetPeer *peer, Bytes wire)
{
    if (!peer || wire.empty()) return false;
    ENetPacket *packet = enet_packet_create(wire.data(), wire.size(), ENET_PACKET_FLAG_RELIABLE);
    if (!packet) return false;
    if (enet_peer_send(peer, ControlChannel, packet) < 0)
    {
        enet_packet_destroy(packet);
        return false;
    }
    ++sentMessages;
    return true;
}
void sendServerVersion(ENetPeer *peer)
{
    netcompat::ServerInfo info;
    info.build = s_buildRev;
    info.build.resize(std::min(info.build.size(), netcompat::MaxBuild));
    for (char& ch : info.build)
        if (static_cast<unsigned char>(ch) < 32 || static_cast<unsigned char>(ch) > 126) ch = '?';
    sendConnectionPacket(peer, netcompat::encodeServerInfo(info));
}
void rejectClientVersion(ENetPeer *peer, uint32_t clientVersion)
{
    char reason[161];
    Bsnprintf(reason, sizeof(reason), "Your client uses network version %u; this server requires %u. %s",
        clientVersion, netwire::Version, clientVersion < netwire::Version
            ? "Please update your game and reconnect."
            : "Ask the server administrator to update, or use a matching game version.");
    LOG_F(WARNING, "NET rejected client version client=%u required=%u: %s", clientVersion, netwire::Version, reason);
    // Diagnostic-only framing in the client's advertised protocol lets older
    // decoders read the rejection without accepting any older gameplay packets.
    sendConnectionPacket(peer, netcompat::encodeReject(clientVersion ? clientVersion : netwire::Version, reason));
    enet_peer_disconnect_later(peer, 1);
}

void rejectObsoleteJoin(ENetPeer* peer, uint32_t clientProtocol)
{
    LOG_F(WARNING, "NET rejected client without secure join negotiation");
    sendConnectionPacket(peer, netcompat::encodeReject(clientProtocol ? clientProtocol : netwire::Version,
                                                        netpassword::UpgradeClientReason));
    enet_peer_disconnect_later(peer, 1);
}
#endif
netscoreboard::State collectScoreboard()
{
    if (intermission.active) return intermission.scoreboard;
    netscoreboard::State state;
    uint64_t const now = static_cast<uint64_t>(timerGetFractionalTicks());
    for (int p = 0; p < kMaxPlayers; ++p)
    {
        auto const& client = slots[p];
        if ((!client.active && !client.admitted) || client.pendingDrop) continue;
        netscoreboard::Row row;
        row.slot = p;
        row.generation = client.generation;
        row.name = gProfile[p].name;
        row.name.resize(std::min(row.name.size(), netscoreboard::MaxName));
        for (char& c : row.name) if (static_cast<unsigned char>(c) < 32 || c == 127) c = ' ';
        row.score = client.active ? gPlayer[p].fragCount : 0;
        row.livesRemaining = netCoopLifeLimit() ? client.coopLives.remaining() : -1;
        row.downed = netCoopLifeLimit() && client.coopDowned;
        row.giveUpTicks = row.downed ? client.coopGiveUpTicks : 0;
        row.team = client.active && gGameOptions.nGameType == kGameTypeTeams ? gPlayer[p].teamId & 1 : netscoreboard::NoTeam;
        row.elapsedMinutes = netscoreboard::joinedMinutes(now, client.joinedAtMillis);
        if (client.country)
        {
            row.country += static_cast<char>(client.country >> 8);
            row.country += static_cast<char>(client.country & 255);
        }
#ifndef NETCODE_DISABLE
        if (client.peer) row.pingMs = std::min(client.peer->roundTripTime, netscoreboard::MaxPingMs);
#endif
        state.rows.push_back(row);
    }
    return state;
}
void sendScoreboard(int p)
{
    scoreboard = collectScoreboard();
#ifndef NETCODE_DISABLE
    if (p >= 0 && p < kMaxPlayers && slots[p].peer)
    {
        netwire::Writer writer;
        if (netscoreboard::writeState(writer, scoreboard)) sendTo(slots[p].peer, netwire::Scoreboard, writer.data);
    }
#else
    UNREFERENCED_PARAMETER(p);
#endif
}
void updateScoreboard()
{
    if (!netIsServer() || !gGameStarted || !ready2send || gStartNewGame || !mapGeneration) return;
    uint32_t const now = timerGetTicks();
    if (!scoreboardDirty && uint32_t(now - scoreboardHeartbeat) < 1000) return;
    scoreboard = collectScoreboard();
    netwire::Writer writer;
    if (!netscoreboard::writeState(writer, scoreboard)) return;
#ifndef NETCODE_DISABLE
    for (auto const& client : slots)
        if (client.admitted && !client.pendingDrop) sendTo(client.peer, netwire::Scoreboard, writer.data);
#endif
    if (netDemoIsRecording() && !recordNeedsWelcome && recordSlot >= 0 && slots[recordSlot].active)
        netDemoRecordPacket(serverTick, envelope(netwire::Scoreboard, writer.data));
    scoreboardHeartbeat = now;
    scoreboardDirty = false;
}
bool recordScoreboardBaseline(bool checkpointOnly)
{
    if (netIsServer()) scoreboard = collectScoreboard();
    netwire::Writer writer;
    if (!netscoreboard::writeState(writer, scoreboard)) return false;
    netwire::Header header;
    header.type = netwire::Scoreboard;
    header.session = session;
    header.generation = mapGeneration;
    // Sequence zero provides the current board when recording starts mid-map.
    return netDemoRecordPacket(serverTick, netwire::encode(header, writer.data), false, checkpointOnly);
}
uint32_t presentationClock()
{
    auto const &demo = packetDemo.state;
    if (!demo.active)
        return timerGetTicks();
    return uint32_t(demo.position / demo.tickRate) * 1000u
        + uint32_t(demo.position % demo.tickRate) * 1000u / demo.tickRate;
}
netintermission::State currentIntermission()
{
    auto state = intermission;
    uint32_t const elapsed = presentationClock() - intermissionReceived;
    state.remainingMs = elapsed >= state.remainingMs ? 0 : state.remainingMs - elapsed;
    return state;
}
void sendIntermission(int p)
{
#ifndef NETCODE_DISABLE
    if (p >= 0 && p < kMaxPlayers && slots[p].peer)
    {
        netwire::Writer writer;
        if (netintermission::writeState(writer, currentIntermission()))
            sendTo(slots[p].peer, netwire::Intermission, writer.data);
    }
#else
    UNREFERENCED_PARAMETER(p);
#endif
}
void publishIntermission(bool force = false)
{
    if (!netIsServer() || !intermission.active || gStartNewGame || !mapGeneration) return;
    uint32_t const now = timerGetTicks();
    if (!force && uint32_t(now - intermissionHeartbeat) < 1000) return;
    for (int p = 0; p < kMaxPlayers; ++p)
        if (slots[p].admitted && !slots[p].pendingDrop) sendIntermission(p);
    if (netDemoIsRecording() && !recordNeedsWelcome && recordSlot >= 0 && slots[recordSlot].active)
    {
        netwire::Writer writer;
        if (netintermission::writeState(writer, currentIntermission()))
            netDemoRecordPacket(serverTick, envelope(netwire::Intermission, writer.data));
    }
    intermissionHeartbeat = now;
}
bool recordIntermissionBaseline(bool checkpointOnly)
{
    if (!intermission.active) return true;
    netwire::Writer writer;
    if (!netintermission::writeState(writer, currentIntermission())) return false;
    netwire::Header header;
    header.type = netwire::Intermission;
    header.session = session;
    header.generation = mapGeneration;
    return netDemoRecordPacket(serverTick, netwire::encode(header, writer.data), false, checkpointOnly);
}
const char* cinematicKind(netcinematic::Kind kind)
{
    return kind == netcinematic::Kind::Outro ? "outro" : kind == netcinematic::Kind::Map ? "map" : "intro";
}
int cinematicRemaining(const netcinematic::State& state)
{
    unsigned mask = state.participants & ~state.done;
    int count = 0;
    for (; mask; mask >>= 1) count += mask & 1;
    return count;
}
void stopLocalCinematic(bool resumeMusic = false)
{
    if (gDedicated) return;
    bool const wasActive = localCinematicId != 0;
    // A newly admitted client can draw the waiting screen before it is in
    // the participant mask. Restore that screen's palette on disconnect too.
    credCinematicEnd();
    localCinematicId = localCinematicStart = 0;
    localCinematicFinished = localCinematicOpened = false;
    cinematicSkip.reset();
    if (wasActive)
    {
        gInput = gNetInput = {};
        ctrlClearAllInput();
        if (resumeMusic && gGameStarted && !gStartNewGame)
        {
            ambInit();
            levelTryPlayMusicOrNothing(gGameOptions.nEpisode, gGameOptions.nLevel);
        }
    }
}
void showCinematicState(const netcinematic::State& state)
{
    if (clientCinematic.id != state.id || !state.active)
        stopLocalCinematic(!state.active);
    clientCinematic = state;
}
uint16_t cinematicParticipants()
{
    uint16_t mask = 0;
    for (int p = 0; p < kMaxPlayers; ++p)
        if (!slots[p].bot && !slots[p].pendingDrop && (slots[p].active || slots[p].admitted)) mask |= 1u << p;
    return mask;
}
void sendCinematicState(int p)
{
    if (!serverCinematic.id) return;
    if (p == myconnectindex && !gDedicated)
    {
        showCinematicState(serverCinematic);
        return;
    }
#ifndef NETCODE_DISABLE
    netwire::Writer w;
    if (netcinematic::writeState(w, serverCinematic))
        sendTo(slots[p].peer, netwire::CinematicState, w.data);
#endif
}
void publishCinematicState()
{
    LOG_F(INFO, "NET cinematic id=%u state=%s kind=%s participants=%u done=%u remaining=%d",
          serverCinematic.id, serverCinematic.active ? "active" : "end", cinematicKind(serverCinematic.descriptor.kind),
          unsigned(serverCinematic.participants), unsigned(serverCinematic.done), cinematicRemaining(serverCinematic));
    for (int p = 0; p < kMaxPlayers; ++p)
        if (slots[p].active || slots[p].admitted) sendCinematicState(p);
}
void startQueuedCinematic(uint16_t participants)
{
    serverCinematic = {};
    if (!++nextCinematicId) ++nextCinematicId;
    serverCinematic.id = nextCinematicId;
    serverCinematic.active = true;
    serverCinematic.participants = participants;
    serverCinematic.descriptor = std::move(cinematicQueue.front());
    cinematicQueue.pop_front();
    cinematicBarrier.start(serverCinematic.id, participants);
}
void updateServerCinematic()
{
    if (!netIsServer() || !serverCinematic.active || gStartNewGame) return;
    uint16_t const participants = cinematicParticipants();
    cinematicBarrier.updateParticipants(participants);
    bool changed = serverCinematic.participants != participants || serverCinematic.done != cinematicBarrier.done();
    serverCinematic.participants = participants;
    serverCinematic.done = cinematicBarrier.done();
    if (cinematicBarrier.complete())
    {
        if (!cinematicQueue.empty() && participants)
            startQueuedCinematic(participants);
        else
        {
            cinematicQueue.clear();
            cinematicBarrier.reset();
            serverCinematic.active = false;
            serverCinematic.participants = serverCinematic.done = 0;
            nextTickTime = timerGetTicks();
            lastSnapshotTick = 0;
            for (auto& c : slots) { c.commands = {}; c.lastInput = {}; c.lastInputTime = 0; c.lastViewValid = false; }
        }
        changed = true;
    }
    if (changed) publishCinematicState();
}
std::string cinematicRelativePath(std::string path)
{
    std::replace(path.begin(), path.end(), '\\', '/');
    while (path.compare(0, 2, "./") == 0) path.erase(0, 2);
    if ((!path.empty() && path[0] == '/') || path.find(':') != std::string::npos)
        path.erase(0, path.find_last_of('/') + 1);
    return path;
}
void appendCinematic(std::deque<netcinematic::Descriptor>& queue, const LevelCinematic& scene, netcinematic::Kind kind)
{
    netcinematic::Descriptor descriptor;
    descriptor.video = cinematicRelativePath(scene.video);
    descriptor.audio = cinematicRelativePath(scene.audio);
    descriptor.audioResource = scene.audioResource;
    descriptor.kind = kind;
    if (netcinematic::validDescriptor(descriptor)) queue.push_back(std::move(descriptor));
    else LOG_F(WARNING, "NET ignoring invalid cinematic path: %s", scene.video.c_str());
}
void finishLocalCinematic(const char* reason)
{
    localCinematicFinished = true;
    localCinematicOpened = false;
    credCinematicEnd();
    cinematicSkip.reset();
    LOG_F(INFO, "NET cinematic local id=%u state=waiting reason=%s", localCinematicId, reason);
    if (netIsServer())
        cinematicBarrier.markDone(localCinematicId, myconnectindex);
#ifndef NETCODE_DISABLE
    else if (!demoPlayback)
    {
        netwire::Writer w;
        netcinematic::Done done;
        done.slotGeneration = clientSlotGeneration;
        done.id = localCinematicId;
        if (netcinematic::writeDone(w, done)) sendTo(serverPeer, netwire::CinematicDone, w.data);
    }
#endif
}
int serverAutoAim()
{
    return gDedicated ? netServerSettings().autoAim : listenAutoAim;
}
int serverSpawnProtectionSeconds()
{
    return gDedicated ? netServerSettings().spawnProtectionSeconds : listenSpawnProtectionSeconds;
}
void clearSpawnProtection(int player)
{
    auto& slot = slots[player];
    if (!slot.spawnProtectionEnd) return;
    slot.spawnProtectionEnd = 0;
    if (gPlayer[player].pSprite)
        spriteextSetSpawnProtection(spriteext[gPlayer[player].nSprite], 0);
    lastSnapshotTick = 0;
}
int serverPlayerAutoAim(int player)
{
    if (slots[player].bot) return 0;
    int const mode = serverAutoAim();
    if (mode != kNetAutoAimUnset) return mode;
    return !gDedicated && player == myconnectindex ? ClipRange(gAutoAim, 0, 3) : slots[player].autoAimPreference;
}
int serverPlayerSkill()
{
    return gGameOptions.nGameType == kGameTypeCoop ? int(gGameOptions.nDifficulty) : 2;
}
void ensureServerPlayerName(int player)
{
    if (gProfile[player].name[0]) return;
    static_assert(kMaxPlayers <= 100, "Automatic player names must cover every slot");
    for (int number = 0; number < 100; ++number)
    {
        char candidate[8];
        Bsnprintf(candidate, sizeof(candidate), "Caleb%02d", number);
        bool available = true;
        for (int other = 0; other < kMaxPlayers; ++other)
        {
            auto const& client = slots[other];
            // Reserve names during content checks and map loading as well as
            // gameplay. Unused slots can still contain an old profile.
            if (other == player || client.pendingDrop
                || !(client.active || client.admitted || client.contentOffered)) continue;
            if (!Bstrcasecmp(candidate, gProfile[other].name))
            {
                available = false;
                break;
            }
        }
        if (!available) continue;
        Bstrncpyz(gProfile[player].name, candidate, sizeof(gProfile[player].name));
        scoreboardDirty = true;
        LOG_F(INFO, "NET assigned player name slot=%d name=%s", player, candidate);
        return;
    }
}

void enforceServerProfiles()
{
    for (int p = 0; p < kMaxPlayers; ++p)
    {
        gProfile[p].nAutoAim = serverPlayerAutoAim(p);
        gProfile[p].skill = serverPlayerSkill();
    }
}
void balanceTeams()
{
    if (!netIsServer() || gGameOptions.nGameType != kGameTypeTeams || !ready2send || gStartNewGame)
        return;
    netteams::Roster roster{};
    for (int p = 0; p < kMaxPlayers; ++p)
    {
        if (!slots[p].active || slots[p].pendingDrop) continue;
        roster[p].active = true;
        roster[p].team = unsigned(gPlayer[p].teamId);
        roster[p].joinOrder = slots[p].joinOrder;
        slots[p].team = gPlayer[p].teamId;
    }
    for (int p; (p = netteams::selectBalancePlayer(roster)) >= 0;)
    {
        int const previous = int(roster[p].team), team = 1 - previous;
        // Select by join age before checking death: wait for this newest
        // player, never substitute an older teammate who died first.
        // Rebuilding the roster each tick cancels/reselects a pending move
        // when joins or departures change which team needs balancing.
        if (!playerChangeTeam(&gPlayer[p], team)) break;
        roster[p].team = unsigned(team);
        slots[p].team = team;
        lastSnapshotTick = 0;
        LOG_F(INFO, "NET team balance slot=%d from=%d to=%d join_order=%llu", p, previous, team,
              (unsigned long long)slots[p].joinOrder);
        char message[160];
        Bsnprintf(message, sizeof(message), "%s moved to %s team to balance teams", gProfile[p].name, team ? "Red" : "Blue");
        viewSetMessage(message, 10);
    }
}
netwire::ServerRules serverRules()
{
    netwire::ServerRules rules;
    rules.maxPlayers = gInitialNetPlayers;
    int const aim = serverAutoAim();
    rules.usePlayerAutoAim = aim == kNetAutoAimUnset;
    rules.autoAim = rules.usePlayerAutoAim ? 1 : aim;
    rules.mapVoteEnabled = netServerSettings().mapVoteEnabled;
    rules.coopLives = netCoopLifeLimit();
    if (gDedicated)
    {
        auto const& settings = netServerSettings();
        rules.timeLimitMinutes = settings.timeLimitMinutes;
        rules.scoreLimit = settings.scoreLimit;
        rules.rotationIndex = uint32_t(settings.rotationIndex);
        rules.rotationCount = uint32_t(settings.rotationCount);
        if (gGameOptions.nGameType == kGameTypeBloodBath)
        {
            rules.allowHolsterWeapon = settings.holsterWeapon;
            rules.allowChaseView = settings.chaseView;
        }
    }
    return rules;
}
const char* voteActionName(uint32_t action)
{
    return action == 1 ? "map" : action == 2 ? "restart" : action == 3 ? "next" : action == 4 ? "shuffle" : "none";
}
bool readyVoter(int p)
{
    if (!gGameStarted || !ready2send || p < 0 || p >= kMaxPlayers || !slots[p].active || !slots[p].ready || slots[p].pendingDrop) return false;
    if (!gDedicated && p == myconnectindex) return true;
#ifndef NETCODE_DISABLE
    return slots[p].peer != nullptr;
#else
    return false;
#endif
}
bool humanPlayerReady(int p)
{
    return p >= 0 && p < kMaxPlayers && slots[p].active && slots[p].ready && !slots[p].bot && !slots[p].pendingDrop;
}
int firstReadyHumanPlayer()
{
    for (int p = connecthead; p >= 0; p = connectpoint2[p])
        if (humanPlayerReady(p)) return p;
    return -1;
}
bool chatRecipient(int sender, int recipient, bool teamOnly)
{
    if (!humanPlayerReady(sender) || !humanPlayerReady(recipient)) return false;
    if (!teamOnly) return true;
    if (gGameOptions.nGameType == kGameTypeCoop) return true;
    return gGameOptions.nGameType == kGameTypeTeams
        && unsigned(gPlayer[sender].teamId) < 2
        && gPlayer[sender].teamId == gPlayer[recipient].teamId;
}
void showChat(int sender, const std::string& message, bool teamOnly)
{
    char text[320];
    Bsnprintf(text, sizeof(text), "%s%s: %s", teamOnly ? "[TEAM] " : "", gProfile[sender].name, message.c_str());
    // Chat has already been routed to its recipients. In particular, a listen
    // host must never rebroadcast private text through viewSetMessage's event hook.
    OSD_Printf("%s\n", text);
    gGameMessageMgr.Add(text, 15, 10, MESSAGE_PRIORITY_NORMAL);
    LOG_F(INFO, "NET chat channel=%s sender=%d text=%s", teamOnly ? "team" : "all", sender, message.c_str());
}
bool routeChat(int sender, const std::string& message, bool teamOnly)
{
    if (!gGameStarted || gStartNewGame || !humanPlayerReady(sender)
        || (teamOnly && !netTeamChatAvailable())) return false;
    netchat::Message chat;
    chat.sender = unsigned(sender);
    chat.text = message;
    netwire::Writer writer;
    if (!netchat::writeMessage(writer, chat)) return false;
    uint32_t const type = teamOnly ? netwire::TeamChat : netwire::Chat;
    unsigned recipients = 0;
    for (int p = 0; p < kMaxPlayers; ++p)
    {
        if (!chatRecipient(sender, p, teamOnly)) continue;
        recipients |= 1u << p;
        if (!gDedicated && p == myconnectindex) showChat(sender, message, teamOnly);
#ifndef NETCODE_DISABLE
        else sendTo(slots[p].peer, type, writer.data);
#endif
    }
    // Keep team chat private in automatic dedicated recordings, which can be
    // shared by all players. Other recordings use the original recipient.
    if (netDemoIsRecording() && !recordNeedsWelcome && (!teamOnly || !gDedicated || !autoRecording)
        && chatRecipient(sender, recordSlot, teamOnly))
        netDemoRecordPacket(serverTick, envelope(type, writer.data));
    LOG_F(INFO, "NET chat routed channel=%s sender=%d recipients=%02x", teamOnly ? "team" : "all", sender, recipients);
    return recipients != 0;
}
netwire::VoteStatusPayload voteStatus(int recipient)
{
    uint32_t const now = timerGetTicks();
    netwire::VoteStatusPayload status;
    status.state = voteState;
    if (voteState != netwire::VoteState::Idle)
    {
        status.id = voteId;
        status.action = voteAction == NetServerVoteAction::Map ? 1 : voteAction == NetServerVoteAction::Restart ? 2
            : voteAction == NetServerVoteAction::Next ? 3 : 4;
        status.target = voteTarget;
        status.caller = voteCaller;
        status.remainingMs = mapVote.remaining(now);
        status.eligible = mapVote.eligibleCount();
        status.yes = mapVote.yesCount();
        status.no = mapVote.noCount();
        status.required = mapVote.requiredCount();
        if (recipient >= 0 && recipient < kMaxPlayers)
        {
            status.voted = mapVote.hasVoted(recipient, slots[recipient].generation);
            status.canVote = mapVote.active() && readyVoter(recipient) && !status.voted
                && mapVote.eligible(recipient, slots[recipient].generation) && status.remainingMs;
        }
    }
    if (recipient >= 0 && recipient < kMaxPlayers) status.cooldownMs = slots[recipient].voteCooldown.remaining(now);
    return status;
}
netwire::VoteOptionsPayload voteOptions(bool requested)
{
    netwire::VoteOptionsPayload options;
    options.enabled = netServerSettings().mapVoteEnabled;
    options.listRequested = requested;
    options.maps = netServerVoteMaps();
    if (!options.maps.empty()) options.actions |= 1;
    if (options.enabled && (gGameOptions.nGameType == kGameTypeCoop
        || gGameOptions.nGameType == kGameTypeBloodBath || gGameOptions.nGameType == kGameTypeTeams))
        options.actions |= 2;
    if (options.enabled && gGameOptions.nGameType == kGameTypeTeams) options.actions |= 8;
    if (options.enabled && gGameOptions.nGameType == kGameTypeCoop)
    {
        size_t index = 0;
        std::string error;
        if (netServerResolveVote(NetServerVoteAction::Next, "", index, error)) options.actions |= 4;
    }
    return options;
}
void logVoteStatus(const netwire::VoteStatusPayload& status)
{
    LOG_F(INFO, "NET vote active=%d id=%u eligible=%u yes=%u no=%u required=%u remaining_ms=%u action=%s target=%s can_vote=%u voted=%u cooldown_ms=%u",
          int(status.state == netwire::VoteState::Active), status.id, status.eligible, status.yes, status.no,
          status.required, status.remainingMs, voteActionName(status.action), status.target.c_str(), status.canVote, status.voted, status.cooldownMs);
}
void showVoteStatus(const netwire::VoteStatusPayload& status)
{
    bool const changed = status.id != clientVote.id || status.state != clientVote.state
        || status.yes != clientVote.yes || status.no != clientVote.no;
    clientVote = status;
    clientVoteReceived = presentationClock();
    if (changed || !status.notice.empty()) logVoteStatus(status);
    if (status.rejected) LOG_F(INFO, "NET vote rejected: %s", status.notice.c_str());
    if (!status.notice.empty()) viewSetMessage(status.notice.c_str(), 10);
    if (changed && status.state >= netwire::VoteState::Passed)
    {
        const char* result = status.state == netwire::VoteState::Passed ? "passed" : status.state == netwire::VoteState::Failed ? "failed" : "cancelled";
        LOG_F(INFO, "NET vote result=%s id=%u eligible=%u yes=%u no=%u required=%u", result, status.id,
              status.eligible, status.yes, status.no, status.required);
        if (status.notice.empty())
        {
            char message[128];
            Bsnprintf(message, sizeof(message), "%s vote %s: %u yes, %u no (%u yes required)",
                      status.action == 4 ? "Team shuffle" : "Map", result, status.yes, status.no, status.required);
            viewSetMessage(message, 10);
        }
    }
}
void showVoteOptions(const netwire::VoteOptionsPayload& options)
{
    clientVoteOptions = options;
    if (!options.listRequested) return;
    LOG_F(INFO, "NET vote options enabled=%u actions=%u maps=%u", options.enabled, options.actions, unsigned(options.maps.size()));
    if (!options.enabled) OSD_Printf("Voting is disabled by the server.\n");
    else
    {
        if (options.actions & 1) OSD_Printf("callvote map <name>: choose a map from the server's rotation.\n");
        if (options.actions & 2) OSD_Printf("callvote restart: restart the current map with fresh scores.\n");
        if (options.actions & 4) OSD_Printf("callvote next: advance to the next co-op level.\n");
        if (options.actions & 8) OSD_Printf("callvote shuffle: shuffle teams and restart the current map.\n");
        if (!options.actions) OSD_Printf("No voting actions are available for this game mode.\n");
    }
    for (size_t n = 0; n < options.maps.size(); ++n)
        LOG_F(INFO, "NET vote map index=%u name=%s", unsigned(n), options.maps[n].c_str());
}
void sendVoteStatus(int p, const std::string& notice = {}, bool rejected = false)
{
    netwire::VoteStatusPayload status = voteStatus(p);
    status.notice = notice.substr(0, 160);
    status.rejected = rejected;
    if (!gDedicated && p == myconnectindex) showVoteStatus(status);
#ifndef NETCODE_DISABLE
    else if (p >= 0 && p < kMaxPlayers && slots[p].peer)
    {
        netwire::Writer w;
        if (netwire::writeVoteStatus(w, status)) sendTo(slots[p].peer, netwire::VoteStatus, w.data);
    }
#endif
}
void sendVoteOptions(int p, bool requested = false)
{
    auto options = voteOptions(requested);
    if (!gDedicated && p == myconnectindex) showVoteOptions(options);
#ifndef NETCODE_DISABLE
    else if (p >= 0 && p < kMaxPlayers && slots[p].peer)
    {
        netwire::Writer w;
        if (netwire::writeVoteOptions(w, options)) sendTo(slots[p].peer, netwire::VoteOptions, w.data);
    }
#endif
}
void broadcastVote(const std::string& notice = {})
{
    logVoteStatus(voteStatus(-1));
    for (int p = 0; p < kMaxPlayers; ++p) if (readyVoter(p)) sendVoteStatus(p, notice);
    if (netDemoIsRecording() && !recordNeedsWelcome && recordSlot >= 0 && slots[recordSlot].active)
    {
        auto status = voteStatus(recordSlot);
        status.notice = notice.substr(0, 160);
        netwire::Writer w;
        if (netwire::writeVoteStatus(w, status)) netDemoRecordPacket(serverTick, envelope(netwire::VoteStatus, w.data));
    }
    voteHeartbeat = timerGetTicks();
}
void rejectVote(int p, const std::string& reason)
{
    LOG_F(INFO, "NET vote rejected: %s", reason.c_str());
    sendVoteStatus(p, reason, true);
}
void rememberVoteCooldown(int p)
{
    uint32_t const now = timerGetTicks();
    auto const& identity = slots[p].voteIdentity;
    for (auto it = voteCooldowns.begin(); it != voteCooldowns.end();)
        if (it->cooldown.ready(now) || it->identity == identity) it = voteCooldowns.erase(it);
        else ++it;
    if (identity.empty()) return; // Local listen-server player stays in its slot.
    if (voteCooldowns.size() >= 128) voteCooldowns.pop_front();
    voteCooldowns.push_back({identity, slots[p].voteCooldown});
}
void cancelVote(const char* reason)
{
    if (!mapVote.active()) return;
    voteState = netwire::VoteState::Cancelled;
    LOG_F(INFO, "NET vote result=cancelled id=%u eligible=%u yes=%u no=%u required=%u", voteId,
          mapVote.eligibleCount(), mapVote.yesCount(), mapVote.noCount(), mapVote.requiredCount());
    // End its clock before serializing the terminal state; retain the tally.
    mapVote.cancel(true);
    broadcastVote(reason);
}
void updateVote()
{
    if (!netIsServer() || !mapVote.active()) return;
    if (netIntermissionActive())
    {
        cancelVote("Vote cancelled because the match has ended");
        return;
    }
    if (gStartNewGame || (gGameOptions.uGameFlags & kGameFlagContinuing))
    {
        cancelVote("Vote cancelled because the server is changing levels");
        return;
    }
    uint32_t const now = timerGetTicks();
    auto const result = mapVote.poll(now);
    if (result != netvote::Result::NoResult)
    {
        std::string error;
        bool const passed = result == netvote::Result::Passed;
        bool const applied = passed && netServerApplyVote(voteAction, voteMapIndex, error);
        voteState = applied ? netwire::VoteState::Passed : passed ? netwire::VoteState::Cancelled : netwire::VoteState::Failed;
        const char* outcome = applied ? "passed" : passed ? "cancelled" : "failed";
        LOG_F(INFO, "NET vote result=%s id=%u eligible=%u yes=%u no=%u required=%u", outcome, voteId,
              mapVote.eligibleCount(), mapVote.yesCount(), mapVote.noCount(), mapVote.requiredCount());
        std::string notice = voteAction == NetServerVoteAction::Shuffle ? "Team shuffle vote " : "Map vote ";
        notice += outcome;
        if (!error.empty()) notice += ": " + error;
        broadcastVote(notice);
    }
    else if (uint32_t(now - voteHeartbeat) >= 1000) broadcastVote();
}
void handleVoteRequest(int p, const netwire::VoteRequestPayload& request)
{
    updateVote(); // Expire before accepting a ballot from this service batch.
    if (!readyVoter(p)) { rejectVote(p, "Join the current map before voting"); return; }
    if (request.command == netwire::VoteCommand::List) { sendVoteOptions(p, true); return; }
    if (request.command == netwire::VoteCommand::QueryStatus) { sendVoteStatus(p, "Vote status"); return; }
    if (netIntermissionActive()) { rejectVote(p, "The match has ended; wait for the next map"); return; }
    if (!netServerSettings().mapVoteEnabled) { rejectVote(p, "Voting is disabled by the server"); return; }
    if (gStartNewGame || (gGameOptions.uGameFlags & kGameFlagContinuing))
    { rejectVote(p, "The server is changing levels"); return; }
    uint32_t const now = timerGetTicks();
    if (request.command == netwire::VoteCommand::Yes || request.command == netwire::VoteCommand::No)
    {
        if (!mapVote.active() || request.id != voteId) { rejectVote(p, "No matching vote is active"); return; }
        if (!mapVote.eligible(p, slots[p].generation)) { rejectVote(p, "You joined after this vote started and cannot vote in it"); return; }
        if (mapVote.hasVoted(p, slots[p].generation)) { rejectVote(p, "You have already voted"); return; }
        if (!mapVote.cast(now, p, slots[p].generation, request.command == netwire::VoteCommand::Yes))
        { rejectVote(p, "The voting period has ended"); return; }
        broadcastVote();
        return;
    }
    if (mapVote.active()) { rejectVote(p, "Another vote is already in progress"); return; }
    if (!slots[p].voteCooldown.ready(now))
    {
        char reason[128];
        Bsnprintf(reason, sizeof(reason), "Wait %u seconds before calling another vote", (slots[p].voteCooldown.remaining(now) + 999) / 1000);
        rejectVote(p, reason); return;
    }
    NetServerVoteAction action = request.command == netwire::VoteCommand::Map ? NetServerVoteAction::Map
        : request.command == netwire::VoteCommand::Restart ? NetServerVoteAction::Restart
        : request.command == netwire::VoteCommand::Shuffle ? NetServerVoteAction::Shuffle : NetServerVoteAction::Next;
    size_t index = 0;
    std::string error;
    if (!netServerResolveVote(action, request.map, index, error)) { rejectVote(p, error); return; }
    netvote::Roster roster{};
    for (int n = 0; n < kMaxPlayers; ++n) if (readyVoter(n)) roster[n] = slots[n].generation;
    if (!mapVote.start(now, roster, p, slots[p].generation)) { rejectVote(p, "Could not start vote"); return; }
    voteAction = action;
    voteMapIndex = index;
    voteCaller = p;
    if (!++voteId) voteId = 1;
    voteState = netwire::VoteState::Active;
    voteTarget = action == NetServerVoteAction::Map ? netServerVoteMaps()[index]
        : action == NetServerVoteAction::Restart ? "current level"
        : action == NetServerVoteAction::Shuffle ? "shuffle teams and restart level" : "next level";
    slots[p].voteCooldown.accept(now);
    rememberVoteCooldown(p);
    broadcastVote(action == NetServerVoteAction::Shuffle
        ? "Team shuffle vote started (30 seconds; use vote yes or vote no)"
        : "Map vote started (30 seconds; use vote yes or vote no)");
}
bool recordVoteBaseline(bool checkpointOnly)
{
    auto status = netIsServer() ? voteStatus(recordSlot) : clientVote;
    auto options = netIsServer() ? voteOptions(false) : clientVoteOptions;
    options.listRequested = 0;
    status.notice.clear(); status.rejected = 0;
    if (!netIsServer())
    {
        uint32_t const elapsed = presentationClock() - clientVoteReceived;
        status.remainingMs -= std::min(elapsed, status.remainingMs);
        status.cooldownMs -= std::min(elapsed, status.cooldownMs);
    }
    netwire::Writer a, b;
    if (!netwire::writeVoteOptions(a, options) || !netwire::writeVoteStatus(b, status)) return false;
    netwire::Header h; h.session = session; h.generation = mapGeneration;
    h.type = netwire::VoteOptions;
    if (!netDemoRecordPacket(serverTick, netwire::encode(h, a.data), false, checkpointOnly)) return false;
    h.type = netwire::VoteStatus;
    return netDemoRecordPacket(serverTick, netwire::encode(h, b.data), false, checkpointOnly);
}
void configureStart(const GAMEOPTIONS &options)
{
    gPacketStartGame                 = {};
    gPacketStartGame.version         = netwire::Version;
    gPacketStartGame.gameType        = options.nGameType;
    gPacketStartGame.difficulty      = options.nDifficulty;
    gPacketStartGame.monsterSettings = options.nMonsterSettings;
    gPacketStartGame.weaponSettings  = options.nWeaponSettings;
    gPacketStartGame.itemSettings    = options.nItemSettings;
    gPacketStartGame.respawnSettings = options.nRespawnSettings;
    gPacketStartGame.episodeId       = options.nEpisode;
    gPacketStartGame.levelId         = options.nLevel;
    gPacketStartGame.weaponsV10x     = options.weaponsV10x;
    gPacketStartGame.bFriendlyFire   = options.bFriendlyFire;
    gPacketStartGame.bPlayerKeys     = options.bPlayerKeys;
    gPacketStartGame.userMap         = options.szUserMap[0] != 0;
    Bstrncpyz(gPacketStartGame.userMapName, options.szUserMap, sizeof(gPacketStartGame.userMapName));
}
// A server's custom-map registry can differ from the client's registry: the
// old levelAddUserMap helper appends a local slot and does not set szUserMap.
// Bootstrap therefore identifies the map by its authoritative filename, then
// binds its local metadata to the server's explicit episode/level indices.
// StartLevel can use that slot without appending/reindexing it a second time.
bool prepareClientLevel(const GAMEOPTIONS &options)
{
    if (!options.zLevelName[0] || options.nEpisode < 0 || options.nEpisode >= kMaxEpisodes || options.nLevel < 0 || options.nLevel >= kMaxLevels)
        return false;
    if (!clientRegistrySaved)
    {
        clientRegistrySaved = true;
        clientEpisodeCount  = gEpisodeCount;
        for (int n = 0; n < kMaxEpisodes; n++)
        {
            clientLevelCounts[n] = gEpisodeInfo[n].nLevels;
            Bstrncpyz(clientEpisodeTitles[n], gEpisodeInfo[n].title, sizeof(clientEpisodeTitles[n]));
        }
    }
    EPISODEINFO &episode = gEpisodeInfo[options.nEpisode];
    LEVELINFO   &level   = episode.levelsInfo[options.nLevel];
    const bool cachedMap = netMapResolve(options.zLevelName) != options.zLevelName;
    if (Bstrcasecmp(level.Filename, options.zLevelName) || cachedMap)
    {
        bool saved = false;
        for (auto &entry : clientLevelOverrides)
            if (entry.episode == options.nEpisode && entry.level == options.nLevel)
            {
                saved = true;
                break;
            }
        if (!saved)
            clientLevelOverrides.push_back({ options.nEpisode, options.nLevel, level });
        // A maximal map name may need a new four-byte .DEF extension.
        char definition[BMAX_PATH + 8];
        Bstrncpyz(definition, options.zLevelName, sizeof(definition));
        ChangeExtension(definition, ".DEF");
        // A cached map's canonical name belongs to the server. Do not use it
        // to probe an unrelated local .DEF (including absolute server paths).
        IniFile   metadata(cachedMap ? nullptr : definition);
        LEVELINFO local = {};
        Bstrncpyz(local.Filename, options.zLevelName, sizeof(local.Filename));
        levelLoadMapInfo(&metadata, &local, nullptr);
        level = local;
    }
    if (!episode.nLevels && !episode.title[0])
        Bsnprintf(episode.title, sizeof(episode.title), "Episode %d", options.nEpisode);
    episode.nLevels = std::max(episode.nLevels, options.nLevel + 1);
    gEpisodeCount   = std::max(gEpisodeCount, options.nEpisode + 1);
    MenuSetupEpisodeInfo();
    return true;
}
void failMapDownload(const std::string &reason)
{
    LOG_F(ERROR, "NET map download failed: %s", reason.c_str());
    if (packetDemo.state.active)
    {
        failPacketDemo(reason);
        return;
    }
    netDisconnect();
    gStartNewGame = false;
    mapDownloadError = reason;
    viewSetErrorMessage("Map download failed; see console for details");
}
bool startClientMap()
{
    if (clientDifferentArtGroups &&
        (clientDifferentArtGroups & ~netMapCompatibleArtGroups(clientMapOptions.zLevelName, clientMapCRC)))
    {
        failMapDownload(kIncompatibleMapArtwork);
        return false;
    }
    if (!prepareClientLevel(clientMapOptions))
    {
        failMapDownload("Invalid map filename or level indices");
        return false;
    }
    gGameOptions = clientMapOptions;
    configureStart(clientMapOptions);
    gPacketStartGame.userMap = 0;
    gStartNewGame = true;
    clientDownloadingMap = false;
    Bytes().swap(clientMapBytes);
    return true;
}
#ifndef NETCODE_DISABLE
void requestMapWindow()
{
    netwire::Writer w;
    netwire::MapRequestPayload request = {clientSlotGeneration, clientMapCRC, uint32_t(clientMapBytes.size())};
    if (netwire::writeMapRequest(w, request))
        sendTo(serverPeer, netwire::RequestMap, w.data);
}
#endif
void initializeCoopLives(int p)
{
    auto& client = slots[p];
    client.coopLives.reset(netCoopLifeLimit());
    client.coopDowned = false;
    client.coopGiveUpTicks = 0;
    if (!netCoopLifeLimit() || client.voteIdentity.empty()) return;
    for (auto it = coopReconnects.begin(); it != coopReconnects.end(); ++it)
        if (it->identity == client.voteIdentity)
        {
            client.coopLives = it->lives;
            client.coopDowned = it->downed;
            coopReconnects.erase(it);
            LOG_F(INFO, "NET coop rejoin slot=%d lives=%d", p, client.coopLives.remaining());
            break;
        }
}
void rememberCoopLives(int p)
{
    auto const& client = slots[p];
    if (!netCoopLifeLimit() || !client.admitted || client.voteIdentity.empty()) return;
    // As with map-vote cooldowns, reconnecting with the same address/name must
    // not replenish the budget. Forget this ledger on every new level.
    for (auto it = coopReconnects.begin(); it != coopReconnects.end();)
        if (it->identity == client.voteIdentity) it = coopReconnects.erase(it);
        else ++it;
    if (coopReconnects.size() >= 128) coopReconnects.pop_front();
    coopReconnects.push_back({client.voteIdentity, client.coopLives, client.coopDowned});
}
void announcePlayerConnection(int p, const char* suffix)
{
    std::string message = gProfile[p].name;
    for (char& ch : message)
        if (static_cast<unsigned char>(ch) < 32 || ch == 127) ch = ' ';
    message += suffix;
    viewSetMessage(message.c_str(), 10);
    netMessageBroadcast(message.c_str(), 10);
}
void detachBotWeapons(int p)
{
    // Blood encodes a player's owner ID by slot so it survives respawns.
    // Once a bot leaves, its traps and projectiles must stop scoring for that slot.
    int const owner = actSpriteIdToOwnerId(gPlayer[p].nSprite);
    for (int i = 0; i < kMaxSprites; ++i)
    {
        auto& body = sprite[i];
        if (body.statnum >= kMaxStatus) continue;
        if (body.owner == owner) body.owner = -1;
        if (body.extra > 0 && body.extra < kMaxXSprites && xsprite[body.extra].burnSource == owner)
            xsprite[body.extra].burnSource = -1;
    }
}
void removePlayer(int p)
{
    if (p < 0 || p >= kMaxPlayers)
        return;
    netLagCompensationInvalidatePlayer(p);
    clearSpawnProtection(p);
    rememberCoopLives(p);
    bool const wasBot = slots[p].bot;
    if (slots[p].active && gGameStarted && gPlayer[p].pSprite)
    {
        if (wasBot)
        {
            detachBotWeapons(p);
            if (gPlayer[p].hasFlag & 1) playerDropFlag(&gPlayer[p], kItemFlagA);
            if (gPlayer[p].hasFlag & 2) playerDropFlag(&gPlayer[p], kItemFlagB);
            sfxKillSpriteSounds(gPlayer[p].pSprite);
        }
        seqKill(3, gPlayer[p].pSprite->extra);
        actPostSprite(gPlayer[p].nSprite, kStatFree);
    }
    uint32_t generation = slots[p].generation;
    bool const admitted = slots[p].admitted;
    // Clear acknowledgement ownership before this slot can be reused.
    cinematicBarrier.updateParticipants(cinematicBarrier.participants() & ~(1u << p));
    slots[p]            = ClientSlot();
    slots[p].generation = generation;
    scoreboardDirty = true;
    rebuildRoster();
    if (wasBot)
    {
        lastSnapshotTick = 0;
        LOG_F(INFO, "NET bot removed slot=%d players=%d server_tick=%u", p, numplayers, serverTick);
    }
    else
    {
        if (admitted) announcePlayerConnection(p, " left the server.");
        LOG_F(INFO, "NET disconnected slot=%d players=%d server_tick=%u", p, numplayers, serverTick);
    }
}

bool vacantPlayerSlot(const ClientSlot& client)
{
#ifndef NETCODE_DISABLE
    if (client.peer) return false;
#endif
    return !client.active && !client.pendingDrop;
}

ClientSlot& allocatePlayerSlot(int p)
{
    auto& client = slots[p];
    uint32_t const generation = client.generation + 1;
    client = {};
    client.generation = generation ? generation : 1;
    return client;
}

void startServerPlayer(int p)
{
    if (minimumPlayers && gGameOptions.nGameType == kGameTypeTeams)
    {
        int teams[2] = {};
        for (const auto& client : slots)
            if (client.active && unsigned(client.team) < 2) ++teams[client.team];
        slots[p].team = teams[0] == teams[1] ? p & 1 : int(teams[1] < teams[0]);
    }
    slots[p].active = true;
    rebuildRoster();
    // Hot joins reset personal scores and preserve the existing team totals.
    playerInit(p, 0, false);
    netOnPlayerStarting(p);
    playerStart(p, 1);
}

int newestBotSlot()
{
    int result = -1;
    for (int p = 0; p < kMaxPlayers; ++p)
        if (slots[p].bot && (result < 0 || slots[p].joinOrder > slots[result].joinOrder)) result = p;
    return result;
}

void reconcileBotRoster(int joiningPlayers, bool allowSpawns, bool allowWithoutHumans = false)
{
    if (!minimumPlayers) return;
    int const humans = netServerHumanPlayerCount() + joiningPlayers;
    int const desired = gDedicated && !allowWithoutHumans && humans == 0 ? 0 : std::max(0, minimumPlayers - humans);
    int bots = activeBotCount();
    for (; bots > desired; --bots) removePlayer(newestBotSlot());
    if (!allowSpawns) return;

    for (int p = 0; p < kMaxPlayers && bots < desired; ++p)
    {
        if (!vacantPlayerSlot(slots[p])) continue;
        auto& client = allocatePlayerSlot(p);
        client.bot = client.ready = true;
        client.joinOrder = ++nextJoinOrder;
        client.joinedAtMillis = static_cast<uint64_t>(timerGetFractionalTicks());
        Bsnprintf(gProfile[p].name, sizeof(gProfile[p].name), "[BOT] Caleb%02d", p + 1);
        gProfile[p].nAutoAim = serverPlayerAutoAim(p);
        gProfile[p].nWeaponSwitch = 0;
        gProfile[p].skill = serverPlayerSkill();
        initializeCoopLives(p);
        startServerPlayer(p);
        ++bots;
        scoreboardDirty = true;
        lastSnapshotTick = 0;
        LOG_F(INFO, "NET bot joined slot=%d generation=%u players=%d", p, client.generation, numplayers);
    }
}
#ifndef NETCODE_DISABLE
void sendWelcome(int p)
{
    auto& client = slots[p];
    if (client.rejected)
        return;
    enforceServerProfiles();
    Bytes       state, packed;
    std::string error;
    bool        delta = false;
    if (!gGameStarted || !ready2send || gStartNewGame || !mapGeneration || !netSnapshotCapture(state, playerMask(), error)
        || !netSnapshotPack(state, nullptr, packed, delta, error))
    {
        if (!error.empty())
            LOG_F(ERROR, "NET bootstrap: %s", error.c_str());
        else
            LOG_F(INFO, "NET bootstrap deferred slot=%d started=%d ready=%d changing=%d generation=%u",
                  p, int(gGameStarted), int(ready2send), int(gStartNewGame), mapGeneration);
        return;
    }
    if (client.differentArtGroups &&
        (client.differentArtGroups & ~netMapCompatibleArtGroups(gGameOptions.zLevelName, gGameOptions.uMapCRC)))
    {
        sendReject(client.peer, kIncompatibleMapArtwork);
        return;
    }
    netwire::Writer w;
    w.u32(p);
    w.u32(slots[p].generation);
    w.u32(gGameOptions.uMapCRC);
    // Admission verified this peer's local content. Using its fingerprint
    // also keeps recorded client bootstraps playable with its local files.
    w.u32(client.contentFingerprint);
    w.u32(uint32_t(packed.size()));
    w.bytes(packed.data(), packed.size());
    netwire::writeServerRules(w, serverRules());
    if (!sendTo(slots[p].peer, netwire::Welcome, w.data))
        LOG_F(ERROR, "NET bootstrap send failed slot=%d map_generation=%u", p, mapGeneration);
    else
        LOG_F(INFO, "NET bootstrap sent slot=%d map_generation=%u", p, mapGeneration);
    slots[p].ready       = false;
    slots[p].pendingReady = false;
    sendVoteOptions(p);
    sendVoteStatus(p);
    sendCinematicState(p);
    sendScoreboard(p);
    sendIntermission(p);
    slots[p].snapshotAck = 0;
    slots[p].mapDownloadNext = 0;
    slots[p].mapDownloadStarted = false;
    slots[p].mapRequestPending = false;
    slots[p].mapWindow.reset();
}
void pumpAddonDownloads()
{
    if (!netIsServer()) return;
    for (auto &c : slots)
    {
        if (!c.peer || c.rejected || !c.addonPending || c.addonReady ||
            (c.addonWindow && c.addonWindow->pendingPackets)) continue;
        if (!c.addonWindow) c.addonWindow = std::make_shared<MapWindow>();
        auto const& file = netAddonProfile().files[c.addonFile];
        while (c.addonNext < c.addonEnd)
        {
            Bytes bytes;
            std::string error;
            if (!netaddon::readChunk(netAddonSource(c.addonFile), file, c.addonNext,
                                    netaddon::ChunkBytes, bytes, error))
            {
                LOG_F(ERROR, "NET addon upload failed: %s", error.c_str());
                sendReject(c.peer, "Server cannot read an addon file; ask its administrator to check the server log");
                break;
            }
            netwire::Writer writer;
            writer.text(serverAddonTransferId, 32);
            writer.u32(uint32_t(c.addonFile));
            writer.u32(c.addonNext);
            writer.u32(uint32_t(bytes.size()));
            writer.bytes(bytes.data(), bytes.size());
            if (!sendTo(c.peer, netwire::AddonData, writer.data, true, c.addonWindow))
                break;
            c.addonNext += uint32_t(bytes.size());
        }
        c.addonPending = !c.rejected && c.addonNext < c.addonEnd;
    }
}
void pumpMapDownloads()
{
    if (!netIsServer() || !gGameStarted || gStartNewGame)
        return;
    for (auto &c : slots)
    {
        // A request acknowledges receipt at the application layer, but is not
        // proof of ENet acknowledgements. Keep at most one transport window
        // queued even if a peer guesses and pipelines later request offsets.
        if (!c.peer || !c.mapRequestPending || c.ready || c.pendingReady || (c.mapWindow && c.mapWindow->pendingPackets))
            continue;
        if (!c.mapWindow)
            c.mapWindow = std::make_shared<MapWindow>();
        while (c.mapDownloadNext < c.mapWindowEnd)
        {
            uint32_t length = std::min(netwire::MapChunkBytes, uint32_t(serverMapBytes.size()) - c.mapDownloadNext);
            netwire::MapDataPayload chunk = {gGameOptions.uMapCRC, uint32_t(serverMapBytes.size()), c.mapDownloadNext,
                                             length, serverMapBytes.data() + c.mapDownloadNext};
            netwire::Writer w;
            if (!netwire::writeMapData(w, chunk) || !sendTo(c.peer, netwire::MapData, w.data, true, c.mapWindow))
                break;
            c.mapDownloadNext += length;
        }
        c.mapRequestPending = c.mapDownloadNext < c.mapWindowEnd;
    }
}
#endif
Bytes snapshotBody(const Bytes &canonical, uint32_t id, uint32_t baseline, const Bytes *base,
                   const uint32_t (&ack)[kMaxPlayers], uint16_t mask)
{
    Bytes       packed;
    std::string error;
    bool        delta = false;
    if (!netSnapshotPack(canonical, base, packed, delta, error))
    {
        LOG_F(ERROR, "NET snapshot encode: %s", error.c_str());
        return {};
    }
    netwire::Writer w;
    w.u32(serverTick);
    w.u32(id);
    w.u32(delta ? baseline : 0);
    for (uint32_t sequence : ack) w.u32(sequence);
    w.u16(mask);
    w.u32(uint32_t(packed.size()));
    w.bytes(packed.data(), packed.size());
    return w.data;
}
Bytes serverSnapshotBody(const Bytes &canonical, uint32_t id, uint32_t baseline, const Bytes *base)
{
    uint32_t ack[kMaxPlayers];
    for (int p = 0; p < kMaxPlayers; p++) ack[p] = slots[p].commands.acknowledged;
    return snapshotBody(canonical, id, baseline, base, ack, playerMask());
}
bool recordLoopBaseline(bool checkpointOnly)
{
    std::vector<Bytes> events;
    netEventsBaseline(events);
    for (auto &event : events)
    {
        netwire::Writer w;
        w.u32(serverTick);
        w.bytes(event.data(), event.size());
        netwire::Header h;
        h.type       = netwire::Event;
        h.session    = session;
        h.generation = mapGeneration;
        // Sequence zero is a replay-only loop baseline, not a received event.
        if (!netDemoRecordPacket(serverTick, netwire::encode(h, w.data), false, checkpointOnly))
            return false;
    }
    return true;
}
bool recordPresentationBaseline(bool checkpointOnly = false)
{
    return recordLoopBaseline(checkpointOnly) && recordVoteBaseline(checkpointOnly)
        && recordScoreboardBaseline(checkpointOnly) && recordIntermissionBaseline(checkpointOnly);
}
bool recordCheckpointWelcome(int slot, uint32_t slotGeneration, uint32_t mapCrc, const netwire::ServerRules &rules)
{
    if (!netDemoBeginCheckpoint(serverTick))
        return false;

    netwire::Writer w;
    w.u32(slot);
    w.u32(slotGeneration);
    w.u32(mapCrc);
    w.u32(contentCRC);
    w.u32(0); // The next record is the ordinary full snapshot for this checkpoint.
    w.u32(serverTick);
    netwire::writeServerRules(w, rules);
    netwire::Header h;
    h.type = netwire::Welcome;
    h.session = session;
    h.generation = mapGeneration;
    return netDemoRecordPacket(serverTick, netwire::encode(h, w.data), false, true);
}
bool recordClientSnapshot(const Bytes &canonical)
{
    auto const &snapshot = lastClientSnapshot;
    bool const checkpoint = recordingBaseline.id && netDemoCheckpointDue(serverTick);
    if (checkpoint && !recordCheckpointWelcome(myconnectindex, clientSlotGeneration, clientMapCRC, clientServerRules))
        return false;

    const Bytes *base = recordingBaseline.id && !checkpoint ? &recordingBaseline.state : nullptr;
    Bytes body = snapshotBody(canonical, clientSnapshot, recordingBaseline.id, base, snapshot.ack, snapshot.mask);
    if (body.empty() || !netDemoRecordPacket(serverTick, netwire::encode(snapshot.header, body)))
        return false;
    recordingBaseline.id = clientSnapshot;
    recordingBaseline.state = canonical;
    return !checkpoint || recordPresentationBaseline(true);
}
bool recordServerSnapshot(const Bytes &state, uint32_t id)
{
    if (!netDemoIsRecording())
        return false;
    bool const dedicatedAuto = gDedicated && autoRecording;
    if (recordSlot < 0 || !slots[recordSlot].active
        || (dedicatedAuto && !humanPlayerReady(recordSlot)))
    {
        recordSlot         = dedicatedAuto ? firstReadyHumanPlayer() : connecthead;
        recordNeedsWelcome = true;
    }
    if (recordSlot < 0)
        return true;  // Keep the file open until another viewpoint is available.
    if (recordNeedsWelcome)
    {
        Bytes       packed;
        std::string error;
        bool        delta = false;
        if (!netSnapshotPack(state, nullptr, packed, delta, error))
            return false;
        netwire::Writer w;
        w.u32(recordSlot);
        w.u32(slots[recordSlot].generation);
        w.u32(gGameOptions.uMapCRC);
        w.u32(contentCRC);
        w.u32(packed.size());
        w.bytes(packed.data(), packed.size());
        netwire::writeServerRules(w, serverRules());
        if (!netDemoRecordPacket(serverTick, envelope(netwire::Welcome, w.data), recordResetClock))
            return false;
        recordResetClock = false;
        recordingBaseline.id = 0;
    }
    bool const checkpoint = !recordNeedsWelcome && netDemoCheckpointDue(serverTick);
    if (checkpoint && !recordCheckpointWelcome(recordSlot, slots[recordSlot].generation, gGameOptions.uMapCRC, serverRules()))
        return false;

    // The replay has the previous recorded state even if live peers acknowledged a different one.
    const Bytes *base = recordingBaseline.id && !checkpoint ? &recordingBaseline.state : nullptr;
    Bytes body = serverSnapshotBody(state, id, recordingBaseline.id, base);
    if (body.empty() || !netDemoRecordPacket(serverTick, envelope(netwire::Snapshot, body)))
        return false;
    recordingBaseline.id = id;
    recordingBaseline.state = state;
    bool const needsPresentation = recordNeedsWelcome || checkpoint;
    recordNeedsWelcome = false;
    return !needsPresentation || recordPresentationBaseline(checkpoint);
}
void failContentCheck(std::vector<netassets::Issue> issues, const std::string &reason)
{
    netDisconnect();
    gStartNewGame = false;
    netContentReportShow(std::move(issues), reason);
    viewSetErrorMessage("Game content mismatch. Check the listed files and restart with the server's mod.");
}
void failClientVersion(uint32_t required, const std::string &build)
{
    // Tear down outside the ENet service loop, then retain the error on the
    // pre-game screen until the user starts another connection or leaves it.
    netDisconnect();
    gStartNewGame = false;
    char detail[128];
    Bsnprintf(detail, sizeof(detail), "Your network version: %u. Server requires: %u.", netwire::Version, required);
    if (!required)
        clientVersionError = {"Invalid server version information", "Please update the server and reconnect."};
    else if (netwire::Version < required)
        clientVersionError = {"Your game version is too old", detail, "Please update your game and reconnect."};
    else
        clientVersionError = {"The server uses an older game version", detail,
            "Ask the server administrator to update,", "or use a matching game version."};
    LOG_F(ERROR, "NET version mismatch client=%u required=%u build=%s: %s", netwire::Version, required,
        build.c_str(), clientVersionError.back().c_str());
    viewSetErrorMessage(clientVersionError.front().c_str());
}
void failClientPassword(const std::string& reason)
{
    netDisconnect();
    gStartNewGame = false;
    clientPasswordError = reason;
    viewSetErrorMessage(reason.c_str());
    NetworkPromptPassword(reason.c_str());
}
void failClientJoinAuth(const char* message, const char* help)
{
    netDisconnect();
    gStartNewGame = false;
    clientVersionError = {message, help};
    LOG_F(ERROR, "NET join authentication failed: %s. %s", message, help);
    viewSetErrorMessage(message);
}

#ifndef NETCODE_DISABLE
bool sendClientHello()
{
    netwire::Writer hello;
    hello.u32(contentCRC);
    hello.text(szPlayerName, MAXPLAYERNAME - 1);
    hello.u8(ClipRange(gAutoAim, 0, 3));
    hello.u8(ClipRange(gWeaponSwitch, 0, 3));
    hello.u8(ClipRange(gSkill, 0, 4));
    hello.u32(netassets::ManifestVersion);
    if (clientJoinPolicy == JoinPolicy::Password && gNetPassword[0])
    {
        std::string error;
        if (!netpassword::validate(gNetPassword, error))
        {
            failClientPassword(netpassword::InvalidReason);
            return false;
        }
        auto const proof = netjoin::makeProof(netjoin::Game::NBlood, gNetPassword, clientJoinNonce,
                                              hello.data.data(), hello.data.size());
        hello.u32(netpassword::ProofTag);
        hello.bytes(proof.data(), proof.size());
    }
    if (sendTo(serverPeer, netwire::Hello, hello.data)) return true;
    failClientJoinAuth("Could not send join request", "Reconnect to try again.");
    return false;
}

bool readJoinProof(netwire::Reader reader, netjoin::Proof& proof)
{
    return reader.u32() == netpassword::ProofTag && reader.bytes(proof.data(), proof.size()) && reader.end();
}

const char* verifyJoinPassword(ClientSlot& client, netwire::Reader const& hello)
{
    netjoin::Proof proof;
    if (serverPassword.empty())
    {
        // A proof can be in flight when an administrator clears the password.
        if (hello.end() || (client.joinChallengeOffered && readJoinProof(hello, proof))) return nullptr;
        return netpassword::InvalidReason;
    }
    if (!client.joinChallengeOffered) return netpassword::ChangedReason;
    if (hello.end()) return netpassword::MissingReason;
    if (!readJoinProof(hello, proof)) return netpassword::InvalidReason;
    if (!client.joinChallenge.consume(timerGetTicks(), netjoin::Game::NBlood, serverPassword, hello.data, hello.pos, proof))
        return netpassword::IncorrectReason;
    return nullptr;
}
#endif

void failAddonDownload(std::string reason)
{
    LOG_F(ERROR, "NET addon activation failed: %s", reason.c_str());
    netDisconnect();
    gStartNewGame = false;
    netContentReportShow({}, reason);
    viewSetErrorMessage("Cannot activate the server's addon. See the details on screen or in the console.");
}
#ifndef NETCODE_DISABLE
void writeContentCompatibility(netwire::Writer& writer, const NetContentCompatibility& content)
{
    writer.bytes(content.gameplay.data(), content.gameplay.size());
    for (const auto& group : content.conditionalArt)
        writer.bytes(group.data(), group.size());
}

bool readContentCompatibility(netwire::Reader& reader, NetContentCompatibility& content)
{
    if (!reader.bytes(content.gameplay.data(), content.gameplay.size()))
        return false;
    for (auto& group : content.conditionalArt)
        if (!reader.bytes(group.data(), group.size()))
            return false;
    return true;
}

uint8_t differentArtGroups(const NetContentCompatibility& a, const NetContentCompatibility& b)
{
    uint8_t different = 0;
    for (size_t group = 0; group < a.conditionalArt.size(); ++group)
        if (a.conditionalArt[group] != b.conditionalArt[group])
            different |= 1u << group;
    return different;
}

uint8_t compatibleServerArtGroups()
{
    return netContentUsesStockArtRules() ? netMapCompatibleArtGroups(gGameOptions.zLevelName, gGameOptions.uMapCRC) : 0;
}

bool isArtworkOrEpisode(const netassets::Asset& asset)
{
    return asset.key == "ini:episode" || asset.key.compare(0, 4, "art:") == 0;
}

void collectCosmeticDifferences(const std::vector<netassets::Asset>& required, std::vector<netassets::Issue>& issues)
{
    issues.erase(std::remove_if(issues.begin(), issues.end(), [](const netassets::Issue& issue) {
        return issue.kind != netassets::NotLoaded && netContentKnownEquivalent(&issue.required,
            issue.kind == netassets::Missing ? nullptr : &issue.local);
    }), issues.end());
    for (const auto& asset : netContentManifest())
    {
        if (!isArtworkOrEpisode(asset) || netContentKnownEquivalent(nullptr, &asset))
            continue;
        const auto present = std::find_if(required.begin(), required.end(), [&](const netassets::Asset& other) {
            return asset.key == other.key;
        });
        if (present == required.end())
            issues.push_back({asset, netassets::Extra, {}});
    }
}

bool completeContentCheck(uint32_t fingerprint, unsigned assetCount)
{
    netwire::Writer writer;
    writer.u32(fingerprint);
    if (fingerprint != contentCRC)
        writeContentCompatibility(writer, netContentCompatibility());
    if (!sendTo(serverPeer, netwire::ContentReady, writer.data))
    {
        failContentCheck({}, "The server disconnected during the mod check. Reconnect to try again.");
        return false;
    }
    clientContentChecked = true;
    LOG_F(INFO, "NET content verified assets=%u", assetCount);
    return true;
}

void resolveContentPrompt(bool proceed)
{
    if (!clientContentPrompt)
        return;
    clientContentPrompt = false;
    if (proceed)
        completeContentCheck(clientContentOffer, clientContentAssetCount);
    else
        netDisconnect();
}

bool activateClientAddon(std::string const& directory)
{
    std::vector<std::string> arguments;
    std::string error;
    if (!netAddonResourceArguments(clientAddonProfile, directory, arguments, error) ||
        !netAddonRestartRequest(arguments, gNetAddress, uint16_t(gNetPort), gNetPassword,
                               clientAddonId, clientAddonProfile, directory, error))
    {
        failAddonDownload(error);
        return false;
    }
    LOG_F(INFO, "NET addon restart required profile=%s name=%s", clientAddonId.c_str(), clientAddonProfile.name.c_str());
    // Release the unaffiliated slot before reconnecting after the restart.
    // The restart module retains its notice and private local handoff.
    netDisconnect();
    gStartNewGame = false;
    return true;
}
bool requestAddonWindow()
{
    std::string error;
    // Empty files need no network payload; their declared digest is still checked.
    for (;;)
    {
        clientAddonFile = clientAddonCache.nextMissingFile();
        if (clientAddonFile == clientAddonProfile.files.size())
        {
            if (!clientAddonCache.finish(error)) { failAddonDownload(error); return false; }
            LOG_F(INFO, "NET addon download complete profile=%s bytes=%llu", clientAddonId.c_str(),
                  static_cast<unsigned long long>(clientAddonTotal));
            return activateClientAddon(clientAddonCache.directory());
        }
        if (clientAddonProfile.files[clientAddonFile].size) break;
        if (!clientAddonCache.finishFile(clientAddonFile, error)) { failAddonDownload(error); return false; }
    }
    netwire::Writer writer;
    writer.text(clientAddonTransferId, 32);
    writer.u32(uint32_t(clientAddonFile));
    writer.u32(clientAddonNext);
    clientAddonWindowEnd = uint32_t(std::min(clientAddonProfile.files[clientAddonFile].size,
        uint64_t(clientAddonNext) + netaddon::ChunkBytes * netwire::MapWindowChunks));
    if (!sendTo(serverPeer, netwire::RequestAddon, writer.data))
    {
        failAddonDownload("The server disconnected during addon transfer. Reconnect to try again.");
        return false;
    }
    return true;
}
#endif
struct SnapshotHeader
{
    uint32_t tick, id, baseline, ack[kMaxPlayers] = {};
    uint16_t mask;
    uint32_t length;
};
bool readSnapshotHeader(netwire::Reader &r, bool legacyReplay, SnapshotHeader &snapshot)
{
    snapshot.tick = r.u32();
    snapshot.id = r.u32();
    snapshot.baseline = r.u32();
    int const playerCount = legacyReplay ? kLegacyBloodPlayers : kMaxPlayers;
    for (int p = 0; p < playerCount; ++p) snapshot.ack[p] = r.u32();
    snapshot.mask = legacyReplay ? r.u8() : r.u16();
    snapshot.length = r.u32();
    return r.ok && snapshot.id && snapshot.length == r.size - r.pos;
}
bool readCheckpointSnapshot(const Bytes &packet, const netwire::Header &welcome, uint32_t tick, int slot, Bytes &packed)
{
    netwire::Header h;
    netwire::Reader r(nullptr, 0);
    SnapshotHeader snapshot;
    if (!netwire::decode(packet.data(), packet.size(), h, r) || h.type != netwire::Snapshot
        || h.session != welcome.session || h.generation != welcome.generation
        || !readSnapshotHeader(r, false, snapshot) || snapshot.tick != tick || snapshot.baseline || !(snapshot.mask & (1u << slot)))
        return false;
    packed.assign(r.data + r.pos, r.data + r.size);
    return true;
}
bool acceptClientPacket(const uint8_t *data, size_t size, bool replay, const Bytes *checkpointSnapshot = nullptr)
{
    if (!replay && netcompat::isServerInfo(data, size))
    {
        if (clientVersionReceived || clientContentChecked || clientSnapshotReady) return false;
        netcompat::ServerInfo info;
        if (!netcompat::decodeServerInfo(data, size, info))
        {
            ++malformedMessages;
            failClientVersion(0, {});
            return false;
        }
        LOG_F(INFO, "NET server version required=%u client=%u build=%s", info.requiredProtocol, netwire::Version, info.build.c_str());
        if (info.requiredProtocol != netwire::Version)
        {
            failClientVersion(info.requiredProtocol, info.build);
            return false;
        }
        if (clientJoinPolicy == JoinPolicy::NotReceived)
        {
            failClientJoinAuth("The server does not support secure join negotiation", "Ask the administrator to update the server.");
            return false;
        }
        clientVersionReceived = true;
#ifndef NETCODE_DISABLE
        if (clientTransportConnected && serverPeer) return sendClientHello();
#endif
        return true;
    }
    if (!replay && !clientVersionReceived && !clientContentChecked && !clientSnapshotReady)
    {
        uint32_t protocol = 0;
        std::string reason;
        if (netcompat::decodeReject(data, size, protocol, reason) && protocol != netwire::Version)
        {
            LOG_F(ERROR, "NET rejected by server version=%u: %s", protocol, reason.c_str());
            failClientVersion(protocol, {});
            return false;
        }
    }
    netwire::Header h;
    netwire::Reader r(nullptr, 0);
    const uint32_t protocol = replay ? replayInfo.protocolVersion : netwire::Version;
    const bool legacyReplay = protocol == netwire::LegacyDemoVersion;
    const int playerCount = legacyReplay ? kLegacyBloodPlayers : kMaxPlayers;
    if (!netwire::decode(data, size, h, r, protocol) || (checkpointSnapshot && h.type != netwire::Welcome))
    {
        malformedMessages++;
        return false;
    }
    if (h.type == netwire::JoinChallenge)
    {
#ifndef NETCODE_DISABLE
        if (replay) return false;
        uint8_t const required = r.u8();
        if (clientVersionReceived || clientJoinPolicy != JoinPolicy::NotReceived || required > 1
            || (required && !r.bytes(clientJoinNonce.data(), clientJoinNonce.size())) || !r.end())
        {
            failClientJoinAuth("Invalid server password challenge", "Update the server and reconnect.");
            return false;
        }
        clientJoinPolicy = required ? JoinPolicy::Password : JoinPolicy::Open;
        return true;
#else
        return false;
#endif
    }
    if (h.type == netwire::AddonManifest)
    {
        if (replay || clientAddonReceived || clientContentChecked || !clientVersionReceived ||
            !h.session || (session && session != h.session)) return false;
        uint32_t fingerprint = r.u32();
        std::string error;
        if (!netaddon::decode(r, clientAddonProfile, error))
        {
            ++malformedMessages;
            failAddonDownload("Invalid server addon profile: " + error);
            return false;
        }
#ifndef NETCODE_DISABLE
        session = h.session;
        clientAddonReceived = true;
        clientAddonId = netaddon::identity(clientAddonProfile);
        clientAddonTransferId = netaddon::transferIdentity(clientAddonProfile);
        LOG_F(INFO, "NET addon profile received name=%s files=%u profile=%s", clientAddonProfile.name.c_str(),
              unsigned(clientAddonProfile.files.size()), clientAddonId.c_str());
        if (addonProfileError.empty() && clientAddonId == netaddon::identity(netAddonProfile()))
        {
            netwire::Writer writer;
            writer.text(clientAddonTransferId, 32);
            writer.u32(contentCRC);
            if (fingerprint != contentCRC)
                writer.u32(kCompatibleContentOffer);
            if (!sendTo(serverPeer, netwire::AddonReady, writer.data))
            {
                failAddonDownload("The server disconnected during addon negotiation.");
                return false;
            }
            clientAddonReady = true;
            LOG_F(INFO, "NET addon already active profile=%s local=%08x remote=%08x", clientAddonId.c_str(), contentCRC, fingerprint);
            return true;
        }
        std::string directory;
        if (netAddonFindInstalled(clientAddonProfile, directory, error))
        {
            LOG_F(INFO, "NET addon installed match directory=%s", directory.c_str());
            return activateClientAddon(directory);
        }
        if (!clientAddonCache.begin(clientAddonProfile, error))
        {
            failAddonDownload(error);
            return false;
        }
        clientAddonTotal = clientAddonBytes = 0;
        for (size_t i = 0; i < clientAddonProfile.files.size(); ++i)
        {
            clientAddonTotal += clientAddonProfile.files[i].size;
            if (clientAddonCache.hasFile(i)) clientAddonBytes += clientAddonProfile.files[i].size;
        }
        clientAddonNext = 0;
        clientDownloadingAddon = true;
        clientAddonProgressTime = timerGetTicks();
        LOG_F(INFO, "NET addon download started profile=%s files=%u bytes=%llu cached=%llu", clientAddonId.c_str(),
              unsigned(clientAddonProfile.files.size()), static_cast<unsigned long long>(clientAddonTotal),
              static_cast<unsigned long long>(clientAddonBytes));
        return requestAddonWindow();
#else
        return false;
#endif
    }
    if (h.type == netwire::AddonData)
    {
        if (replay || !clientDownloadingAddon || h.session != session) return false;
        std::string id = r.text(32);
        uint32_t index = r.u32(), offset = r.u32(), length = r.u32();
        std::string error;
        if (!r.ok || id != clientAddonTransferId || index != clientAddonFile || offset != clientAddonNext ||
            !length || length > netaddon::ChunkBytes || length != r.size - r.pos ||
            uint64_t(offset) + length > clientAddonWindowEnd ||
            !clientAddonCache.write(index, offset, r.data + r.pos, length, error))
        {
            ++malformedMessages;
            failAddonDownload(error.empty() ? "Invalid addon transfer chunk" : error);
            return false;
        }
        clientAddonNext += length;
        clientAddonBytes += length;
        clientAddonProgressTime = timerGetTicks();
        if (clientAddonNext == clientAddonProfile.files[index].size)
        {
            if (!clientAddonCache.finishFile(index, error)) { failAddonDownload(error); return false; }
            clientAddonNext = 0;
        }
#ifndef NETCODE_DISABLE
        if (!clientAddonNext || clientAddonNext == clientAddonWindowEnd) return requestAddonWindow();
#endif
        return true;
    }
    if (h.type == netwire::ContentManifest)
    {
        // Content is checked before a map, snapshot, or download can start.
        // This control exchange is deliberately excluded from packet demos.
        if (replay || !clientAddonReady || clientContentChecked || clientContentPrompt || session != h.session)
            return false;
#ifndef NETCODE_DISABLE
        uint32_t fingerprint = r.u32();
        auto prefix = r;
        const bool compatibleOffer = prefix.u32() == kCompatibleContentOffer;
        NetContentCompatibility offered = {};
        uint8_t allowedArtGroups = 0;
        if (compatibleOffer)
        {
            r = prefix;
            allowedArtGroups = r.u8();
            if (fingerprint == contentCRC || !readContentCompatibility(r, offered))
                r.ok = false;
        }
        std::vector<netassets::Asset> required;
        std::string error;
        if (!h.session || !netassets::decodeManifest(r, required, error))
        {
            malformedMessages++;
            failContentCheck({}, "Cannot check the server's mod: invalid asset manifest. Use compatible client and server versions.");
            return false;
        }
        auto issues = netContentDifferences(required);
        LOG_F(INFO, "NET content check local=%08x remote=%08x assets=%u issues=%u", contentCRC, fingerprint,
              unsigned(required.size()), unsigned(issues.size()));
        const bool hasRequiredDifference = std::any_of(issues.begin(), issues.end(), [](const netassets::Issue& issue) {
            return !isArtworkOrEpisode(issue.required);
        });
        if (compatibleOffer && !hasRequiredDifference && offered.gameplay == netContentCompatibility().gameplay)
        {
            const auto different = differentArtGroups(offered, netContentCompatibility());
            if (different && (!netContentUsesStockArtRules() || (different & ~allowedArtGroups)))
            {
                failContentCheck(std::move(issues), kIncompatibleMapArtwork);
                return false;
            }
            clientDifferentArtGroups = different;
            collectCosmeticDifferences(required, issues);
            if (issues.empty())
            {
                LOG_F(INFO, "NET compatible edition data local=%08x remote=%08x", contentCRC, fingerprint);
                return completeContentCheck(fingerprint, unsigned(required.size()));
            }
            clientContentPrompt = true;
            clientContentOffer = fingerprint;
            clientContentAssetCount = unsigned(required.size());
            netContentReportPrompt(std::move(issues), "Game files differ. Multiplayer gameplay is compatible.", resolveContentPrompt);
            return true;
        }
        if (!issues.empty())
        {
            failContentCheck(std::move(issues), "Required mod assets are missing, different, or not loaded. Install and select the server's mod, then restart.");
            return false;
        }
        if (fingerprint != contentCRC)
        {
            LOG_F(ERROR, "NET game content mismatch local=%08x remote=%08x", contentCRC, fingerprint);
            failContentCheck({}, "The listed server files match, but effective game definitions differ. Check extra overrides, mod selection and load order, then restart.");
            return false;
        }
        return completeContentCheck(fingerprint, unsigned(required.size()));
#else
        return false;
#endif
    }
    if (h.type == netwire::Welcome)
    {
        if (!replay && session && h.session != session)
            return false;
        if (!replay && !clientContentChecked)
        {
            failContentCheck({}, "The server did not provide an asset manifest. Update the server to a compatible version.");
            return false;
        }
        if (mapGeneration == h.generation && clientReceived[h.type] && !netwire::newer(h.sequence, clientReceived[h.type]))
        {
            duplicateMessages++;
            return true;
        }
        int      slot           = int(r.u32());
        uint32_t slotGeneration = r.u32(), crc = r.u32(), fingerprint = r.u32(), length = r.u32();
        uint32_t const checkpointTick = checkpointSnapshot ? r.u32() : 0;
        if (fingerprint != contentCRC)
        {
            LOG_F(ERROR, "NET game content mismatch local=%08x remote=%08x", contentCRC, fingerprint);
            return false;
        }
        const bool legacyRules = protocol != netwire::Version;
        auto const rulesBytes = legacyRules ? netwire::LegacyServerRulesBytes : netwire::ServerRulesBytes;
        if (!r.ok || slot < 0 || slot >= playerCount || length > r.size - r.pos || r.size - r.pos - length != rulesBytes
            || (checkpointSnapshot && (length || legacyRules)))
        {
            malformedMessages++;
            return false;
        }
        Bytes       packed(length), canonical;
        std::string error;
        r.bytes(packed.data(), length);
        netwire::ServerRules rules;
        GAMEOPTIONS options = {};
        uint16_t    mask    = 0;
        if (!netwire::readServerRules(r, rules, legacyRules) || !r.end()
            || (checkpointSnapshot && !readCheckpointSnapshot(*checkpointSnapshot, h, checkpointTick, slot, packed))
            || !netSnapshotUnpack(packed, nullptr, canonical, error)
            || !netSnapshotGetOptions(canonical, options, mask, error, legacyReplay))
        {
            LOG_F(ERROR, "NET invalid bootstrap: %s", error.c_str());
            return false;
        }
        if (options.uMapCRC != crc || !options.zLevelName[0])
        {
            malformedMessages++;
            LOG_F(ERROR, "NET bootstrap has an invalid map descriptor");
            return false;
        }
        if (replay && replayFirstWelcome)
        {
            if (!checkpointSnapshot && (replayInfo.mapCrc != crc || replayInfo.localSlot != slot))
            {
                LOG_F(ERROR, "NET demo metadata does not match bootstrap");
                return false;
            }
            replayFirstWelcome = false;
        }
        if (replay)
            packetDemo.welcomeSlot = slot;
        session              = h.session;
        stopLocalCinematic();
        clientCinematic = {};
        mapGeneration        = h.generation;
        clientSlotGeneration = slotGeneration;
        clientMapCRC         = crc;
        clientServerRules    = rules;
        clientPresencePlayers = -1;
        clientVote = {};
        clientVoteOptions = {};
        scoreboard = {};
        intermission = {};
        clientVoteReceived = presentationClock();
        std::fill(std::begin(clientReceived), std::end(clientReceived), 0);
        clientReceived[h.type] = h.sequence;
        myconnectindex         = slot;
        gMe = gView = &gPlayer[slot];
        gViewIndex  = slot;
        connecthead = slot;
        numplayers = gNetPlayers = 1;
        for (int p = 0; p < kMaxPlayers; p++) connectpoint2[p] = -1;
        clientLoaded        = false;
        clientSnapshotReady = false;
        clientSnapshot      = 0;
        commandSequence     = 0;
        commandHistory.clear();
        snapshotCache.clear();
        recordingBaseline.id = 0;
        netPredictReset();
        netEventsReset();
        netMapClear();
        clientMapOptions = options;
        clientMapBytes.clear();
        clientMapSize = 0;
        clientDownloadingMap = mapDownloadDisconnected = false;
        mapDownloadError.clear();
        gStartNewGame = false;
        lastWelcome.assign(data, data + size);
        if (netDemoIsRecording() && !replay)
            netDemoRecordPacket(0, lastWelcome, true);
        serverTick = 0;
        LOG_F(INFO, "NET welcome slot=%d generation=%u map_generation=%u map_crc=%08x", slot, slotGeneration, mapGeneration, crc);
        if (netMapPrepare(options.zLevelName, crc, error))
            return startClientMap();
        if (replay)
        {
            failMapDownload("Map is unavailable for offline playback; join a server with this map first");
            return false;
        }
#ifndef NETCODE_DISABLE
        if (!serverPeer)
        {
            failMapDownload("Server disconnected before map transfer");
            return false;
        }
        clientDownloadingMap = true;
        clientMapProgressTime = timerGetTicks();
        LOG_F(INFO, "NET map download started crc=%08x generation=%u", crc, mapGeneration);
        requestMapWindow();
        return true;
#else
        failMapDownload("Networking is disabled");
        return false;
#endif
    }
    if (h.type == netwire::Reject)
    {
        std::string reason = r.text(160);
        if (r.end())
        {
            LOG_F(ERROR, "NET rejected: %s", reason.c_str());
            if (!replay && reason == netpassword::UpgradeClientReason)
                failClientJoinAuth("The server requires secure password authentication", "Update your game and reconnect.");
            else if (!replay && reason == netpassword::UnavailableReason)
                failClientJoinAuth("Server password authentication is unavailable", "Reconnect to try again later.");
            else if (!replay && netpassword::isRejection(reason))
            {
                if (clientJoinPolicy != JoinPolicy::Password && reason != netpassword::ChangedReason)
                    failClientJoinAuth("The server did not offer password authentication", "Ask the administrator to check the server logs.");
                else
                    failClientPassword(reason);
            }
            else if (!replay && reason == kIncompatibleMapArtwork)
                failContentCheck({}, reason);
            else if (!replay && !clientContentChecked && reason == "Invalid client profile")
                failContentCheck({}, "The server rejected the join format. Update the server and client to compatible versions with mod asset checking.");
            else if (!replay && clientAddonReceived && !clientContentChecked)
                failAddonDownload(reason);
            else if (clientDownloadingMap)
                failMapDownload(reason);
            else
                viewSetErrorMessage(reason.c_str());
        }
        return false;
    }
    if (h.session != session || h.generation != mapGeneration)
    {
        duplicateMessages++;
        return false;
    }
    if (h.type == netwire::MapData)
    {
        if (replay || !clientDownloadingMap)
            return false;
        netwire::MapDataPayload chunk;
        if (!netwire::readMapData(r, chunk) || chunk.mapCRC != clientMapCRC || chunk.offset != clientMapBytes.size()
            || (clientMapSize && chunk.totalBytes != clientMapSize))
        {
            malformedMessages++;
            failMapDownload("Invalid map transfer chunk");
            return false;
        }
        clientMapSize = chunk.totalBytes;
        clientMapBytes.insert(clientMapBytes.end(), chunk.data, chunk.data + chunk.length);
        clientMapProgressTime = timerGetTicks();
        if (clientMapBytes.size() == clientMapSize)
        {
            std::string error;
            if (!netMapInstall(clientMapOptions.zLevelName, clientMapCRC, clientMapBytes, error))
            {
                failMapDownload(error);
                return false;
            }
            LOG_F(INFO, "NET map download complete crc=%08x bytes=%u", clientMapCRC, clientMapSize);
            return startClientMap();
        }
#ifndef NETCODE_DISABLE
        if (clientMapBytes.size() % (netwire::MapChunkBytes * netwire::MapWindowChunks) == 0)
            requestMapWindow();
#endif
        return true;
    }
    if (h.type == netwire::Snapshot)
    {
        if (!clientLoaded)
            return false;
        SnapshotHeader snapshot;
        auto const &[tick, id, baseline, ack, mask, length] = snapshot;
        int const welcomeSlot = replay ? packetDemo.welcomeSlot : myconnectindex;
        if (!readSnapshotHeader(r, legacyReplay, snapshot) || unsigned(welcomeSlot) >= kMaxPlayers
            || !(mask & (1u << welcomeSlot)))
        {
            malformedMessages++;
            return false;
        }
        if (clientSnapshot && !netwire::newer(id, clientSnapshot))
        {
            duplicateMessages++;
            return true;
        }
        const Bytes *base = baseline ? findSnapshot(baseline) : nullptr;
        if (baseline && !base)
        {
#ifndef NETCODE_DISABLE
            if (!replay)
            {
                netwire::Writer w;
                w.u32(0);
                sendTo(serverPeer, netwire::SnapshotAck, w.data, false);
            }
#endif
            return false;
        }
        Bytes       packed(length), canonical;
        std::string error;
        r.bytes(packed.data(), length);
        if (!r.end() || !netSnapshotUnpack(packed, base, canonical, error))
        {
            malformedMessages++;
            LOG_F(WARNING, "NET rejected snapshot: %s", error.c_str());
            return false;
        }
        if (!netSnapshotValidate(canonical, error, legacyReplay))
        {
            malformedMessages++;
            return false;
        }
        netPredictBeforeSnapshot();
        if (!netSnapshotApply(canonical, welcomeSlot, error, legacyReplay))
        {
            malformedMessages++;
            LOG_F(ERROR, "NET apply snapshot: %s", error.c_str());
            return false;
        }
        if (replay && packetDemo.viewSlot >= 0)
        {
            // Validate and install snapshots against the recorded Welcome's
            // slot, then select the playback viewpoint in the installed world.
            int const viewSlot = gPlayer[packetDemo.viewSlot].pSprite ? packetDemo.viewSlot : welcomeSlot;
            if (!packetDemo.state.seeking)
                packetDemo.viewSlot = viewSlot;
            myconnectindex = gViewIndex = viewSlot;
            gMe = gView = &gPlayer[myconnectindex];
        }
        if (!legacyReplay && Bgetenv("NBLOOD_NET_VERIFY_SNAPSHOTS"))
        {
            Bytes roundtrip;
            bool  equal = netSnapshotCapture(roundtrip, mask, error) && roundtrip == canonical;
            LOG_F(INFO, "NET snapshot roundtrip id=%u equal=%d incoming=%08x installed=%08x", id, int(equal), netSnapshotHash(canonical),
                  netSnapshotHash(roundtrip));
        }
        netEventsOnSnapshot();
        bool     initial    = !clientSnapshotReady;
        uint32_t previous   = clientSnapshot;
        clientSnapshot      = id;
        serverTick          = tick;
        clientSnapshotReady = true;
        lastSnapshotTime    = timerGetTicks();
        cacheSnapshot(id, canonical);
        while (!commandHistory.empty() && !netwire::newer(commandHistory.front().sequence, ack[myconnectindex])) commandHistory.pop_front();
        netPredictSnapshot(ack[myconnectindex], tick, initial);
        netLagometerCommandAck(commandHistory.size());
#ifndef NETCODE_DISABLE
        int ping = serverPeer ? int(serverPeer->roundTripTime) : 0;
        if (!replay)
        {
            netwire::Writer w;
            w.u32(id);
            sendTo(serverPeer, netwire::SnapshotAck, w.data, false);
        }
#else
        int ping = 0;
#endif
        netLagometerSnapshot(ping, previous ? int(id - previous - 1) : 0, false, tick, kTicsPerSec);
        if (!replay)
        {
            lastClientSnapshot.header = h;
            lastClientSnapshot.mask = mask;
            std::copy(std::begin(ack), std::end(ack), std::begin(lastClientSnapshot.ack));
            if (netDemoIsRecording())
                recordClientSnapshot(canonical);
        }
        if (initial || id % 30 == 0)
            VLOG_F(LOG_DEBUG, "NET client slot=%d snapshot=%u tick=%u ack=%u baseline=%u hash=%08x", myconnectindex, id, tick,
                   ack[myconnectindex], baseline, netSnapshotHash(canonical));
        return true;
    }
    bool syntheticBaseline = replay && (h.type == netwire::Event || h.type == netwire::VoteStatus || h.type == netwire::VoteOptions
        || h.type == netwire::Scoreboard || h.type == netwire::Intermission) && h.sequence == 0;
    if (!syntheticBaseline && clientReceived[h.type] && !netwire::newer(h.sequence, clientReceived[h.type]))
    {
        duplicateMessages++;
        return true;
    }
    if (h.type == netwire::Intermission)
    {
        netintermission::State state;
        if (!netintermission::readState(r, state)) { malformedMessages++; return false; }
        bool const starting = state.active && !intermission.active;
        intermission = std::move(state);
        intermissionReceived = presentationClock();
        if (starting)
        {
            commandHistory.clear();
            netPredictReset();
            gInput = gNetInput = {};
        }
        if (!syntheticBaseline) clientReceived[h.type] = h.sequence;
        if (netDemoIsRecording() && !replay) netDemoRecordPacket(serverTick, Bytes(data, data + size));
        if (starting) LOG_F(INFO, "NET intermission received remaining_ms=%u", intermission.remainingMs);
        return true;
    }
    if (h.type == netwire::Scoreboard)
    {
        if (!netscoreboard::readState(r, scoreboard)) { malformedMessages++; return false; }
        if (!syntheticBaseline) clientReceived[h.type] = h.sequence;
        if (netDemoIsRecording() && !replay) netDemoRecordPacket(serverTick, Bytes(data, data + size));
        return true;
    }
    if (h.type == netwire::PresencePlayers)
    {
        if (replay) return false;
        uint8_t const players = r.u8();
        if (!r.end() || players == 0 || players > clientServerRules.maxPlayers)
        {
            ++malformedMessages;
            return false;
        }
        clientPresencePlayers = players;
        clientReceived[h.type] = h.sequence;
        return true;
    }
    if (h.type == netwire::PublicEndpoint)
    {
        // Discovery metadata does not belong in recordings and never changes
        // where this client is connected. It is only used for invitations.
        if (replay) return false;
        std::string const uri = r.text(300);
        neturi::Endpoint endpoint;
        std::string error;
        if (!r.end() || (!uri.empty() && (!neturi::parse(uri, endpoint, error)
            || (!neturi::detail::ipv4(endpoint.host) && !neturi::detail::ipv6(endpoint.host)))))
        {
            malformedMessages++;
            return false;
        }
        clientPublicEndpoint = uri;
        clientReceived[h.type] = h.sequence;
        return true;
    }
    if (!syntheticBaseline)
        clientReceived[h.type] = h.sequence;
    if (h.type == netwire::VoteStatus)
    {
        netwire::VoteStatusPayload status;
        if (!netwire::readVoteStatus(r, status)) return false;
        showVoteStatus(status);
        if (netDemoIsRecording() && !replay) netDemoRecordPacket(serverTick, Bytes(data, data + size));
        return true;
    }
    if (h.type == netwire::CinematicState)
    {
        netcinematic::State state;
        if (replay || !netcinematic::readState(r, state)) return false;
        showCinematicState(state);
        // Movies and the remote-viewer barrier are not simulation packets.
        // Packet demos preserve gameplay while omitting these frozen intervals.
        return true;
    }
    if (h.type == netwire::VoteOptions)
    {
        netwire::VoteOptionsPayload options;
        if (!netwire::readVoteOptions(r, options)) return false;
        showVoteOptions(options);
        if (netDemoIsRecording() && !replay) netDemoRecordPacket(serverTick, Bytes(data, data + size));
        return true;
    }
    if (h.type == netwire::Event)
    {
        uint32_t eventTick = r.u32();
        UNREFERENCED_PARAMETER(eventTick);
        if (!r.ok || r.size - r.pos > 1024)
            return false;
        bool ok = netPlayEvent(r.data + r.pos, r.size - r.pos);
        if (ok && netDemoIsRecording() && !replay)
            netDemoRecordPacket(serverTick, Bytes(data, data + size));
        return ok;
    }
    if (h.type == netwire::Chat || h.type == netwire::TeamChat)
    {
        netchat::Message chat;
        bool const teamOnly = h.type == netwire::TeamChat;
        if (teamOnly)
        {
            if (!netchat::readMessage(r, chat)) return false;
        }
        else
        {
            // Preserve public-chat packets in older demos, including the
            // newline used by the legacy frag announcements.
            chat.sender = r.u8();
            chat.text = r.text(240);
            if (!r.end() || chat.sender >= kMaxPlayers) return false;
        }
        showChat(int(chat.sender), chat.text, teamOnly);
        if (netDemoIsRecording() && !replay)
            netDemoRecordPacket(serverTick, Bytes(data, data + size));
        return true;
    }
    if (h.type == netwire::Taunt)
    {
        int taunt = r.u8();
        if (r.end() && taunt < 10)
        {
            sndStartSample(4400 + taunt, 128, 1, 0);
            if (netDemoIsRecording() && !replay)
                netDemoRecordPacket(serverTick, Bytes(data, data + size));
            return true;
        }
    }
    return false;
}
#ifndef NETCODE_DISABLE
void serverReceive(ENetPeer *peer, const uint8_t *data, size_t size)
{
    int slot = -1;
    for (int p = 0; p < kMaxPlayers; p++)
        if (slots[p].peer == peer)
        {
            slot = p;
            break;
        }
    if (slot < 0)
        return;
    ClientSlot     &c = slots[slot];
    if (c.rejected) return;
    netwire::Header h;
    netwire::Reader r(nullptr, 0);
    if (!netwire::decode(data, size, h, r))
    {
        malformedMessages++;
        return;
    }
    if (h.type == netwire::Hello)
    {
        if (c.admitted || c.addonOffered || c.contentOffered)
            return;
        uint32_t fingerprint = r.u32();
        std::string name = r.text(MAXPLAYERNAME - 1);
        int         aim = r.u8(), weapon = r.u8(), skill = r.u8();
        uint32_t capability = r.pos < r.size ? r.u32() : 0;
        if (!r.ok || aim > 3 || weapon > 3 || skill > 4)
        {
            sendReject(peer, "Invalid client profile");
            return;
        }
        if (auto const* reason = verifyJoinPassword(c, r))
        {
            sendReject(peer, reason);
            return;
        }
        c.authenticated = true;
        Bstrncpyz(gProfile[slot].name, name.c_str(), MAXPLAYERNAME);
        ensureServerPlayerName(slot);
        c.autoAimPreference = uint8_t(aim);
        gProfile[slot].nAutoAim      = serverPlayerAutoAim(slot);
        gProfile[slot].nWeaponSwitch = weapon;
        gProfile[slot].skill         = serverPlayerSkill();
        // Rejoining with the same endpoint/name retains the recent cooldown.
        // Ports are intentionally excluded: reconnecting chooses a new port.
        c.voteIdentity.assign(reinterpret_cast<const char*>(&peer->address.host), sizeof(peer->address.host));
        std::string voteName = name;
        for (char& ch : voteName) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
        c.voteIdentity += voteName;
        for (auto const& entry : voteCooldowns)
            if (entry.identity == c.voteIdentity && !entry.cooldown.ready(timerGetTicks())) c.voteCooldown = entry.cooldown;
        if (capability != netassets::ManifestVersion)
        {
            sendReject(peer, "Unsupported asset manifest version; update client and server");
            return;
        }
        if (!addonProfileError.empty() || serverAddonManifest.empty())
        {
            LOG_F(ERROR, "NET cannot provide addon profile: %s", addonProfileError.c_str());
            sendReject(peer, "Server cannot package its addon; ask its administrator to check the server log");
            return;
        }
        netwire::Writer writer;
        writer.u32(contentCRC);
        writer.bytes(serverAddonManifest.data(), serverAddonManifest.size());
        c.addonOffered = true;
        c.contentFingerprint = fingerprint;
        if (!sendTo(peer, netwire::AddonManifest, writer.data))
            sendReject(peer, "Server could not send the addon profile");
        return;
    }
    if (h.type == netwire::RequestAddon)
    {
        if (!c.authenticated || !c.addonOffered || c.addonReady || c.admitted || h.session != session) return;
        std::string id = r.text(32);
        uint32_t index = r.u32(), offset = r.u32();
        if (!r.end() || id != serverAddonTransferId || index >= netAddonProfile().files.size())
        { ++malformedMessages; return; }
        auto const& files = netAddonProfile().files;
        // Only forward, bounded windows of advertised files are accessible.
        // A peer cannot choose a path, restart a file, or accumulate queued data.
        if (c.addonPending || offset >= files[index].size) return;
        if (c.addonFile != index)
        {
            if (offset || (c.addonFile != netaddon::MaxFiles &&
                (index <= c.addonFile || c.addonNext != files[c.addonFile].size))) return;
            c.addonFile = index;
            c.addonNext = 0;
        }
        if (offset != c.addonNext) return;
        c.addonEnd = uint32_t(std::min(files[index].size,
            uint64_t(offset) + netaddon::ChunkBytes * netwire::MapWindowChunks));
        c.addonPending = true;
        return;
    }
    if (h.type == netwire::AddonReady)
    {
        if (!c.authenticated || !c.addonOffered || c.addonReady || c.admitted || h.session != session) return;
        std::string id = r.text(32);
        uint32_t fingerprint = r.u32();
        const bool extended = r.pos < r.size;
        const bool compatible = extended && r.u32() == kCompatibleContentOffer;
        if (!r.end() || id != serverAddonTransferId || fingerprint != c.contentFingerprint ||
            (extended && (!compatible || fingerprint == contentCRC)))
        {
            sendReject(peer, "Invalid addon activation acknowledgement; reconnect with a compatible client");
            return;
        }
        Bytes manifest;
        std::string error;
        if (!netassets::encodeManifest(netContentManifest(), manifest, error))
        {
            LOG_F(ERROR, "NET cannot provide content manifest: %s", error.c_str());
            sendReject(peer, "Server cannot describe its mod assets; check the server log");
            return;
        }
        netwire::Writer writer;
        writer.u32(contentCRC);
        if (compatible)
        {
            writer.u32(kCompatibleContentOffer);
            writer.u8(compatibleServerArtGroups());
            writeContentCompatibility(writer, netContentCompatibility());
        }
        writer.bytes(manifest.data(), manifest.size());
        c.addonReady = c.contentOffered = true;
        c.compatibilityOffered = compatible;
        c.addonPending = false;
        if (!sendTo(peer, netwire::ContentManifest, writer.data))
            sendReject(peer, "Server could not send the mod asset manifest");
        return;
    }
    if (h.type == netwire::ContentReady)
    {
        // The server can change maps while the client checks files. Admission
        // is session-scoped; sendWelcome describes the current map generation.
        if (!c.authenticated || !c.addonReady || !c.contentOffered || c.admitted || h.session != session)
            return;
        uint32_t fingerprint = r.u32();
        NetContentCompatibility offered = {};
        bool matches = c.contentFingerprint == contentCRC;
        if (c.compatibilityOffered)
            matches = readContentCompatibility(r, offered) && offered.gameplay == netContentCompatibility().gameplay;
        if (!r.end() || fingerprint != contentCRC || !matches)
        {
            sendReject(peer, "Game content mismatch; select the server's mod and restart");
            return;
        }
        if (c.compatibilityOffered)
        {
            c.differentArtGroups = differentArtGroups(offered, netContentCompatibility());
            if (c.differentArtGroups && (c.differentArtGroups & ~compatibleServerArtGroups()))
            {
                sendReject(peer, kIncompatibleMapArtwork);
                return;
            }
        }
        c.admitted = true;
        initializeCoopLives(slot);
        c.joinedAtMillis = static_cast<uint64_t>(timerGetFractionalTicks());
        scoreboardDirty = true;
        sendWelcome(slot);
        return;
    }
    if (!c.authenticated || !c.admitted || h.session != session || h.generation != mapGeneration)
        return;
    if (h.type != netwire::Commands && c.received[h.type] && !netwire::newer(h.sequence, c.received[h.type]))
    {
        duplicateMessages++;
        return;
    }
    if (h.type == netwire::RequestMap)
    {
        netwire::MapRequestPayload request;
        if (!netwire::readMapRequest(r, request) || request.slotGeneration != c.generation || request.mapCRC != gGameOptions.uMapCRC)
        {
            malformedMessages++;
            return;
        }
        // Serve only the map currently running on this server. A peer cannot
        // choose a filename, restart a transfer, or queue unbounded windows.
        if (!gGameStarted || gStartNewGame || c.ready || c.pendingReady || c.mapRequestPending || request.offset != c.mapDownloadNext
            || (c.mapDownloadStarted && !request.offset))
            return;
        if (serverMapBytes.empty())
        {
            std::string error;
            if (!netMapRead(gGameOptions.zLevelName, serverMapBytes, error)
                || !netMapValidate(serverMapBytes, gGameOptions.uMapCRC, error))
            {
                serverMapBytes.clear();
                LOG_F(ERROR, "NET map transfer unavailable: %s", error.c_str());
                sendReject(peer, "Server cannot provide the current map");
                return;
            }
        }
        if (request.offset >= serverMapBytes.size())
            return;
        if (!c.mapDownloadStarted)
            LOG_F(INFO, "NET map upload started slot=%d crc=%08x bytes=%u", slot, request.mapCRC, unsigned(serverMapBytes.size()));
        c.mapDownloadStarted = true;
        c.mapRequestPending = true;
        c.mapWindowEnd = std::min(uint32_t(serverMapBytes.size()), request.offset + netwire::MapChunkBytes * netwire::MapWindowChunks);
    }
    else if (h.type == netwire::Ready)
    {
        uint32_t generation = r.u32(), crc = r.u32();
        if (!r.end() || generation != c.generation || crc != gGameOptions.uMapCRC)
        {
            sendReject(peer, "Map content mismatch");
            return;
        }
        if (!c.active && !c.joinOrder) c.joinOrder = ++nextJoinOrder;
        c.pendingReady = true;
        sendPublicEndpoint(peer);
    }
    else if (h.type == netwire::AutoAimPreference)
    {
        if (serverAutoAim() != kNetAutoAimUnset || (!c.ready && !c.pendingReady)) return;
        uint32_t generation;
        uint8_t mode;
        if (!netwire::readAutoAimPreference(r, generation, mode) || generation != c.generation)
        {
            ++malformedMessages;
            return;
        }
        if (mode != UINT8_MAX)
            c.autoAimPreference = mode;
    }
    else if (h.type == netwire::CinematicDone)
    {
        netcinematic::Done done;
        if (!netcinematic::readDone(r, done) || done.slotGeneration != c.generation)
        {
            malformedMessages++;
            return;
        }
        if ((c.ready || c.pendingReady) && serverCinematic.active)
        {
            cinematicBarrier.updateParticipants(cinematicParticipants());
            cinematicBarrier.markDone(done.id, slot);
        }
    }
    else if (h.type == netwire::SnapshotAck)
    {
        uint32_t id = r.u32();
        if (r.end() && (!id || findSnapshot(id)))
            c.snapshotAck = id;
    }
    else if (h.type == netwire::Commands && c.ready)
    {
        if (serverCinematic.active) return;
        uint32_t generation = r.u32();
        unsigned count      = r.u8();
        if (generation != c.generation || !count || count > 8)
        {
            malformedMessages++;
            return;
        }
        netwire::Command commands[8];
        for (unsigned i = 0; i < count; i++)
            if (!netwire::readCommand(r, commands[i]))
            {
                malformedMessages++;
                return;
            }
        if (!r.end())
        {
            malformedMessages++;
            return;
        }
        for (unsigned i = 0; i < count; i++)
        {
            auto const viewTime = netcommandtime::validate({commands[i].viewTick, commands[i].viewFraction}, serverTick,
                                                           peer->roundTripTime, unsigned(ClipRange(gNetSnapshotRate, 1, 30)));
            commands[i].viewTick = viewTime.tick;
            commands[i].viewFraction = viewTime.fraction;
            if (!c.commands.push(commands[i]))
            {
                if (netwire::newer(commands[i].sequence, c.commands.acknowledged) && commands[i].sequence - c.commands.acknowledged > 255
                    && timerGetTicks() - c.lastInputTime > 1000)
                {
                    c.commands.resync(commands[i]);
                    LOG_F(INFO, "NET command window resynchronized slot=%d next=%u ack=%u", slot, commands[i].sequence, c.commands.acknowledged);
                }
                else
                    duplicateMessages++;
            }
        }
    }
    else if (h.type == netwire::VoteRequest)
    {
        uint32_t const now = timerGetTicks();
        if (uint32_t(now - c.voteRequestWindow) >= 1000) { c.voteRequestWindow = now; c.voteRequests = 0; }
        if (++c.voteRequests > 8) return;
        netwire::VoteRequestPayload request;
        if (!netwire::readVoteRequest(r, request)) { malformedMessages++; return; }
        handleVoteRequest(slot, request);
    }
    else if (h.type == netwire::Chat || h.type == netwire::TeamChat)
    {
        netchat::Request chat;
        if (!netchat::readRequest(r, chat)) { malformedMessages++; return; }
        routeChat(slot, chat.text, h.type == netwire::TeamChat);
    }
    else if (h.type == netwire::Taunt)
    {
        uint8_t taunt = r.u8();
        if (r.end() && taunt < 10)
        {
            netwire::Writer w;
            w.u8(taunt);
            for (auto &dest : slots)
                if (dest.ready)
                    sendTo(dest.peer, netwire::Taunt, w.data);
            if (!gDedicated)
                sndStartSample(4400 + taunt, 128, 1, 0);
        }
    }
    c.received[h.type] = h.sequence;
}
#endif
}  // namespace
void netResetState(void)
{
    gNetFifoClock = gFrameClock = totalclock = 0;
    gNetFifoMasterTail                       = 0;
    gPredictTail                             = 0;
    gNetFifoTail                             = 0;
    memset(gNetFifoHead, 0, sizeof(gNetFifoHead));
    memset(gCheckFifo, 0, sizeof(gCheckFifo));
    memset(myMinLag, 0, sizeof(myMinLag));
    otherMinLag = 0;
    myMaxLag    = 0;
    memset(gCheckHead, 0, sizeof(gCheckHead));
    gSendCheckTail = 0;
    gCheckTail     = 0;
    bOutOfSync     = 0;
    gBufferJitter  = 1;
}

void CalcGameChecksum(void)
{
    memset(gChecksum, 0, sizeof(gChecksum));
    gChecksum[0] = wrand();
    for (int p = connecthead; p >= 0; p = connectpoint2[p])
    {
        gChecksum[1] ^= gPlayer[p].CalcNonSpriteChecksum();

        int *pBuffer = (int *)gPlayer[p].pSprite;
        int  sum     = 0;
        int  length  = sizeof(spritetype) / 4;
        while (length--) sum += *pBuffer++;
        gChecksum[2] ^= sum;

        gChecksum[3] ^= gPlayer[p].pXSprite->CalcChecksum();
    }
}


bool netIsLive()
{ return gNetMode != NETWORK_NONE || demoPlayback; }
uint32_t netAppliedCommandSequence(int player)
{ return netIsServer() && player >= 0 && player < kMaxPlayers ? slots[player].commands.acknowledged : 0; }
bool netGetLagCompensationTime(int player, NetLagCompensationTime &time)
{
    if (!netIsServer() || !serverInTick || player < 0 || player >= kMaxPlayers || player == myconnectindex)
        return false;
    auto const &client = slots[player];
    if (!client.active || !client.ready || !client.lastViewValid) return false;
    // Reusing held movement/fire must not keep shooting an old frozen world.
    time = netcommandtime::advance(client.lastViewTime, serverTick - client.lastViewServerTick);
    return true;
}
bool netInServerTick()
{ return serverInTick; }
bool netIsServer()
{ return gNetMode == NETWORK_SERVER; }
bool netIsClient()
{ return gNetMode == NETWORK_CLIENT || demoPlayback; }
int netServerHumanPlayerCount()
{
    return std::count_if(std::begin(slots), std::end(slots), [](const ClientSlot& client) {
        return client.active && !client.bot && !client.pendingDrop;
    });
}
bool netIsDemoPlayback()
{ return demoPlayback; }
int netLocalAutoAim()
{
    if (netCanSetLocalAutoAim()) return gAutoAim;
    if (netIsServer()) return serverAutoAim();
    if (netIsClient()) return gProfile[myconnectindex].nAutoAim;
    return gAutoAim;
}
bool netCanSetLocalAutoAim()
{
    if (netIsServer()) return !gDedicated && listenAutoAim == kNetAutoAimUnset;
    return netIsClient() && !demoPlayback && clientSnapshotReady && clientTransportConnected
        && clientServerRules.usePlayerAutoAim;
}
bool netSetLocalAutoAim(int mode)
{
    if (!netCanSetLocalAutoAim() || mode < 0 || mode > 3) return false;
    if (!netIsServer())
    {
#ifndef NETCODE_DISABLE
        if (!sendAutoAimPreference(uint8_t(mode))) return false;
#else
        return false;
#endif
    }
    gAutoAim = mode;
    return true;
}
bool netValidatePassword(const char* value, std::string& error)
{
    if (!value)
    {
        error = "Password value is missing.";
        return false;
    }
    return netpassword::validate(value, error);
}
void netParsePasswordOption(const char* value)
{
    std::string error;
    if (!netValidatePassword(value, error)) ThrowError("-password: %s", error.c_str());
    passwordOption = value;
    hasPasswordOption = true;
}

void netParseRconPasswordOption(const char* value)
{
#ifndef NETCODE_DISABLE
    auto const error = netrcon::setServerPassword(value);
    if (!error.empty()) ThrowError("-rconpassword: %s", error.c_str());
#else
    UNREFERENCED_PARAMETER(value);
    ThrowError("-rconpassword requires a build with networking enabled");
#endif
}

void netRegisterRconConsole()
{
#ifndef NETCODE_DISABLE
    netrcon::registerConsole([](ENetAddress& address) {
        if (!netIsClient() || !clientTransportConnected || !serverPeer) return false;
        address = serverPeer->address;
        return true;
    });
#endif
}

void netPumpRcon()
{
#ifndef NETCODE_DISABLE
    netrcon::pumpClient();
    if (gDedicated && netIsServer() && host)
        netrcon::pumpServer(host, executeRconCommand);
#endif
}

void netApplyPasswordOption()
{
    if (!hasPasswordOption) return;
    if (netIsServer())
        serverPassword = passwordOption;
    else
        Bstrncpyz(gNetPassword, passwordOption.c_str(), sizeof(gNetPassword));
}
bool netServerHasPassword()
{
    return !serverPassword.empty();
}
void netSetServerPassword(const char* value)
{
    serverPassword = value;
}
const std::string& netGetServerName()
{
    return serverName;
}
bool netSetServerName(const std::string& value, std::string& error)
{
    error = netmaster::serverNameError(value);
    if (!error.empty()) return false;
    if (serverName != value)
    {
        serverName = value;
#ifndef NETCODE_DISABLE
        masterServer.requestHeartbeat();
#endif
    }
    return true;
}
bool netValidateStunSetting(const char* value, std::string& error)
{
    if (!*value || !Bstrcasecmp(value, "auto") || !Bstrcasecmp(value, "off")) return true;
    if (Bstrlen(value) >= sizeof(gNetStunServer))
    {
        error = "STUN server address is too long.";
        return false;
    }
    neturi::Endpoint endpoint;
    return stunEndpoint(value, endpoint, error);
}
void netParseStunOption(const char* value)
{
    std::string error;
    if (!netValidateStunSetting(value, error)) ThrowError("-stunserver: %s", error.c_str());
    stunOption = value;
    hasStunOption = true;
}
void netApplyStunOption()
{
    if (hasStunOption) Bstrncpyz(gNetStunServer, stunOption.c_str(), sizeof(gNetStunServer));
}
void netPrintStunStatus()
{
#ifndef NETCODE_DISABLE
    LOG_F(INFO, "NET STUN status=%s", currentStunStatus().c_str());
    std::string const error = currentStunError();
    if (!error.empty()) LOG_F(WARNING, "NET STUN: %s", error.c_str());
    if (!serverPublicEndpoint.empty())
        LOG_F(INFO, "NET STUN discovered %s (incoming reachability is not verified)", serverPublicEndpoint.c_str());
#else
    OSD_Printf("Networking is disabled in this build.\n");
#endif
}
const char* netGetListenStunEndpoint(int* colorIndex)
{
#ifndef NETCODE_DISABLE
    if (!netIsServer() || gDedicated || demoPlayback || serverPublicEndpoint.empty())
        return nullptr;
    if (colorIndex) *colorIndex = stunEndpointColorIndex;
    return serverPublicEndpoint.c_str() + sizeof(PublicEndpointScheme) - 1;
#else
    UNREFERENCED_PARAMETER(colorIndex);
    return nullptr;
#endif
}
#ifdef __EMSCRIPTEN__
const char* netGetListenLocalEndpoint()
{
#ifndef NETCODE_DISABLE
    if (netIsServer() && !gDedicated && !demoPlayback && !browserLocalEndpoint.empty())
        return browserLocalEndpoint.c_str();
#endif
    return nullptr;
}
#endif
std::string netGetScoreboardEndpoint(int& colorIndex)
{
    colorIndex = 0;
    if (const char* endpoint = netGetListenStunEndpoint(&colorIndex))
        return endpoint;
#ifdef __EMSCRIPTEN__
    if (const char* endpoint = netGetListenLocalEndpoint())
        return endpoint;
#endif
#ifndef NETCODE_DISABLE
    // A client displays the connected peer's endpoint, which may differ from the advertised STUN mapping.
    if (!demoPlayback && netIsClient() && serverPeer && serverPeer->state == ENET_PEER_STATE_CONNECTED)
        return numericEndpoint(serverPeer->address);
#endif
    return {};
}
bool netGetPresenceInfo(NetPresenceInfo& info)
{
    info = {};
#ifndef NETCODE_DISABLE
    if (!initialized || !host || demoPlayback || !gGameStarted || !session)
        return false;
    info.server = netIsServer();
    if (info.server)
    {
        if (gDedicated || !mapGeneration || !ready2send) return false;
        info.maxPlayers = gInitialNetPlayers;
        info.port = static_cast<uint16_t>(gNetPort);
        info.joinUri = serverPublicEndpoint;
    }
    else
    {
        if (!serverPeer || serverPeer->state != ENET_PEER_STATE_CONNECTED || !clientLoaded || !clientSnapshotReady)
            return false;
        if (serverPeer->channelCount >= kPresenceChannelCount && clientPresencePlayers < 0)
            return false;
        char address[64];
        if (enet_address_get_host_ip(&serverPeer->address, address, sizeof(address)) != 0)
            return false;
        // ENet uses a dual-stack IPv6 socket, including IPv4-mapped addresses.
        const unsigned char* bytes = serverPeer->address.host.s6_addr;
        bool mapped = bytes[10] == 255 && bytes[11] == 255;
        for (int n = 0; n < 10; ++n) mapped &= bytes[n] == 0;
        if (mapped)
            Bsnprintf(address, sizeof(address), "%u.%u.%u.%u", bytes[12], bytes[13], bytes[14], bytes[15]);
        info.address = address;
        info.port = serverPeer->address.port;
        info.maxPlayers = static_cast<int>(clientServerRules.maxPlayers);
        // Preserve an address that already worked over the public Internet.
        // A STUN mapping can differ from the forwarded port and is unverified;
        // only replace local/private endpoints for invitations from LAN clients.
        bool local;
        if (mapped)
            local = bytes[12] == 10 || bytes[12] == 127
                || (bytes[12] == 172 && (bytes[13] & 0xf0) == 16)
                || (bytes[12] == 192 && bytes[13] == 168)
                || (bytes[12] == 169 && bytes[13] == 254)
                || (bytes[12] == 100 && (bytes[13] & 0xc0) == 64);
        else
        {
            bool loopback = bytes[15] == 1;
            for (int n = 0; n < 15; ++n) loopback &= bytes[n] == 0;
            local = loopback || (bytes[0] & 0xfe) == 0xfc
                || (bytes[0] == 0xfe && (bytes[1] & 0xc0) == 0x80);
        }
        if (local) info.joinUri = clientPublicEndpoint;
    }
    info.session = session;
    info.players = info.server ? netServerHumanPlayerCount()
        : (clientPresencePlayers >= 0 ? clientPresencePlayers : numplayers);
    return info.players > 0 && info.maxPlayers >= info.players;
#else
    return false;
#endif
}
bool netAllowHolsterWeapon()
{
    if (!netIsLive() || gGameOptions.nGameType != kGameTypeBloodBath) return true;
    return (netIsServer() ? serverRules() : clientServerRules).allowHolsterWeapon != 0;
}
bool netAllowChaseView()
{
    if (!netIsLive() || gGameOptions.nGameType != kGameTypeBloodBath) return true;
    return (netIsServer() ? serverRules() : clientServerRules).allowChaseView != 0;
}
int netCoopLifeLimit()
{
    if (!netIsLive() || gGameOptions.nGameType != kGameTypeCoop) return 0;
    return netIsServer() ? (gDedicated ? netServerSettings().coopLives : listenCoopLives) : int(clientServerRules.coopLives);
}
int netCoopLivesRemaining(int p)
{
    int const limit = netCoopLifeLimit();
    if (!limit || p < 0 || p >= kMaxPlayers) return -1;
    if (netIsServer()) return slots[p].coopLives.remaining();
    for (auto const& row : scoreboard.rows)
        if (row.slot == p) return row.livesRemaining;
    return limit; // The reliable roster metadata follows the map bootstrap.
}
bool netCoopPlayerIsSpectator(int p)
{
    return netCoopLifeLimit() && netCoopLivesRemaining(p) == 0;
}
bool netCoopPlayerIsDowned(int p)
{
    if (!netCoopLifeLimit() || p < 0 || p >= kMaxPlayers) return false;
    if (netIsServer()) return slots[p].coopDowned;
    for (auto const& row : scoreboard.rows)
        if (row.slot == p) return row.downed;
    return false;
}
int netCoopGiveUpProgress(int p)
{
    if (!netCoopPlayerIsDowned(p)) return 0;
    if (netIsServer()) return int(slots[p].coopGiveUpTicks) * 100 / 90;
    for (auto const& row : scoreboard.rows)
        if (row.slot == p) return int(row.giveUpTicks) * 100 / 90;
    return 0;
}
void netOnPlayerDowned(int p)
{
    netLagCompensationInvalidatePlayer(p);
    if (!netIsServer() || !netCoopLifeLimit() || p < 0 || p >= kMaxPlayers || !slots[p].active
        || slots[p].coopLives.exhausted()) return;
    slots[p].coopDowned = true;
    slots[p].coopGiveUpTicks = 0;
    scoreboardDirty = true;
    LOG_F(INFO, "NET coop downed slot=%d lives=%d", p, slots[p].coopLives.remaining());
}
bool netProcessCoopDownedInput(int p, bool useHeld)
{
    if (!netIsServer() || !netCoopPlayerIsDowned(p)) return false;
    auto& client = slots[p];
    if (!useHeld)
    {
        scoreboardDirty |= client.coopGiveUpTicks != 0;
        client.coopGiveUpTicks = 0;
        return false;
    }
    ++client.coopGiveUpTicks;
    // Progress is reliable and recorded, with at most ten updates per second.
    scoreboardDirty |= client.coopGiveUpTicks % 3 == 0;
    if (client.coopGiveUpTicks < 90) return false;
    client.coopDowned = false;
    client.coopGiveUpTicks = 0;
    scoreboardDirty = true;
    return true;
}
void netOnPlayerRevived(int p, int rescuer)
{
    netLagCompensationInvalidatePlayer(p);
    if (!netIsServer() || !netCoopPlayerIsDowned(p)) return;
    slots[p].coopDowned = false;
    slots[p].coopGiveUpTicks = 0;
    scoreboardDirty = true;
    LOG_F(INFO, "NET coop revived slot=%d rescuer=%d lives=%d", p, rescuer, slots[p].coopLives.remaining());
    netMessageForPlayer(p, "Revived by a teammate. No life lost.");
    netMessageForPlayer(rescuer, "Teammate revived.");
}
void netOnPlayerDeath(int p)
{
    netLagCompensationInvalidatePlayer(p);
    if (!netIsServer() || !netCoopLifeLimit() || p < 0 || p >= kMaxPlayers || !slots[p].active
        || !slots[p].coopLives.die()) return;
    slots[p].coopDowned = false;
    slots[p].coopGiveUpTicks = 0;
    scoreboardDirty = true;
    int const remaining = slots[p].coopLives.remaining();
    LOG_F(INFO, "NET coop death slot=%d lives=%d spectator=%d", p, remaining, int(remaining == 0));
    netMessageForPlayer(p, remaining ? "Press Use to respawn."
        : "Spectating until the next level or restart.");
}
void netOnPlayerSpawned(int p, bool respawn)
{
    netLagCompensationInvalidatePlayer(p);
    if (!netIsServer() || p < 0 || p >= kMaxPlayers || !slots[p].active) return;
    auto& client = slots[p];
    clearSpawnProtection(p);
    if (netCoopLifeLimit())
    {
        bool const wasDowned = client.coopDowned;
        client.coopDowned = false;
        client.coopGiveUpTicks = 0;
        if (!client.coopLives.respawn() || wasDowned)
        {
            // Reconnects retain incapacitation/exhaustion and still need a valid
            // player sprite in the authoritative snapshot roster.
            playerDamageSprite(gPlayer[p].nSprite, &gPlayer[p], kDamageFall, 65535);
            respawn = false;
        }
        scoreboardDirty = true;
    }
    int const seconds = serverSpawnProtectionSeconds();
    if (respawn && seconds)
    {
        client.spawnProtectionEnd = uint32_t(gLevelTime) + seconds * kTicsPerSec;
        spriteextSetSpawnProtection(spriteext[gPlayer[p].nSprite], seconds);
        lastSnapshotTick = 0;
    }
}
bool netPlayerHasSpawnProtection(int p)
{
    return netIsServer() && p >= 0 && p < kMaxPlayers && uint32_t(gLevelTime) < slots[p].spawnProtectionEnd;
}
unsigned netPlayerSpawnProtectionSeconds(int p)
{
    if (!netIsLive() || unsigned(p) >= kMaxPlayers || !gPlayer[p].pSprite)
        return 0;
    return spriteextSpawnProtectionSeconds(spriteext[gPlayer[p].nSprite]);
}
bool netClientHasSnapshot()
{ return clientSnapshotReady; }
const netscoreboard::State& netGetScoreboard()
{ return intermission.active ? intermission.scoreboard : scoreboard; }
NetScoreboardLimits netGetScoreboardLimits()
{
    NetScoreboardLimits limits;
    if (!netIsLive()) return limits;

    auto const rules = netIsServer() ? serverRules() : clientServerRules;
    limits.scoreLimit = rules.scoreLimit;
    if (rules.timeLimitMinutes && !netIntermissionActive())
    {
        int const elapsedSeconds = std::max(0, gLevelTime) / kTicsPerSec;
        limits.remainingSeconds = std::max(0, int(rules.timeLimitMinutes) * 60 - elapsedSeconds);
    }
    return limits;
}
bool netScoreboardRowIsLocal(const netscoreboard::Row& row)
{
    if (myconnectindex < 0 || myconnectindex >= kMaxPlayers || row.slot != myconnectindex) return false;
    return row.generation == (netIsServer() ? slots[myconnectindex].generation : clientSlotGeneration);
}
bool netIntermissionActive()
{ return netIsLive() && intermission.active; }
bool netIntermissionFinished()
{ return netIsServer() && intermission.active && timerGetTicks() - intermissionReceived >= netintermission::DurationMs; }
int netIntermissionSecondsRemaining()
{ return netintermission::secondsRemaining(intermission, presentationClock() - intermissionReceived); }
void netBeginIntermission()
{
    if (!netIsServer() || intermission.active) return;
    auto finalScores = collectScoreboard();
    intermission.active = true;
    intermission.remainingMs = netintermission::DurationMs;
    intermission.scoreboard = std::move(finalScores);
    intermissionReceived = timerGetTicks();
    scoreboard = intermission.scoreboard;
    scoreboardDirty = true;
    cancelVote("Vote cancelled because the match has ended");
    gInput = gNetInput = {};
    lastSnapshotTick = 0; // Publish the winning tick's final authoritative world.
    publishIntermission(true);
    LOG_F(INFO, "NET intermission started duration_ms=%u map=%s tick=%u", netintermission::DurationMs,
          gGameOptions.zLevelName, serverTick);
}

void netResetToSinglePlayer(bool resetMenu)
{
    serverPassword.clear();
    myconnectindex = connecthead = 0;
    gInitialNetPlayers = gNetPlayers = numplayers = 1;
    for (int p = 0; p < kMaxPlayers; p++) connectpoint2[p] = -1;
    gGameOptions.nGameType = kGameTypeSinglePlayer;
    gGameOptions.uNetGameFlags &= ~kNetGameFlagNoTeleFrag;
    gNetMode               = NETWORK_NONE;
    gMe = gView = &gPlayer[0];
    gViewIndex  = 0;
    UpdateNetworkMenus();
    if (resetMenu)
        gGameMenuMgr.Deactivate();
}
NetInitResult netInitialize(bool bConsole, int listenMinPlayers)
{
    netApplyStunOption();
    NETWORKMODE mode = gNetMode;
    bool const menuHost = !bConsole && mode == NETWORK_SERVER;
    if (mode != NETWORK_NONE)
    {
        if (gDemo.at1)
            gDemo.StopPlayback();
        if (gDemo.at0)
            gDemo.Close();
    }
    int maxPlayers = ClipRange(gNetPlayers, 1, kMaxPlayers);
    netDeinitialize();
    gNetMode           = mode;
    gInitialNetPlayers = maxPlayers;
    if (mode == NETWORK_SERVER)
        minimumPlayers = ClipRange(gDedicated ? netServerSettings().minPlayers : listenMinPlayers, 0, maxPlayers);
#ifdef NETBOT_BENCHMARK
    if (netbotbenchmark::active())
    {
        myconnectindex = -1;
        std::fill(std::begin(slots), std::end(slots), ClientSlot());
        rebuildRoster();
        return NetInitResult::Initialized;
    }
#endif
    if (bConsole && mode == NETWORK_SERVER && !gDedicated)
        listenAutoAim = netServerSettings().autoAim;
    contentCRC         = netContentCRC();
    addonProfileError.clear();
    serverAddonManifest.clear();
    serverAddonTransferId.clear();
    if (mode != NETWORK_NONE && netAddonFinalize(addonProfileError))
    {
        if (netaddon::encode(netAddonProfile(), serverAddonManifest, addonProfileError))
            serverAddonTransferId = netaddon::transferIdentity(netAddonProfile());
    }
    netResetState();
    netLagReset();
    netLagCompensationReset();
    std::fill(std::begin(slots), std::end(slots), ClientSlot());
    snapshotCache.clear();
    commandHistory.clear();
    pendingClientPackets.clear();
    std::fill(std::begin(clientReceived), std::end(clientReceived), 0);
    clientLoaded = clientSnapshotReady = false;
    clientSnapshot                     = 0;
    commandSequence = sendSequence = serverTick = snapshotId = mapGeneration = 0;
    sentMessages = receivedMessages = malformedMessages = duplicateMessages = 0;
    netPredictReset();
    if (mode == NETWORK_NONE)
    {
        netResetToSinglePlayer();
        return NetInitResult::Initialized;
    }
#ifndef NETCODE_DISABLE
    if (enet_initialize() != 0)
    {
        LOG_F(ERROR, "NET ENet initialization failed");
        netResetToSinglePlayer(!menuHost);
        return NetInitResult::Failure;
    }
    initialized         = true;
    ENetAddress address = {};
    if (mode == NETWORK_SERVER)
    {
        address.host = ENET_HOST_ANY;
        address.port = gNetPort;
        // Distinguish bind errors from ENet/socket setup failures.
        bool const reportBindError = menuHost || gDedicated;
        host = enet_host_create(reportBindError ? nullptr : &address, kMaxPlayers + 1, kPresenceChannelCount, 0, 0);
        if (reportBindError && host)
        {
            if (enet_socket_bind(host->socket, &address) < 0)
            {
                LOG_F(ERROR, "Could not bind UDP port %d. The selected port might be already occupied by another program.", gNetPort);
                netDeinitialize();
                netResetToSinglePlayer(!menuHost);
                return NetInitResult::ListenBindFailed;
            }
            if (enet_socket_get_address(host->socket, &host->address) < 0)
                host->address = address;
        }
        session      = timerGetTicks() ^ uint32_t(timerGetFractionalTicks() * 1000.0) ^ 0x4e424c44u;
        if (!session)
            session = 1;
        myconnectindex = gDedicated ? -1 : 0;
        if (!gDedicated)
        {
            slots[0].active = slots[0].ready = true;
            slots[0].generation = 1;
            slots[0].joinOrder = ++nextJoinOrder;
            slots[0].joinedAtMillis = static_cast<uint64_t>(timerGetFractionalTicks());
            netBroadcastPlayerInfo(0);
        }
        rebuildRoster();
        if (host)
            LOG_F(INFO, "NET server listening UDP port=%d dedicated=%d maxplayers=%d copies=%d minplayers=%d",
                  gNetPort, int(gDedicated), gInitialNetPlayers, gNetPacketCopies, minimumPlayers);
    }
    else
    {
        host    = enet_host_create(nullptr, 1, kPresenceChannelCount, 0, 0);
        session = 0;
        if (host && enet_address_set_host(&address, gNetAddress) == 0)
        {
            address.port = gNetPort;
            serverPeer   = enet_host_connect(host, &address, kPresenceChannelCount, netwire::JoinConnectData);
        }
        myconnectindex = 0;
        connecthead    = 0;
        numplayers = gNetPlayers = 1;
        for (auto &p : connectpoint2) p = -1;
        LOG_F(INFO, "NET connecting UDP %s:%d", gNetAddress, gNetPort);
    }
    if (!host || (mode == NETWORK_CLIENT && !serverPeer))
    {
        LOG_F(ERROR, "NET socket/resolve failed");
        netDeinitialize();
        netResetToSinglePlayer(!menuHost);
#ifdef ENET_IPV4_ONLY
        if (mode == NETWORK_CLIENT && Bstrchr(gNetAddress, ':'))
        {
            LOG_F(ERROR, "This Windows XP build supports IPv4 only. Use the server's IPv4 address.");
            wm_msgbox("Unsupported server address",
                      "This Windows XP build supports IPv4 only.\nUse the server's IPv4 address or a hostname with an IPv4 address.");
        }
#endif
        return NetInitResult::Failure;
    }
    host->checksum           = enet_crc32;
    host->maximumPacketSize  = netwire::MaxPayload + netwire::HeaderSize;
    host->maximumWaitingData = 32u * 1024u * 1024u;
    host->packetCopies       = ClipRange(gNetPacketCopies, 1, 8);
    enet_socket_set_option(host->socket, ENET_SOCKOPT_RCVBUF, 4 * 1024 * 1024);
    enet_socket_set_option(host->socket, ENET_SOCKOPT_SNDBUF, 4 * 1024 * 1024);
    clientConnectStarted = timerGetTicks();
    if (mode == NETWORK_SERVER)
    {
#ifdef USE_WEBNET
        if (!enet_webnet_attach(host))
            LOG_F(WARNING, "Browser networking is unavailable on UDP port %u", host->address.port);
#endif
#ifdef __EMSCRIPTEN__
        browserBridgeManagesGameSpy = browserNetBridgeManagesGameSpy(host->socket);
        browserLastHostStatus = timerGetTicks() - kBrowserNetHostStatusInterval;
        if (!browserBridgeManagesGameSpy)
#endif
        {
            const auto registration = netmaster::registrationWithDefaults(gNetMasterRegistration, netmaster::Game::NBlood);
            const auto masterError = masterServer.start(host, registration, gNetMasterServers);
            if (!masterError.empty()) LOG_F(WARNING, "NET master server: %s", masterError.c_str());
        }
        enet_host_set_intercept(host, interceptServerDatagram);
    }
    startStun();
    return NetInitResult::Initialized;
#else
    LOG_F(ERROR, "Networking is disabled in this build");
    netResetToSinglePlayer(!menuHost);
    return NetInitResult::Failure;
#endif
}
void netDeinitialize(void)
{
#ifndef NETCODE_DISABLE
    netrcon::resetServer();
#endif
    netBotReset();
#ifdef NETBOT_BENCHMARK
    if (netbotbenchmark::active()) netBaselineBotReset();
#endif
    minimumPlayers = 0;
    gShowScoreboard = false;
    viewResetScoreboardJoinHint();
    netLagCompensationReset();
    netServerCancelIntermission();
    stopLocalCinematic();
    serverCinematic = clientCinematic = {};
    cinematicQueue.clear();
    pendingOutros.clear();
    cinematicBarrier.reset();
    nextCinematicId = 0;
    netStopPacketRecording();
    autoRecordAttempted = false;
    netDemoStopPlayback();
    demoPlayback = false;
    packetDemo = {};
    serverInTick = false;
    nextJoinOrder = 0;
    scoreboard = {};
    intermission = {};
    intermissionReceived = intermissionHeartbeat = 0;
    scoreboardHeartbeat = 0;
    scoreboardDirty = true;
    restoreClientLevels();
    coopReconnects.clear();
    listenCoopLives = 0;
    listenAutoAim = 0;
    listenSpawnProtectionSeconds = 0;
    netServerSetListenExitLevel(false);
    netServerSetListenSpawnRules({});
    for (int p = 0; p < kMaxPlayers; ++p) clearSpawnProtection(p);
    netMapClear();
    Bytes().swap(serverMapBytes);
    Bytes().swap(clientMapBytes);
    clientDownloadingMap = mapDownloadDisconnected = false;
    clientMapSize = 0;
    mapDownloadError.clear();
    clientContentChecked = false;
    clientContentPrompt = false;
    clientContentOffer = 0;
    clientContentAssetCount = 0;
    clientDifferentArtGroups = 0;
    clientAddonReceived = clientAddonReady = clientDownloadingAddon = false;
    clientAddonProfile = {};
    clientAddonId.clear();
    clientAddonTransferId.clear();
    clientAddonCache.cancel();
    clientAddonFile = clientAddonNext = clientAddonWindowEnd = clientAddonProgressTime = 0;
    clientAddonBytes = clientAddonTotal = 0;
    clientVersionReceived = false;
    clientJoinPolicy = JoinPolicy::NotReceived;
#ifndef NETCODE_DISABLE
    clientJoinNonce = {};
#endif
    clientVersionError.clear();
    clientPasswordError.clear();
    clientServerRules = {};
    clientPresencePlayers = -1;
    mapVote.cancel();
    voteState = netwire::VoteState::Idle;
    voteId = voteCaller = voteHeartbeat = 0;
    voteTarget.clear();
    clientVote = {};
    clientVoteOptions = {};
    clientVoteReceived = 0;
    voteCooldowns.clear();
    netContentReportClear();
#ifndef NETCODE_DISABLE
    if (host)
    {
        masterServer.stop();
        for (size_t n = 0; n < host->peerCount; n++)
            if (host->peers[n].state != ENET_PEER_STATE_DISCONNECTED)
                enet_peer_disconnect_now(&host->peers[n], 0);
        enet_host_flush(host);
        stun.stop();
        enet_host_set_intercept(host, nullptr);
        enet_host_destroy(host);
        host = nullptr;
    }
    serverPeer = nullptr;
    stunLookup.reset();
    stunLookupNames.clear();
    stunLookupRetry = false;
    stunLookupFailedAt = 0;
    stunSetupError.clear();
    serverPublicEndpoint.clear();
    stunEndpointColorIndex = 0;
#ifdef __EMSCRIPTEN__
    browserStunLastPoll = 0;
    browserStunLastPort = 0;
    browserLocalEndpoint.clear();
#endif
    advertisedPublicEndpoint.clear();
    stunLastStatus.clear();
    stunLastError.clear();
    if (initialized)
        enet_deinitialize();
#endif
    initialized  = false;
    clientPublicEndpoint.clear();
    intermission = {};
    connectionError.clear();
    clientTransportConnected = false;
    clientLoaded = clientSnapshotReady = false;
    pendingClientPackets.clear();
    pendingClientBytes = 0;
    snapshotCache.clear();
    commandHistory.clear();
    netPredictReset();
    netEventsReset();
    netLagReset();
}
static void disconnectSession(bool resetMenu)
{
    bool const leavingClientMap = gNetMode == NETWORK_CLIENT && mapGeneration != 0;
    netStopPacketRecording();
    netDemoStopPlayback();
    demoPlayback = false;
    netDeinitialize();
    if (leavingClientMap)
    {
        if (gGameStarted)
            EndLevel();
        sndStopSong();
        gStartNewGame = false;
    }
    netResetToSinglePlayer(resetMenu);
    gGameStarted = false;
    ready2send   = false;
    discordPresencePump();
}
void netDisconnect(bool resetMenu)
{
    disconnectSession(resetMenu);
}

static bool startPacketRecording(const char *path, bool automatic);

static void tryStartAutoPacketRecording()
{
    if (autoRecordAttempted || netDemoIsRecording())
        return;
    autoRecordAttempted = true;
    startPacketRecording(nullptr, true);
}

static void updateDedicatedPacketRecording(bool rosterUpdated)
{
    if (!gDedicated || !gRecordServerDemos)
        return;
    int const humans = netServerHumanPlayerCount();
    // Bot replacements are applied at the next tick. Check the total after
    // that update so a replacement bot can keep the current recording going.
    if (!humans || (rosterUpdated && numplayers < 2))
    {
        if (netIsAutoPacketRecording())
        {
            netStopPacketRecording();
            LOG_F(INFO, "NET demo autorecording stopped: %s", humans ? "fewer than two players" : "no human players");
        }
        autoRecordAttempted = false;
    }
    // Existing players temporarily clear Ready while loading the next map.
    else if (rosterUpdated && ready2send && mapGeneration && !gStartNewGame && firstReadyHumanPlayer() >= 0)
        tryStartAutoPacketRecording();
}

void netUpdate(void)
{
#ifndef NETCODE_DISABLE
    if (!host || servicing)
        return;
    servicing          = true;
    host->packetCopies = ClipRange(gNetPacketCopies, 1, 8);
    updateStun();
    if (netIsServer())
    {
        masterServer.pump();
#ifdef __EMSCRIPTEN__
        uint32_t const now = timerGetTicks();
        if (browserBridgeManagesGameSpy && now - browserLastHostStatus >= kBrowserNetHostStatusInterval)
        {
            browserLastHostStatus = now;
            browserNetPublishHostStatus(host->socket, masterServerInfo());
        }
#endif
    }
    if (!netIsServer() && serverPeer && !clientTransportConnected && timerGetTicks() - clientConnectStarted >= 15000)
    {
        enet_peer_reset(serverPeer);
        serverPeer = nullptr;
        connectionError = "No reply from the server. Check the address and UDP port. STUN cannot bypass restrictive NAT/CGNAT; use port forwarding or a publicly reachable dedicated server.";
        LOG_F(ERROR, "NET connection failed: %s", connectionError.c_str());
    }
    ENetEvent event;
    int       budget = 256;
    while (budget-- && enet_host_service(host, &event, 0) > 0)
    {
        if (event.type == ENET_EVENT_TYPE_CONNECT)
        {
            enet_peer_timeout(event.peer, 16, 5000, 15000);
            if (netIsServer())
            {
                if ((event.data & ~netwire::JoinConnectVersionMask) != netwire::JoinConnectTag)
                {
                    sendServerVersion(event.peer);
                    rejectObsoleteJoin(event.peer, event.data);
                    continue;
                }
                if (event.data != netwire::JoinConnectData)
                {
                    sendServerVersion(event.peer);
                    rejectClientVersion(event.peer, event.data & netwire::JoinConnectVersionMask);
                    continue;
                }
                int slot     = -1;
                int occupied = 0;
                for (const auto& c : slots)
                    if (!c.bot && (c.peer || c.active))
                        occupied++;
                if (occupied < ClipRange(gInitialNetPlayers, 1, kMaxPlayers))
                {
                    for (int p = 0; p < kMaxPlayers; p++)
                        if (vacantPlayerSlot(slots[p]))
                        {
                            slot = p;
                            break;
                        }
                    // A connection can negotiate in an unused roster slot while
                    // the current bots play. If every slot is in use, a bot
                    // has to yield this slot before the transport is admitted.
                    if (slot < 0 && (slot = newestBotSlot()) >= 0)
                    {
                        removePlayer(slot);
                        netBotReset();
                    }
                }
                if (slot < 0)
                {
                    sendReject(event.peer, "Server full");
                    continue;
                }
                auto& client = allocatePlayerSlot(slot);
                client.peer = event.peer;
                client.country = netCountryLookupIPv6(event.peer->address.host.s6_addr);

                netwire::Writer negotiation;
                negotiation.u8(!serverPassword.empty());
                if (!serverPassword.empty())
                {
                    if (!client.joinChallenge.issue(timerGetTicks()))
                    {
                        sendReject(event.peer, netpassword::UnavailableReason);
                        continue;
                    }
                    client.joinChallengeOffered = true;
                    auto const& nonce = client.joinChallenge.nonce;
                    negotiation.bytes(nonce.data(), nonce.size());
                }
                // Both messages use the same reliable channel. The client
                // cannot reach Hello without first learning the join policy.
                if (!sendTo(event.peer, netwire::JoinChallenge, negotiation.data))
                {
                    sendReject(event.peer, netpassword::UnavailableReason);
                    continue;
                }
                sendServerVersion(event.peer);
                LOG_F(INFO, "NET connected slot=%d generation=%u", slot, client.generation);
            }
            else
            {
                clientTransportConnected = true;
                clientConnectStarted = timerGetTicks();
            }
        }
        else if (event.type == ENET_EVENT_TYPE_RECEIVE)
        {
            receivedMessages++;
            if (netIsServer())
                serverReceive(event.peer, event.packet->data, event.packet->dataLength);
            else if (pendingClientPackets.size() < 128 && event.packet->dataLength <= 32u * 1024u * 1024u - pendingClientBytes)
            {
                pendingClientBytes += event.packet->dataLength;
                pendingClientPackets.emplace_back(event.packet->data, event.packet->data + event.packet->dataLength);
            }
            enet_packet_destroy(event.packet);
        }
        else if (event.type == ENET_EVENT_TYPE_DISCONNECT || event.type == ENET_EVENT_TYPE_DISCONNECT_TIMEOUT)
        {
            if (netIsServer())
            {
                for (auto &c : slots)
                    if (c.peer == event.peer)
                    {
                        c.peer        = nullptr;
                        c.pendingDrop = true;
                        scoreboardDirty = true;
                    }
            }
            else
            {
                serverPeer          = nullptr;
                if (!clientTransportConnected)
                {
                    connectionError = "No reply from the server. Check the address and UDP port. STUN cannot bypass restrictive NAT/CGNAT; use port forwarding or a publicly reachable dedicated server.";
                    LOG_F(ERROR, "NET connection failed: %s", connectionError.c_str());
                }
                clientTransportConnected = false;
                stopLocalCinematic();
                clientCinematic = {};
                scoreboard = {};
                intermission = {};
                clientSnapshotReady = false;
                mapDownloadDisconnected = clientDownloadingMap;
                netLagometerDisconnect(true);
                LOG_F(WARNING, "NET disconnected from server");
            }
        }
    }
    if (netIsServer())
        updateDedicatedPacketRecording(false);
    pumpAddonDownloads();
    pumpMapDownloads();
    netServerUpdateIntermission();
    publishIntermission();
    updatePublicEndpoint();
    updateVote();
    updateServerCinematic();
    updateScoreboard();
    enet_host_flush(host);
    servicing = false;
#endif
}
void faketimerhandler(void)
{ netUpdate(); }
void netGetPackets(void)
{ netUpdate(); }
static bool beginPacketPlayback(const char *path, std::string &error, uint64_t *duration = nullptr);

static bool startPacketDemoCheckpoint(uint64_t position)
{
    Bytes welcome;
    uint64_t elapsed;
    if (!netDemoSeekToCheckpoint(position)
        || !netDemoNextPacketAtTick(position, welcome, elapsed) || elapsed != position
        || !netDemoNextPacketAtTick(position, packetDemo.checkpointSnapshot, elapsed) || elapsed != position)
        return false;

    // Load the checkpoint's map before applying its full snapshot.
    packetDemo.state.position = position;
    if (!acceptClientPacket(welcome.data(), welcome.size(), true, &packetDemo.checkpointSnapshot) || replayFirstWelcome)
        return false;
    packetDemo.loadingMap = gStartNewGame;
    return true;
}

static void pumpPacketDemo()
{
    if (gStartNewGame)
        return;
    bool const skipAhead = packetDemo.state.seeking && !replayFirstWelcome
        && netDemoCheckpointPosition(packetDemo.seekTarget) > packetDemo.state.position;
    if (packetDemo.rewind || skipAhead)
    {
        PacketDemoControl previous = std::move(packetDemo);
        disconnectSession(false);
        packetDemo.state.active = true;
        std::string error;
        uint64_t duration = 0;
        if (!beginPacketPlayback(previous.path.c_str(), error, &duration))
        {
            failPacketDemo(std::move(error));
            return;
        }
        packetDemo.state.seeking = true;
        packetDemo.state.duration = duration;
        packetDemo.state.tickRate = replayInfo.tickRate;
        packetDemo.state.paused = previous.state.paused;
        packetDemo.state.speed = previous.state.speed;
        packetDemo.viewSlot = previous.viewSlot;
        packetDemo.seekTarget = std::min(previous.seekTarget, duration);
        packetDemo.path = std::move(previous.path);
        if (uint64_t const position = netDemoCheckpointPosition(packetDemo.seekTarget))
        {
            if (!startPacketDemoCheckpoint(position) && packetDemo.state.active)
                failPacketDemo(netDemoLastError().empty() ? "Packet demo contains an invalid checkpoint" : netDemoLastError());
            return;
        }
    }

    auto &state = packetDemo.state;
    if (packetDemo.finished && !state.seeking)
        return;

    double const now = timerGetFractionalTicks();
    if (packetDemo.loadingMap)
    {
        // Disk I/O and precaching are outside the recorded clock.
        packetDemo.progress = double(state.position);
        packetDemo.loadingMap = false;
    }
    else if (!state.paused && !state.seeking)
        packetDemo.progress += std::max(0., now - packetDemo.lastClock) * state.speed * state.tickRate / 1000.;
    packetDemo.lastClock = now;
    uint64_t const position = packetDemo.progress >= double(state.duration) ? state.duration : uint64_t(packetDemo.progress);
    uint64_t const target = state.seeking ? packetDemo.seekTarget : position;

    Bytes packet;
    for (unsigned budget = 128; budget; --budget)
    {
        uint64_t elapsed = state.position;
        if (!packetDemo.checkpointSnapshot.empty())
        {
            packet.clear();
            packet.swap(packetDemo.checkpointSnapshot);
        }
        else if (!netDemoNextPacketAtTick(target, packet, elapsed))
        {
            if (!netDemoIsPlaying() && !packetDemo.finished)
            {
                if (!netDemoLastError().empty())
                {
                    failPacketDemo(netDemoLastError());
                    return;
                }
                if (!clientSnapshotReady)
                {
                    failPacketDemo("Packet demo does not contain a playable snapshot for this map");
                    return;
                }
                packetDemo.finished = state.paused = true;
                LOG_F(INFO, "NET demo playback completed");
            }
            state.position = target;
            if (state.seeking)
            {
                packetDemo.progress = double(target);
                packetDemo.lastClock = timerGetFractionalTicks();
                state.seeking = false;
            }
            return;
        }

        state.position = elapsed;
        if (!netDemoReplayPacket(packet.data(), packet.size()) || replayFirstWelcome)
        {
            // A map lookup failure can already have reset the viewer session.
            if (state.active)
                failPacketDemo(replayFirstWelcome ? "Packet demo does not begin with a valid Welcome message"
                                                  : "Packet demo contains an invalid protocol packet");
            return;
        }
        if (gStartNewGame)
        {
            packetDemo.loadingMap = true;
            return;
        }
        if (state.seeking && timerGetFractionalTicks() - now >= 8.)
            return;
    }
}

static bool clientHasMultipleHumans()
{
    uint16_t const roster = lastClientSnapshot.mask;
    if (!(roster & (roster - 1))) return false;
#ifndef NETCODE_DISABLE
    // The presence channel was added with bots. Wait for its human count
    // before recording, even if the first snapshot has already arrived.
    if (serverPeer && serverPeer->channelCount >= kPresenceChannelCount)
        return clientPresencePlayers >= 2;
#endif
    return true;
}

static void maybeStartAutoPacketRecording(bool multipleHumans)
{
    if (gDedicated || !gDemoAutorecord || !multipleHumans)
    {
        autoRecordAttempted = false;
        return;
    }
    tryStartAutoPacketRecording();
}

void netClientPump()
{
    bool wasRecording = netDemoIsRecording();
    netUpdate();
    if (!netIsClient())
        return;
    if (clientDownloadingAddon && (!clientTransportConnected || timerGetTicks() - clientAddonProgressTime > 30000))
    {
        failAddonDownload(!clientTransportConnected ? "Server disconnected during addon transfer" : "Addon transfer timed out");
        return;
    }
    if (clientDownloadingMap && (mapDownloadDisconnected || timerGetTicks() - clientMapProgressTime > 30000))
    {
        failMapDownload(mapDownloadDisconnected ? "Server disconnected during map transfer" : "Map transfer timed out");
        return;
    }
    if (packetDemo.state.active)
        pumpPacketDemo();
    else if (demoPlayback)
    {
        Bytes    packet;
        uint32_t tick;
        int      budget = 64;
        while (budget-- && netDemoNextPacket(timerGetTicks() - playbackStart, packet, tick))
        {
            if (!netDemoReplayPacket(packet.data(), packet.size()))
            {
                if (mapDownloadError.empty())
                    LOG_F(ERROR, "NET demo contains an invalid protocol packet");
                netDemoStopPlayback();
                playbackEndReported = true;
                break;
            }
            if (gStartNewGame)
                break;
        }
        if (!netDemoIsPlaying() && !playbackEndReported)
        {
            playbackEndReported = true;
            if (!netDemoLastError().empty())
                LOG_F(ERROR, "NET demo playback failed: %s", netDemoLastError().c_str());
            else
                LOG_F(INFO, "NET demo playback completed");
        }
    }
    else
    {
        while (!pendingClientPackets.empty())
        {
            Bytes data = std::move(pendingClientPackets.front());
            pendingClientPackets.pop_front();
            pendingClientBytes -= data.size();
            acceptClientPacket(data.data(), data.size(), false);
            if (gStartNewGame)
                break;
        }
#ifndef NETCODE_DISABLE
        if (clientTransportConnected && !clientVersionReceived && timerGetTicks() - clientConnectStarted >= 15000)
        {
            failClientJoinAuth("The server did not complete join negotiation", "Check the server version and reconnect.");
            return;
        }
#endif
        if (clientContentPrompt && !clientTransportConnected)
            failContentCheck({}, "The server disconnected during the mod check. Reconnect to try again.");
        if (gNetMode == NETWORK_CLIENT && mapGeneration && !clientTransportConnected)
        {
            // A disconnect event can arrive during level loading. Wait for the
            // main-loop pump so loading cannot start another song after teardown.
            disconnectSession(true);
            if (!gDedicated)
                gGameMenuMgr.Push(&menuMain, -1);
            return;
        }
        if (clientTransportConnected)
        {
            if (clientLoaded && clientSnapshotReady && gGameStarted && !gStartNewGame)
                maybeStartAutoPacketRecording(clientHasMultipleHumans());
            bool const expectingSnapshots = clientSnapshotReady && !gStartNewGame && !netIntermissionActive() && !netCinematicActive();
            netLagometerSnapshotAge(expectingSnapshots ? timerGetTicks() - lastSnapshotTime : 0);
        }
    }
    if (wasRecording && !netDemoIsRecording() && !netDemoLastError().empty())
        LOG_F(ERROR, "NET demo recording failed: %s", netDemoLastError().c_str());
}
void netDrawConnectionStatus()
{
    if (gDedicated)
        return;
    if (!clientPasswordError.empty())
    {
        if (gGameMenuMgr.m_bActive) return;
        viewDrawText(3, clientPasswordError.c_str(), 160, 76, -128, 0, 1, 1);
        viewDrawText(3, "Set password in the console", 160, 92, -128, 0, 1, 1);
        viewDrawText(3, "or Password in the Join Game menu,", 160, 104, -128, 0, 1, 1);
        viewDrawText(3, "then reconnect.", 160, 116, -128, 0, 1, 1);
        return;
    }
    if (!clientVersionError.empty())
    {
        if (gGameMenuMgr.m_bActive) return;
        int y = 85;
        for (auto const& line : clientVersionError)
        {
            viewDrawText(3, line.c_str(), 160, y, -128, 0, 1, 1);
            y += 12;
        }
        return;
    }
    if (clientDownloadingAddon)
    {
        char progress[96];
        Bsnprintf(progress, sizeof(progress), "%u%% (%llu / %llu KB)",
            clientAddonTotal ? unsigned(clientAddonBytes * 100 / clientAddonTotal) : 100u,
            static_cast<unsigned long long>((clientAddonBytes + 1023) / 1024),
            static_cast<unsigned long long>((clientAddonTotal + 1023) / 1024));
        viewDrawText(3, "Downloading server addon", 160, 76, -128, 0, 1, 1);
        viewDrawText(3, clientAddonProfile.name.c_str(), 160, 91, -128, 0, 1, 1);
        viewDrawText(3, progress, 160, 106, -128, 0, 1, 1);
        return;
    }
    if (netContentReportDraw())
        return;
    if (!connectionError.empty() && !gGameStarted && !gGameMenuMgr.m_bActive)
    {
        const char* lines[] = { "No reply from the server", "Check its address and UDP port.",
            "STUN cannot bypass every NAT/CGNAT.", "Use port forwarding or a publicly", "reachable dedicated server." };
        for (int i = 0; i < 5; ++i) viewDrawText(3, lines[i], 160, 70 + 12 * i, -128, 0, 1, 1);
        return;
    }
    if (clientDownloadingMap)
    {
        char progress[80];
        if (clientMapSize)
            Bsnprintf(progress, sizeof(progress), "%u%% (%u / %u KB)", unsigned(clientMapBytes.size() * 100 / clientMapSize),
                      unsigned((clientMapBytes.size() + 1023) / 1024), unsigned((clientMapSize + 1023) / 1024));
        else
            Bstrncpyz(progress, "Waiting for server", sizeof(progress));
        viewDrawText(3, "Downloading map", 160, 85, -128, 0, 1, 1);
        viewDrawText(3, progress, 160, 100, -128, 0, 1, 1);
    }
    else if (!mapDownloadError.empty() && !gGameStarted)
    {
        viewDrawText(3, "Map download failed", 160, 85, -128, 0, 1, 1);
        viewDrawText(3, "See console for details", 160, 100, -128, 0, 1, 1);
    }
}
void netQueueEpisodeOutro(int episode, int level)
{
    if (!netIsServer() || gGameOptions.nGameType != kGameTypeCoop || !pendingOutros.empty()) return;
    LevelCinematic scene;
    if (levelGetOutroCinematic(episode, level, scene))
        appendCinematic(pendingOutros, scene, netcinematic::Kind::Outro);
}
bool netCinematicActive()
{
    if (!netIsLive() || demoPlayback) return false;
    return netIsServer() ? serverCinematic.active && serverCinematic.participants != 0 : clientCinematic.active;
}
void netDrawCinematic()
{
    if (gDedicated || demoPlayback || !netIsLive() || !clientCinematic.active || !gGameStarted || gStartNewGame
        || (netIsClient() && !clientLoaded)) return;
    if (myconnectindex < 0 || !(clientCinematic.participants & (1u << myconnectindex)))
    {
        credCinematicDrawWaiting();
        return;
    }
    if (localCinematicId != clientCinematic.id)
    {
        stopLocalCinematic();
        localCinematicId = clientCinematic.id;
        sndStopSong();
        sndKillAllSounds();
        sfxKillAllSounds();
        ambKillAll();
        auto const& scene = clientCinematic.descriptor;
        localCinematicOpened = credCinematicBegin(scene.video.c_str(), scene.audio.c_str(), scene.audioResource);
        localCinematicStart = timerGetTicks();
        LOG_F(INFO, "NET cinematic local id=%u state=%s reason=%s kind=%s video=%s",
              localCinematicId, localCinematicOpened ? "playing" : "waiting", localCinematicOpened ? "started" : "missing",
              cinematicKind(scene.kind), scene.video.c_str());
        if (!localCinematicOpened) finishLocalCinematic("missing");
    }
    if (!localCinematicFinished)
    {
        uint32_t const now = timerGetTicks();
        if (cinematicSkip.update(now, KB_KeyDown[sc_Space] != 0, appactive != 0))
            finishLocalCinematic("skipped");
        else if (!credCinematicFrame(now - localCinematicStart))
            finishLocalCinematic("completed");
        else
            credCinematicDrawSkip(cinematicSkip.progress(now));
    }
    if (localCinematicFinished) credCinematicDrawWaiting();
}
void netOnLevelChanging()
{
    netLagCompensationReset();
    clientVersionError.clear();
    clientPasswordError.clear();
    if (!netIsServer()) return;
    netBotReset();
#ifdef NETBOT_BENCHMARK
    if (netbotbenchmark::active()) netBaselineBotReset();
#endif
    netServerCancelIntermission();
    intermission = {};
    coopReconnects.clear();
    unsigned const lives = netCoopLifeLimit();
    for (int p = 0; p < kMaxPlayers; ++p)
    {
        auto& slot = slots[p];
        slot.coopLives.reset(lives);
        slot.coopDowned = false;
        slot.coopGiveUpTicks = 0;
        clearSpawnProtection(p);
    }
    stopLocalCinematic();
    serverCinematic = clientCinematic = {};
    cinematicQueue.clear();
    cinematicBarrier.reset();
    cancelVote("Vote cancelled because the server is changing levels");
    mapVote.cancel();
    voteState = netwire::VoteState::Idle;
    voteTarget.clear();
    clientVote = {};
    for (auto& slot : slots) slot.ready = false;
}
void netOnPlayerStarting(int p)
{
    netLagCompensationInvalidatePlayer(p);
    if (!netIsServer() || p < 0 || p >= kMaxPlayers || !slots[p].active) return;
    if (gGameOptions.nGameType != kGameTypeTeams)
    {
        slots[p].team = -1;
        return;
    }
    // playerInit assigns slot parity on a fresh map. Restore the server's
    // session assignment before playerStart chooses a team spawn/palette.
    if (slots[p].team >= 0) gPlayer[p].teamId = slots[p].team;
    else slots[p].team = gPlayer[p].teamId;
}
int netTeamShufflePlayerCount()
{
    int count = 0;
    for (auto const& slot : slots) if (slot.active && !slot.pendingDrop) ++count;
    return count;
}
bool netShuffleTeams(std::string& error)
{
    if (!netIsServer() || gGameOptions.nGameType != kGameTypeTeams)
    {
        error = "Team shuffling is only available in team games.";
        return false;
    }
    int const count = netTeamShufflePlayerCount();
    if (count < 2)
    {
        error = "Team shuffling requires at least two players.";
        return false;
    }
    netteams::Roster roster{};
    for (int p = 0; p < kMaxPlayers; ++p)
    {
        if (!slots[p].active || slots[p].pendingDrop) continue;
        roster[p].active = true;
        roster[p].team = unsigned(gPlayer[p].teamId);
        roster[p].joinOrder = slots[p].joinOrder;
    }
    // Keep shuffle randomness separate from the deterministic simulation.
    auto const teams = netteams::shuffleTeams(roster, session ^ timerGetTicks() ^ serverTick ^ voteId);
    for (int p = 0; p < kMaxPlayers; ++p)
    {
        if (!roster[p].active) continue;
        slots[p].team = teams[p];
        LOG_F(INFO, "NET team shuffle slot=%d from=%d to=%d join_order=%llu", p, int(roster[p].team), teams[p],
              (unsigned long long)slots[p].joinOrder);
    }
    // netServerApplyVote restarts the map immediately after this succeeds.
    // netOnPlayerStarting applies these assignments before spawning players.
    LOG_F(INFO, "NET team shuffle players=%d", count);
    return true;
}
void netOnLevelStarted()
{
    if (!netIsLive())
        return;
    netPredictReset();
    netLagCompensationReset();
    netEventsReset();
    if (netIsServer())
    {
#ifdef NETBOT_BENCHMARK
        if (netbotbenchmark::active())
        {
            reconcileBotRoster(0, true, /*allowWithoutHumans=*/true);
            return;
        }
#endif
#ifdef USE_WEBNET
        enet_webnet_set_running(host, true);
#endif
        enforceServerProfiles();
        Bytes().swap(serverMapBytes);
        commandSequence = 0;
        if (netDemoIsRecording())
        {
            recordNeedsWelcome = true;
            recordResetClock   = true;
        }
        mapGeneration++;
        scoreboardDirty = true;
        if (!mapGeneration)
            mapGeneration = 1;
        serverTick = snapshotId = lastSnapshotTick = 0;
        snapshotBudget                             = 30;
        snapshotCache.clear();
        nextTickTime     = timerGetTicks();
        lastTickInterval = 0;
        reconcileBotRoster(0, true);
        if (gGameOptions.nGameType == kGameTypeCoop)
        {
            cinematicQueue.swap(pendingOutros);
            std::vector<LevelCinematic> intros;
            levelCollectIntroCinematics(gGameOptions.nEpisode, gGameOptions.nLevel, intros);
            for (const auto& scene : intros)
                appendCinematic(cinematicQueue, scene, scene.mapScene ? netcinematic::Kind::Map : netcinematic::Kind::Intro);
            if (!cinematicQueue.empty()) startQueuedCinematic(cinematicParticipants());
        }
        pendingOutros.clear();
        for (int p = 0; p < kMaxPlayers; p++)
        {
            slots[p].commands         = netwire::CommandQueue();
            slots[p].snapshotAck      = 0;
            slots[p].sentPresencePlayers = -1;
            slots[p].fullSnapshotTime = 0;
            slots[p].lastInput        = {};
            slots[p].lastViewValid    = false;
            slots[p].ready            = slots[p].active && (slots[p].bot || p == myconnectindex);
#ifndef NETCODE_DISABLE
            if (slots[p].peer && slots[p].admitted)
                sendWelcome(p);
#endif
        }
        LOG_F(INFO, "NET map generation=%u crc=%08x players=%d", mapGeneration, gGameOptions.uMapCRC, numplayers);
        if (!gDedicated) { sendVoteOptions(myconnectindex); sendVoteStatus(myconnectindex); }
        if (serverCinematic.active) publishCinematicState();
    }
    else
    {
        if (clientMapCRC != gGameOptions.uMapCRC)
        {
            LOG_F(ERROR, "NET local map CRC mismatch expected=%08x actual=%08x", clientMapCRC, gGameOptions.uMapCRC);
            if (packetDemo.state.active)
                failPacketDemo("The local map does not match the packet demo");
            else
                netDisconnect();
            return;
        }
        clientLoaded = true;
        gMe = gView = &gPlayer[myconnectindex];
        gViewIndex  = myconnectindex;
#ifndef NETCODE_DISABLE
        if (!demoPlayback)
        {
            netwire::Writer w;
            w.u32(clientSlotGeneration);
            w.u32(gGameOptions.uMapCRC);
            sendTo(serverPeer, netwire::Ready, w.data);
            // Repeat the saved choice if a map change crossed the previous request.
            if (clientServerRules.usePlayerAutoAim)
                sendAutoAimPreference(uint8_t(ClipRange(gAutoAim, 0, 3)));
        }
#endif
        LOG_F(INFO, "NET client map loaded slot=%d generation=%u", myconnectindex, mapGeneration);
    }
}
bool netWaitForIdleServer()
{
#ifndef NETCODE_DISABLE
    if (netIsServer() && gGameStarted)
    {
        int32_t const remaining = int32_t(nextTickTime - timerGetTicks());
        return enetWaitForIdleHost(host, std::max<int32_t>(0, remaining));
    }
#endif
    return false;
}

bool netServerBeginTick()
{
    if (!netIsServer() || !gGameStarted)
        return false;
#ifdef NETBOT_BENCHMARK
    if (netbotbenchmark::active())
    {
        int const baseline = netbotbenchmark::options().baselineSlot;
        uint16_t const bots = activeBotMask(), baselineMask = uint16_t(1u << baseline);
        netBaselineBotUpdate(bots & baselineMask);
        netBotUpdate(bots & ~baselineMask);
        for (int p = connecthead; p >= 0; p = connectpoint2[p])
        {
            gFifoInput[gNetFifoTail & 255][p] = p == baseline ? netBaselineBotInput(p) : netBotInput(p);
            gNetFifoHead[p] = gNetFifoTail + 1;
        }
        return true;
    }
#endif
    uint32_t now = timerGetTicks();
    if (int32_t(now - nextTickTime) < 0)
        return false;
    // Fixed 30Hz deadlines, bounded catch-up after a suspended process.
    if (now - nextTickTime > 1000)
        nextTickTime = now;
    uint32_t const tickTime = nextTickTime;
    nextTickTime += 33 + (serverTick % 3 == 2);
    uint32_t const tickInterval = nextTickTime - tickTime;
    enforceServerProfiles();
    for (int p = 0; p < kMaxPlayers; ++p)
        if (slots[p].pendingDrop) removePlayer(p);
    if (minimumPlayers)
    {
        int const joiningPlayers = std::count_if(std::begin(slots), std::end(slots), [](const ClientSlot& client) {
            return client.pendingReady && !client.active;
        });
        reconcileBotRoster(joiningPlayers, !netIntermissionActive() && !gStartNewGame);
    }
    for (int p = 0; p < kMaxPlayers; p++)
    {
        auto &c = slots[p];
        if (c.pendingReady)
        {
            c.pendingReady     = false;
            c.fullSnapshotTime = 0;
            if (!c.active)
            {
                startServerPlayer(p);
                c.pendingJoinNotice = true;
            }
            c.ready         = true;
            c.lastInput     = {};
            c.lastInputTime = now;
            c.lastViewValid = false;
            scoreboardDirty = true;
            LOG_F(INFO, "NET joined slot=%d generation=%u players=%d tick=%u", p, c.generation, numplayers, serverTick);
            sendVoteOptions(p);
            sendVoteStatus(p);
            sendCinematicState(p);
            lastSnapshotTick = 0;
        }
    }
#ifndef NETCODE_DISABLE
    updatePresencePlayers();
#endif
    bool const frozen = (serverCinematic.active && serverCinematic.participants) || netIntermissionActive();
    if (minimumPlayers && !frozen && !gPaused) netBotUpdate(activeBotMask());
    for (int p = 0; p < kMaxPlayers; ++p)
    {
        auto& c = slots[p];
        if (!c.active)
            continue;
        if (frozen)
        {
            c.commands = {};
            c.lastInput = {};
            c.lastViewValid = false;
            gFifoInput[gNetFifoTail & 255][p] = {};
            gNetFifoHead[p] = gNetFifoTail + 1;
            continue;
        }
        netwire::Command command;
        GINPUT           input = {};
        if (c.bot)
        {
            if (!gPaused) input = netBotInput(p);
        }
        else if (c.ready && c.commands.pop(command))
        {
            input           = toInput(command);
            c.lastInput     = input;
            c.lastInputTime = now;
            c.lastViewTime = {command.viewTick, command.viewFraction};
            c.lastViewServerTick = serverTick;
            c.lastViewValid = true;
        }
        else if (c.ready && now - c.lastInputTime < 250)
        {
            input               = c.lastInput;
            input.keyFlags.word = 0;
            if (c.coopDowned) input.keyFlags.action = c.lastInput.keyFlags.action;
            input.useFlags.byte = 0;
            input.newWeapon     = 0;
            input.q16turn       = 0;
            input.q16mlook      = 0;
        }
        else c.lastViewValid = false;
        if (netCoopPlayerIsSpectator(p)) { input = {}; c.lastViewValid = false; }
        gFifoInput[gNetFifoTail & 255][p] = input;
        gNetFifoHead[p]                   = gNetFifoTail + 1;
    }
    updateDedicatedPacketRecording(true);
    updateServerCinematic();
    // An empty dedicated server can keep ticking, but its first admitted
    // player still receives the queued intro before gameplay begins.
    if (serverCinematic.active && serverCinematic.participants) return false;
    lastTickTime     = tickTime;
    lastTickInterval = tickInterval;
    netLagCompensationCapture(serverTick);
    serverInTick = true;
    if (!netIntermissionActive()) balanceTeams();
    return true;
}
fix16_t netServerInterpolationFraction()
{
    uint32_t const elapsed = timerGetTicks() - lastTickTime;
    if (elapsed >= lastTickInterval)
        return fix16_one;
    return fix16_t(elapsed * fix16_one / lastTickInterval);
}
void netServerEndTick()
{
    serverInTick = false;
    if (!netIsServer())
        return;
    serverTick++;
#ifdef NETBOT_BENCHMARK
    if (netbotbenchmark::active()) return;
#endif
    // Publish each countdown step and expiration with the authoritative world.
    for (int p = connecthead; p >= 0; p = connectpoint2[p])
    {
        uint32_t const end = slots[p].spawnProtectionEnd;
        if (!end) continue;
        if (!netPlayerHasSpawnProtection(p) || !gPlayer[p].pXSprite || gPlayer[p].pXSprite->health <= 0)
        {
            clearSpawnProtection(p);
            continue;
        }
        unsigned const ticks = end - uint32_t(gLevelTime);
        unsigned const seconds = (ticks + kTicsPerSec - 1) / kTicsPerSec;
        auto& extension = spriteext[gPlayer[p].nSprite];
        if (spriteextSpawnProtectionSeconds(extension) != seconds)
        {
            spriteextSetSpawnProtection(extension, seconds);
            lastSnapshotTick = 0;
        }
    }
    netLagCompensationCapture(serverTick);
    if (netCoopLifeLimit() && !netIntermissionActive() && !gStartNewGame && !(gGameOptions.uGameFlags & kGameFlagContinuing))
    {
        // A surviving bot must not keep an exhausted human team in spectator mode.
        bool const hasHumans = std::any_of(std::begin(slots), std::end(slots), [](const ClientSlot& client) {
            return !client.bot && !client.pendingDrop && (client.active || client.admitted);
        });
        bool anyActive = false, exhausted = true;
        for (auto const& client : slots)
        {
            if ((hasHumans && client.bot) || client.pendingDrop || (!client.active && !client.admitted)) continue;
            anyActive |= client.active;
            if (!client.coopLives.exhausted()) exhausted = false;
        }
        if (anyActive && exhausted)
        {
            LOG_F(INFO, "NET coop lives exhausted: restarting map=%s", gGameOptions.zLevelName);
            for (int p = connecthead; p >= 0; p = connectpoint2[p])
                netMessageForPlayer(p, "All players are out of lives. Restarting the level.");
            netServerRestartLevel();
        }
    }
    if (gStartNewGame)
        return;
    if (serverTick % 30 == 0)
        VLOG_F(LOG_DEBUG, "NET server_tick=%u players=%d snapshots=%u", serverTick, numplayers, snapshotId);
#ifndef NETCODE_DISABLE
    if (gDedicated && std::none_of(std::begin(slots), std::end(slots), [](const ClientSlot& client) {
            return client.peer && client.ready;
        }))
    {
        if (!netDemoIsRecording() || autoRecording)
            return;
        if (connecthead < 0)
        {
            // Resume the open recording with a fresh viewpoint when a player joins.
            recordSlot = -1;
            recordNeedsWelcome = true;
            return;
        }
    }
#endif
    snapshotBudget += ClipRange(gNetSnapshotRate, 1, 30);
    if (lastSnapshotTick && snapshotBudget < 30)
        return;
    snapshotBudget %= 30;
    lastSnapshotTick = serverTick;
    Bytes       state;
    std::string error;
    if (!netSnapshotCapture(state, playerMask(), error))
    {
        LOG_F(ERROR, "NET capture failed: %s", error.c_str());
        return;
    }
    uint32_t id = ++snapshotId;
    if (!id)
        id = ++snapshotId;
    int joinedPlayers[kMaxPlayers];
    int joinedCount = 0;
#ifndef NETCODE_DISABLE
    for (int p = 0; p < kMaxPlayers; ++p)
    {
        auto &c = slots[p];
        if (!c.peer || !c.ready) continue;
        const Bytes *base = c.snapshotAck ? findSnapshot(c.snapshotAck) : nullptr;
        if (!base && c.fullSnapshotTime && timerGetTicks() - c.fullSnapshotTime < 1000)
            continue;
        if (!base)
            c.fullSnapshotTime = timerGetTicks();
        Bytes body = serverSnapshotBody(state, id, c.snapshotAck, base);
        if (!body.empty())
        {
            if (sendTo(c.peer, netwire::Snapshot, body, !base) && c.pendingJoinNotice)
            {
                c.pendingJoinNotice = false;
                joinedPlayers[joinedCount++] = p;
            }
            if (c.pendingLoops)
            {
                std::vector<Bytes> events;
                netEventsBaseline(events);
                for (auto &event : events)
                {
                    netwire::Writer w;
                    w.u32(serverTick);
                    w.bytes(event.data(), event.size());
                    sendTo(c.peer, netwire::Event, w.data);
                }
                c.pendingLoops = false;
            }
        }
    }
#endif
    if (id == 1 || id % 30 == 0)
        VLOG_F(LOG_DEBUG, "NET server snapshot=%u tick=%u hash=%08x bytes=%u", id, serverTick, netSnapshotHash(state), unsigned(state.size()));
    cacheSnapshot(id, state);
    if (netDemoIsRecording())
    {
        if (!recordServerSnapshot(state, id))
            LOG_F(ERROR, "NET server packet recording failed: %s", netDemoLastError().c_str());
    }
    else if (ready2send && mapGeneration && !gDedicated)
        maybeStartAutoPacketRecording(netServerHumanPlayerCount() >= 2);
    // The full snapshot sets a joining client's HUD clock. Send the notice
    // after that snapshot so it stays visible even on a long-running map.
    for (int i = 0; i < joinedCount; ++i)
        announcePlayerConnection(joinedPlayers[i], " joined the server.");
    netUpdate();
}
void netGetInput(void)
{
    if (netCinematicActive() || netIntermissionActive())
    {
        gInput = gNetInput = {};
        return;
    }
    if (netIsClient())
    {
        if (!clientSnapshotReady || demoPlayback)
            return;
        uint32_t id = ++commandSequence;
        if (!id)
            id = ++commandSequence;
        netwire::Command command = fromInput(gNetInput, id);
        auto const viewTime = netPredictViewTime();
        command.viewTick = viewTime.tick;
        command.viewFraction = viewTime.fraction;
        commandHistory.push_back(command);
        while (commandHistory.size() > 128) commandHistory.pop_front();
        GINPUT input = toInput(command);
        netPredictCommand(id, input);
#ifndef NETCODE_DISABLE
        netwire::Writer w;
        w.u32(clientSlotGeneration);
        unsigned count = std::min<size_t>(commandHistory.size(), 8);
        w.u8(count);
        for (size_t n = commandHistory.size() - count; n < commandHistory.size(); n++) netwire::writeCommand(w, commandHistory[n]);
        sendTo(serverPeer, netwire::Commands, w.data, false);
        enet_host_flush(host);
#endif
        return;
    }
    if (netIsServer())
    {
        if (myconnectindex >= 0)
        {
            uint32_t id = ++commandSequence;
            if (!id)
                id = ++commandSequence;
            slots[myconnectindex].commands.push(fromInput(gNetInput, id));
        }
        return;
    }
    // Preserve the original offline and legacy-demo FIFO path exactly.
    GINPUT &input = gFifoInput[gNetFifoHead[myconnectindex] & 255][myconnectindex];
    input         = gNetInput;
    gNetFifoHead[myconnectindex]++;
    for (int p = connecthead; p >= 0; p = connectpoint2[p])
        if (p != myconnectindex)
        {
            gFifoInput[gNetFifoHead[p] & 255][p] = gFifoInput[(gNetFifoHead[p] - 1) & 255][p];
            gNetFifoHead[p]++;
        }
}
void netMasterUpdate(void)
{
}
void netCheckSync(void)
{
}
void netWaitForEveryone(char unused)
{
    UNREFERENCED_PARAMETER(unused);
    netUpdate();
}
void netPrepareCurrentMapSettings()
{
    netServerApplySettings();
    configureStart(gGameOptions);
}
void netBroadcastNewGame(int coopLives, int autoAim, int spawnProtectionSeconds, bool exitLevel, const BloodSpawnRules& spawn)
{
    if (!netIsServer())
        return;
    const PKT_STARTGAME &settings = gPacketStartGame;
    if (settings.gameType <= kGameTypeSinglePlayer || settings.gameType > kGameTypeTeams || settings.difficulty > 4 || settings.episodeId >= kMaxEpisodes
        || settings.levelId >= kMaxLevels || (!settings.userMap && settings.levelId >= gEpisodeInfo[int(settings.episodeId)].nLevels))
    {
        LOG_F(ERROR, "NET invalid server map/rule settings");
        return;
    }
    listenCoopLives = ClipRange(coopLives, 0, 255);
    listenAutoAim = ClipRange(autoAim, kNetAutoAimUnset, 2);
    listenSpawnProtectionSeconds = ClipRange(spawnProtectionSeconds, 0, kNetMaxSpawnProtectionSeconds);
    netServerSetListenExitLevel(exitLevel);
    netServerSetListenSpawnRules(spawn);
    gGameOptions.nGameType   = settings.gameType;
    gGameOptions.nEpisode    = settings.episodeId;
    gGameOptions.nLevel      = settings.levelId;
    gGameOptions.nDifficulty = gGameOptions.nDifficultyQuantity = gGameOptions.nDifficultyHealth = settings.difficulty;
    gGameOptions.nMonsterSettings                                                                = settings.monsterSettings;
    gGameOptions.nWeaponSettings                                                                 = settings.weaponSettings;
    gGameOptions.nItemSettings                                                                   = settings.itemSettings;
    gGameOptions.nRespawnSettings                                                                = settings.respawnSettings;
    gGameOptions.bFriendlyFire                                                                   = settings.bFriendlyFire;
    gGameOptions.bPlayerKeys                                                                     = settings.bPlayerKeys;
    gGameOptions.weaponsV10x                                                                     = settings.weaponsV10x;
    gGameOptions.uGameFlags &= ~kGameFlagContinuing;
    if (settings.userMap)
        Bstrncpyz(gGameOptions.szUserMap, settings.userMapName, sizeof(gGameOptions.szUserMap));
    else
        gGameOptions.szUserMap[0] = 0;
    // StartLevel performs map/resource loading on the main thread after the
    // current authoritative tick has ended. No peer can initiate this path.
    gStartNewGame = true;
}
void netBroadcastPlayerInfo(int p)
{
    if (p < 0 || p >= kMaxPlayers)
        return;
    // A connected client's assigned name comes from the server. Clearing the
    // local name field must not blank it between authoritative snapshots.
    if (!(netIsClient() && clientSnapshotReady && !szPlayerName[0]))
        Bstrncpyz(gProfile[p].name, szPlayerName, sizeof(gProfile[p].name));
    if (netIsServer())
    {
        ensureServerPlayerName(p);
        if (p == myconnectindex)
            Bstrncpyz(szPlayerName, gProfile[p].name, sizeof(szPlayerName));
        scoreboardDirty = true;
    }
    if (!netIsClient())
        gProfile[p].nAutoAim = netIsServer() ? serverPlayerAutoAim(p) : gAutoAim;
    gProfile[p].nWeaponSwitch = gWeaponSwitch;
    if (!netIsClient())
        gProfile[p].skill = netIsServer() ? serverPlayerSkill() : gSkill;
}
bool netTeamChatAvailable()
{
    return !demoPlayback && netIsLive()
        && (gGameOptions.nGameType == kGameTypeCoop || gGameOptions.nGameType == kGameTypeTeams);
}
bool netSendChat(const char* text, bool teamOnly)
{
    if (!text || demoPlayback || !netIsLive() || !gGameStarted || gStartNewGame
        || (netIsClient() && !clientSnapshotReady))
    {
        OSD_Printf("Chat requires an active multiplayer connection.\n");
        return false;
    }
    if (teamOnly && !netTeamChatAvailable())
    {
        OSD_Printf("Team chat is only available in team games and co-op.\n");
        return false;
    }
    netchat::Request chat;
    chat.text = text;
    netwire::Writer writer;
    if (!netchat::writeRequest(writer, chat))
    {
        OSD_Printf("Chat messages must contain at most 240 printable characters.\n");
        return false;
    }
    if (netIsServer()) return routeChat(myconnectindex, chat.text, teamOnly);
#ifndef NETCODE_DISABLE
    return sendTo(serverPeer, teamOnly ? netwire::TeamChat : netwire::Chat, writer.data);
#else
    return false;
#endif
}
void netBroadcastMessage(int p, const char *text)
{
#ifndef NETCODE_DISABLE
    if (!text)
        return;
    netwire::Writer w;
    if (netIsServer())
        w.u8(ClipRange(p, 0, kMaxPlayers - 1));
    w.text(text, 240);
    if (netIsServer())
    {
        for (auto &c : slots)
            if (c.ready)
                sendTo(c.peer, netwire::Chat, w.data);
    }
    else if (netIsClient())
        sendTo(serverPeer, netwire::Chat, w.data);
#else
    UNREFERENCED_PARAMETER(p);
    UNREFERENCED_PARAMETER(text);
#endif
}
void netBroadcastTaunt(int p, int taunt)
{
    UNREFERENCED_PARAMETER(p);
    if (taunt < 0 || taunt >= 10)
        return;
#ifndef NETCODE_DISABLE
    netwire::Writer w;
    w.u8(taunt);
    if (netIsServer())
    {
        for (auto &c : slots)
            if (c.ready)
                sendTo(c.peer, netwire::Taunt, w.data);
    }
    else if (netIsClient())
        sendTo(serverPeer, netwire::Taunt, w.data);
#endif
    if (!gDedicated)
        sndStartSample(4400 + taunt, 128, 1, 0);
}
void netPlayerQuit(int p)
{
    if (netIsServer() && p >= 0 && p < kMaxPlayers)
        slots[p].pendingDrop = true;
}
void netBroadcastPlayerLogoff(int p)
{ netPlayerQuit(p); }
void netBroadcastMyLogoff(bool restart)
{
    netDisconnect();
    gQuitGame = true;
    if (restart)
        gRestartGame = true;
}
namespace {
netwire::VoteStatusPayload displayedVote()
{
    if (netIsServer()) return voteStatus(myconnectindex);
    auto status = clientVote;
    uint32_t const elapsed = presentationClock() - clientVoteReceived;
    status.remainingMs -= std::min(elapsed, status.remainingMs);
    status.cooldownMs -= std::min(elapsed, status.cooldownMs);
    return status;
}
void submitVoteRequest(const netwire::VoteRequestPayload& request)
{
    if (demoPlayback || !netIsLive() || !gGameStarted || (netIsClient() && !clientSnapshotReady))
    {
        OSD_Printf("Voting requires an active multiplayer connection.\n");
        return;
    }
    if (netIsServer())
    {
        if (gDedicated || myconnectindex < 0)
            OSD_Printf("Only connected players can call or cast votes.\n");
        else
            handleVoteRequest(myconnectindex, request);
        return;
    }
#ifndef NETCODE_DISABLE
    netwire::Writer w;
    if (!netwire::writeVoteRequest(w, request))
    {
        OSD_Printf("Invalid vote request or map name.\n");
        return;
    }
    sendTo(serverPeer, netwire::VoteRequest, w.data);
#endif
}
}
void netCallMapVote(const char* action, const char* mapName)
{
    netwire::VoteRequestPayload request;
    if (action && !Bstrcasecmp(action, "map")) request.command = netwire::VoteCommand::Map;
    else if (action && !Bstrcasecmp(action, "restart")) request.command = netwire::VoteCommand::Restart;
    else if (action && !Bstrcasecmp(action, "next")) request.command = netwire::VoteCommand::Next;
    else if (action && !Bstrcasecmp(action, "shuffle")) request.command = netwire::VoteCommand::Shuffle;
    else { OSD_Printf("Use callvote map <name>, callvote restart, callvote next, or callvote shuffle.\n"); return; }
    request.map = mapName ? mapName : "";
    if (!netwire::validVoteRequest(request)) { OSD_Printf("Invalid vote request or map name.\n"); return; }
    submitVoteRequest(request);
}
void netCastMapVote(bool yes)
{
    auto status = displayedVote();
    if (status.state != netwire::VoteState::Active)
    {
        OSD_Printf("No vote is active.\n");
        return;
    }
    netwire::VoteRequestPayload request;
    request.command = yes ? netwire::VoteCommand::Yes : netwire::VoteCommand::No;
    request.id = status.id;
    submitVoteRequest(request);
}
void netListVoteMaps()
{
    if (netIsServer()) { showVoteOptions(voteOptions(true)); return; }
    if (demoPlayback) { auto options = clientVoteOptions; options.listRequested = 1; showVoteOptions(options); return; }
    netwire::VoteRequestPayload request;
    request.command = netwire::VoteCommand::List;
    submitVoteRequest(request);
}
void netPrintVoteStatus()
{
    if (netIsServer() || demoPlayback) { logVoteStatus(displayedVote()); return; }
    netwire::VoteRequestPayload request;
    request.command = netwire::VoteCommand::QueryStatus;
    submitVoteRequest(request);
}
int netDrawMapVote(int y)
{
    if (gDedicated || !netIsLive() || !gGameStarted) return y;
    auto status = displayedVote();
    if (status.state != netwire::VoteState::Active) return y;
    char heading[128], tally[128], threshold[64];
    if (status.action == 4) Bsnprintf(heading, sizeof(heading), "VOTE: Shuffle teams + restart");
    else Bsnprintf(heading, sizeof(heading), "MAP VOTE: %.100s", status.action == 1 ? status.target.c_str()
              : status.action == 2 ? "Restart level" : "Next level");
    Bsnprintf(tally, sizeof(tally), "%us left | YES %u  NO %u", (status.remainingMs + 999) / 1000, status.yes, status.no);
    Bsnprintf(threshold, sizeof(threshold), "%u of %u YES required", status.required, status.eligible);
    const char* prompt = demoPlayback ? "Recorded vote" : status.voted ? "Your vote has been counted"
        : status.canVote ? "Console: vote yes / vote no" : "You joined after this vote started";
    auto drawLine = [&y](const char* text)
    {
        char line[128];
        Bsnprintf(line, sizeof(line), "%s", text);
        int width = 0;
        viewGetFontInfo(3, line, &width, nullptr);
        // Keep the panel left of the aiming area, even in a 320-wide view.
        for (size_t length = Bstrlen(line); width > 144 && length > 3;)
        {
            --length;
            Bmemcpy(line + length - 3, "...", 4);
            viewGetFontInfo(3, line, &width, nullptr);
        }
        viewDrawText(3, line, 8, y, -128, 0, 0, 1, RS_ALIGN_L);
        y += 9;
    };
    drawLine(heading);
    drawLine(tally);
    drawLine(threshold);
    drawLine(prompt);
    return y;
}
void netPrintStatus()
{
    auto const& demo = packetDemo.state;
    if (demo.active)
        LOG_F(INFO, "NET demo position=%" PRIu64 " duration=%" PRIu64 " paused=%d seeking=%d speed=%g",
              demo.position, demo.duration, int(demo.paused), int(demo.seeking), demo.speed);
    auto const& scene = netIsServer() ? serverCinematic : clientCinematic;
    LOG_F(INFO, "NET cinematic status id=%u state=%s kind=%s participants=%u done=%u remaining=%d local=%s",
          scene.id, scene.active ? "active" : "end", cinematicKind(scene.descriptor.kind), unsigned(scene.participants),
          unsigned(scene.done), cinematicRemaining(scene), localCinematicId ? (localCinematicFinished ? "waiting" : "playing") : "idle");
    NetPredictionStats prediction = netPredictGetStats();
    LOG_F(INFO,
          "NET prediction commands=%llu replayed=%llu reconciliations=%llu pending=%u correction=%d max_correction=%d history_overflows=%llu predicted_sounds=%llu "
          "suppressed_sounds=%llu",
          (unsigned long long)prediction.commands, (unsigned long long)prediction.replayedCommands, (unsigned long long)prediction.reconciliations,
          prediction.pendingCommands, prediction.lastCorrection, prediction.maxCorrection, (unsigned long long)prediction.historyOverflows,
          (unsigned long long)prediction.predictedSounds, (unsigned long long)prediction.suppressedSounds);
    LOG_F(INFO,
          "NET status role=%s protocol=%u session=%u map_generation=%u tick=%u players=%d copies=%d snapshot=%u snapshot_hash=%08x sent=%llu received=%llu "
          "malformed=%llu duplicates=%llu",
          netIsServer()   ? "server"
          : netIsClient() ? "client"
                          : "offline",
          netwire::Version, session, mapGeneration, serverTick, numplayers, gNetPacketCopies, netIsServer() ? snapshotId : clientSnapshot,
          findSnapshot(netIsServer() ? snapshotId : clientSnapshot) ? netSnapshotHash(*findSnapshot(netIsServer() ? snapshotId : clientSnapshot)) : 0,
          (unsigned long long)sentMessages, (unsigned long long)receivedMessages, (unsigned long long)malformedMessages, (unsigned long long)duplicateMessages);
    if (!gDedicated)
        LOG_F(INFO, "NET view chase=%d target=%d spectator=%d", int(gViewPos != VIEWPOS_0), gViewIndex,
              int(netCoopPlayerIsSpectator(myconnectindex)));
    for (int p = connecthead; p >= 0; p = connectpoint2[p])
        if (gPlayer[p].pSprite && gPlayer[p].pXSprite)
        {
            auto *s = gPlayer[p].pSprite;
            int64_t ammo = 0, armor = 0, pack = 0;
            unsigned keys = 0, weapons = 0;
            for (int value : gPlayer[p].ammoCount) ammo += value;
            for (int value : gPlayer[p].armor) armor += value;
            for (auto const& item : gPlayer[p].packSlots) pack += item.curAmount;
            for (unsigned i = 0; i < ARRAY_SIZE(gPlayer[p].hasKey); ++i) if (gPlayer[p].hasKey[i]) keys |= 1u << i;
            for (unsigned i = 0; i < ARRAY_SIZE(gPlayer[p].hasWeapon); ++i) if (gPlayer[p].hasWeapon[i]) weapons |= 1u << i;
            LOG_F(INFO, "NET player slot=%d x=%d y=%d z=%d health=%d ack=%u autoaim=%d skill=%d team=%d join_order=%llu palette=%d frags=%d weapon=%d ammo_sum=%lld armor_sum=%lld keys_mask=%u weapons_mask=%u pack_sum=%lld lives=%d spectator=%d downed=%d giveup=%d spawn_protected=%d",
                  p, int(s->x), int(s->y), int(s->z), int(gPlayer[p].pXSprite->health), netAppliedCommandSequence(p), gProfile[p].nAutoAim, gProfile[p].skill,
                  gPlayer[p].teamId, (unsigned long long)(netIsServer() ? slots[p].joinOrder : 0), int(s->pal), gPlayer[p].fragCount,
                  int(gPlayer[p].curWeapon), (long long)ammo, (long long)armor, keys, weapons, (long long)pack,
                  netCoopLivesRemaining(p), int(netCoopPlayerIsSpectator(p)), int(netCoopPlayerIsDowned(p)), netCoopGiveUpProgress(p),
                  int((spriteext[s->index].flags & SPREXT_SPAWN_PROTECTED) != 0));
        }
    if (netIsServer()) scoreboard = collectScoreboard();
    auto const pause = currentIntermission();
    LOG_F(INFO, "NET intermission active=%d remaining_ms=%u seconds=%d level_ticks=%d", int(pause.active),
          pause.remainingMs, netIntermissionSecondsRemaining(), gLevelTime);
    for (auto const& row : netGetScoreboard().rows)
        LOG_F(INFO, "NET scoreboard slot=%u generation=%u score=%d ping_ms=%u minutes=%u country=%s team=%u lives=%d downed=%d giveup=%u name=\"%s\"",
              unsigned(row.slot), row.generation, row.score, row.pingMs, row.elapsedMinutes,
              row.country.empty() ? "--" : row.country.c_str(), unsigned(row.team), row.livesRemaining,
              int(row.downed), unsigned(row.giveUpTicks), row.name.c_str());
    if (netIsLive() && gGameOptions.nGameType == kGameTypeTeams)
        LOG_F(INFO, "NET team scores blue=%d red=%d", gPlayerScores[0], gPlayerScores[1]);
    if (netIsLive())
    {
        auto const rules = netIsServer() ? serverRules() : clientServerRules;
        char aim[16];
        if (rules.usePlayerAutoAim)
            Bstrcpy(aim, "unset");
        else
            Bsnprintf(aim, sizeof(aim), "%u", rules.autoAim);
        char localRules[144] = {};
        if (netIsServer())
        {
            auto const& spawn = netServerSettings().spawn;
            Bsnprintf(localRules, sizeof(localRules), " spawn_protection=%d telefrag=%d spawn_area=%d spawn_weapon=%d minplayers=%d bots=%d",
                      serverSpawnProtectionSeconds(), int(spawn.telefrag), spawn.area, spawn.weapon,
                      minimumPlayers, activeBotCount());
        }
        LOG_F(INFO, "NET rules gametype=%d timelimit=%u scorelimit=%u maxplayers=%u autoaim=%s weaponsstay=%d difficulty=%d losekeys=%d episode=%d level=%d rotation_index=%u rotation_count=%u mapvote=%u friendly_fire=%d holster_weapon=%d chase_view=%d coop_lives=%d weapon_mode=%d item_mode=%d monster_mode=%d%s",
              int(gGameOptions.nGameType), rules.timeLimitMinutes, rules.scoreLimit, rules.maxPlayers, aim,
              int(gGameOptions.nWeaponSettings == 1), int(gGameOptions.nDifficulty), int(gGameOptions.bPlayerKeys == LOSTONDEATH),
              gGameOptions.nEpisode + 1, gGameOptions.nLevel + 1, rules.rotationIndex, rules.rotationCount, rules.mapVoteEnabled,
              int(gGameOptions.bFriendlyFire), int(netAllowHolsterWeapon()), int(netAllowChaseView()), netCoopLifeLimit(),
              int(gGameOptions.nWeaponSettings), int(gGameOptions.nItemSettings), int(gGameOptions.nMonsterSettings), localRules);
        int monsters = 0, pickups = 0;
        for (int n = headspritestat[kStatDude]; n >= 0; n = nextspritestat[n])
            if (!IsPlayerSprite(&sprite[n]) && sprite[n].extra > 0 && xsprite[sprite[n].extra].health > 0) ++monsters;
        for (int n = headspritestat[kStatItem]; n >= 0; n = nextspritestat[n]) ++pickups;
        LOG_F(INFO, "NET world monsters_alive=%d pickups=%d", monsters, pickups);
    }
#ifndef NETCODE_DISABLE
    if (host)
        LOG_F(INFO, "NET UDP sent_datagrams=%u sent_bytes=%u received_datagrams=%u received_bytes=%u", host->totalSentPackets, host->totalSentData,
              host->totalReceivedPackets, host->totalReceivedData);
#endif
}
static constexpr char kPacketDemoExtension[] = ".nbpk";

bool netIsPacketDemoExtension(const char *extension)
{
    return extension && (!Bstrcasecmp(extension, kPacketDemoExtension) || !Bstrcasecmp(extension, ".nbpd"));
}

static bool startPacketRecording(const char *path, bool automatic)
{
    if (netDemoIsRecording())
    {
        LOG_F(ERROR, "NET packet recording is already active");
        return false;
    }
    if (demoPlayback || (!netIsServer() && (!netIsClient() || !clientSnapshotReady)))
    {
        LOG_F(ERROR, "NET packet recording requires an active network game");
        return false;
    }
    int viewpoint = netIsServer() && myconnectindex < 0 ? connecthead : myconnectindex;
    if (gDedicated && automatic)
        viewpoint = firstReadyHumanPlayer();
    if (netIsServer() && (connecthead < 0 || viewpoint < 0))
    {
        LOG_F(ERROR, "NET packet recording needs an active player viewpoint; join the dedicated server first");
        return false;
    }
    recordSlot = viewpoint;
    NetDemoInfo info;
    info.protocolVersion = netwire::Version;
    info.mapCrc          = gGameOptions.uMapCRC;
    info.contentCrc      = contentCRC;
    info.tickRate        = 30;
    info.localSlot       = recordSlot;
    info.mapName         = gGameOptions.zLevelName;

    std::string recordingPath = path ? path : "";
    if (!recordingPath.empty() && recordingPath.back() != '/' && recordingPath.back() != '\\'
        && !netIsPacketDemoExtension(Bstrrchr(recordingPath.c_str(), '.')))
        recordingPath += kPacketDemoExtension;
    std::string error;
    if (!netDemoStartRecording(recordingPath.c_str(), info, error, automatic ? &recordingPath : nullptr))
    {
        LOG_F(ERROR, "NET demo: %s", error.c_str());
        return false;
    }
    recordingBaseline = {};
    bool started = false;
    if (netIsServer())
    {
        Bytes state;
        if (netSnapshotCapture(state, playerMask(), error))
        {
            if (!snapshotId)
                snapshotId = 1;
            recordNeedsWelcome = true;
            recordResetClock = false;
            started = recordServerSnapshot(state, snapshotId);
        }
        else
            LOG_F(ERROR, "NET demo snapshot: %s", error.c_str());
    }
    else
    {
        const Bytes *state = findSnapshot(clientSnapshot);
        started = state && netDemoRecordPacket(serverTick, lastWelcome) && recordClientSnapshot(*state) && recordPresentationBaseline();
    }
    if (!started)
    {
        netStopPacketRecording();
        if (automatic)
            std::remove(recordingPath.c_str());
        return false;
    }
    autoRecording = automatic;
    if (automatic)
        LOG_F(INFO, "NET demo autorecording to %s", recordingPath.c_str());
    if (!gDedicated)
        viewSetSystemMessage("Demo recording started");
    return true;
}

bool netStartPacketRecording(const char *path) { return startPacketRecording(path, false); }
bool netIsAutoPacketRecording() { return autoRecording && netDemoIsRecording(); }

void netStopPacketRecording()
{
    bool wasRecording = netDemoIsRecording();
    netDemoStopRecording();
    autoRecording = false;
    recordingBaseline = {};
    if (wasRecording && !netDemoLastError().empty())
        LOG_F(ERROR, "NET demo recording failed: %s", netDemoLastError().c_str());
}
static bool beginPacketPlayback(const char *path, std::string &error, uint64_t *duration)
{
    NetDemoInfo info;
    if (!netDemoStartPlayback(path, info, error, duration))
        return false;
    contentCRC = netContentCRC();
    if ((info.protocolVersion != netwire::Version && info.protocolVersion != netwire::PreviousDemoVersion
         && info.protocolVersion != netwire::LegacyDemoVersion)
        || info.tickRate != 30 || info.contentCrc != contentCRC)
    {
        netDemoStopPlayback();
        error = duration && info.contentCrc != contentCRC ? "Packet demo requires different game content"
                                                         : "Unsupported packet demo protocol or tick rate";
        return false;
    }
    replayInfo          = info;
    packetDemo.welcomeSlot = packetDemo.viewSlot = -1;
    replayFirstWelcome  = true;
    playbackEndReported = false;
    demoPlayback        = true;
    session = mapGeneration = 0;
    std::fill(std::begin(clientReceived), std::end(clientReceived), 0);
    playbackStart = timerGetTicks();
    netPredictReset();
    // The next main-loop pump installs the bootstrap. A legacy playback loop
    // interrupted by this console command must unwind before changing its roster.
    return true;
}

bool netStartPacketPlayback(const char *path)
{
    if (gDemo.at1)
        gDemo.StopPlayback();
    if (gDemo.at0)
        gDemo.Close();
    netDisconnect();
    std::string error;
    if (beginPacketPlayback(path, error))
        return true;
    LOG_F(ERROR, "NET demo: %s", error.c_str());
    return false;
}

bool netCyclePacketDemoView()
{
    if (!demoPlayback || !clientSnapshotReady || numplayers < 2)
        return false;
    int const next = unsigned(gViewIndex) < kMaxPlayers ? connectpoint2[gViewIndex] : -1;
    packetDemo.viewSlot = next >= 0 ? next : connecthead;
    myconnectindex = gViewIndex = packetDemo.viewSlot;
    gMe = gView = &gPlayer[myconnectindex];
    WeaponPredictReset(nullptr);
    sfxResetListener();
    viewClearKillMessages();
    viewSetSystemMessage("Viewing %s", gProfile[myconnectindex].name);
    return true;
}

bool netPacketDemoHasSelectedView()
{
    return demoPlayback && packetDemo.viewSlot >= 0;
}

bool netCanPlayPacketDemos()
{
    return !gDedicated;
}

bool netOpenPacketDemo(const char *path, std::string &error)
{
    if (!netCanPlayPacketDemos() || gNetMode != NETWORK_NONE)
    {
        error = "Disconnect before playing a packet demo";
        return false;
    }
    if (gDemo.at1)
        gDemo.StopPlayback();
    if (gDemo.at0)
        gDemo.Close();
    if (packetDemo.state.active)
        netClosePacketDemo();
    else
        disconnectSession(false);
    gStartNewGame = false;

    uint64_t duration = 0;
    if (!beginPacketPlayback(path, error, &duration))
        return false;
    packetDemo.state.active = packetDemo.state.seeking = true;
    packetDemo.state.duration = duration;
    packetDemo.state.tickRate = replayInfo.tickRate;
    packetDemo.path = path;
    return true;
}

void netClosePacketDemo()
{
    if (packetDemo.state.active)
    {
        disconnectSession(false);
        gStartNewGame = false;
        DemoPlayerResetTitleWorld();
    }
    packetDemo = {};
}

NetDemoPlayback const &netGetPacketDemoPlayback()
{
    return packetDemo.state;
}

void netSetPacketDemoPaused(bool paused)
{
    auto &state = packetDemo.state;
    if (!state.active || state.paused == paused)
        return;
    if (!paused && packetDemo.finished)
        netSeekPacketDemo(0);
    packetDemo.progress = double(state.position);
    packetDemo.lastClock = timerGetFractionalTicks();
    state.paused = paused;
}

void netSetPacketDemoSpeed(double speed)
{
    if (packetDemo.state.active && std::isfinite(speed))
        packetDemo.state.speed = clamp(speed, 0.125, 8.0);
}

void netSeekPacketDemo(uint64_t position)
{
    auto &state = packetDemo.state;
    if (!state.active)
        return;
    state.seeking = true;
    packetDemo.seekTarget = std::min(position, state.duration);
    packetDemo.rewind = packetDemo.seekTarget < state.position || (packetDemo.finished && packetDemo.seekTarget == 0);
}

bool netDemoReplayPacket(const uint8_t *data, size_t size)
{
    netwire::Header h;
    netwire::Reader body(nullptr, 0);
    if (!netwire::decode(data, size, h, body, replayInfo.protocolVersion)
        || (h.type != netwire::Welcome && h.type != netwire::Snapshot && h.type != netwire::Event && h.type != netwire::Chat && h.type != netwire::TeamChat && h.type != netwire::Taunt
            && h.type != netwire::VoteStatus && h.type != netwire::VoteOptions && h.type != netwire::Scoreboard && h.type != netwire::Intermission))
        return false;
    return acceptClientPacket(data, size, true);
}
void netSendEvent(const uint8_t* data, size_t size, int target)
{
#ifndef NETCODE_DISABLE
    if (!netIsServer() || !data || !size || size > 1024 || target < -1 || target >= kMaxPlayers)
        return;
    netwire::Writer w;
    w.u32(serverTick);
    w.bytes(data, size);
    if (netDemoIsRecording() && recordSlot >= 0 && (target < 0 || target == recordSlot || (gDedicated && autoRecording))
        && slots[recordSlot].active && !recordNeedsWelcome)
        netDemoRecordPacket(serverTick, envelope(netwire::Event, w.data));
    if (target >= 0)
    {
        if (slots[target].ready)
            sendTo(slots[target].peer, netwire::Event, w.data);
    }
    else
    {
        for (auto &c : slots)
            if (c.ready)
                sendTo(c.peer, netwire::Event, w.data);
    }
#else
    UNREFERENCED_PARAMETER(data);
    UNREFERENCED_PARAMETER(size);
    UNREFERENCED_PARAMETER(target);
#endif
}
