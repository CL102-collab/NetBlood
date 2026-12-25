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
#pragma once
#include "compat.h"
#include "build.h"
#include "controls.h"
#include "netmaster.h"
#include "netscoreboard.h"
#include "playerlimits.h"
#include <string>

enum PACKETMODE {
    PACKETMODE_0 = 0,
    PACKETMODE_1,
    PACKETMODE_2,
    PACKETMODE_3,
};

enum NETWORKMODE {
    NETWORK_NONE = 0,
    NETWORK_SERVER,
    NETWORK_CLIENT
};

enum PLAYERKEYSMODE {
    LOSTONDEATH = 0,
    KEPTONRESPAWN,
    SHARED
};

#define kNetDefaultPort 23513

extern bool gStartNewGame;
extern PACKETMODE gPacketMode;
extern ClockTicks gNetFifoClock;
extern int gNetFifoTail;
extern int gNetFifoHead[kMaxPlayers];
extern int gPredictTail;
extern int gNetFifoMasterTail;
extern GINPUT gFifoInput[256][kMaxPlayers];
extern int myMinLag[kMaxPlayers];
extern int otherMinLag;
extern int myMaxLag;
extern unsigned int gChecksum[4];
extern unsigned int gCheckFifo[256][kMaxPlayers][4];
extern int gCheckHead[kMaxPlayers];
extern int gSendCheckTail;
extern int gCheckTail;
extern int gInitialNetPlayers;
extern int gBufferJitter;
extern int gPlayerReady[kMaxPlayers];
extern bool bNoResend;
extern bool gRobust;
extern bool bOutOfSync;
extern bool ready2send;
extern NETWORKMODE gNetMode;
extern char gNetAddress[254];
extern int gNetPort;
extern char gNetStunServer[300];
extern char gNetPassword[129];
extern char gNetMasterServers[netmaster::kMasterConfigSize];
extern netmaster::Registration gNetMasterRegistration;
bool netValidatePassword(const char* value, std::string& error);
void netParsePasswordOption(const char* value);
void netApplyPasswordOption();
bool netServerHasPassword();
void netSetServerPassword(const char* value);
const std::string& netGetServerName();
bool netSetServerName(const std::string& value, std::string& error);
bool netValidateStunSetting(const char* value, std::string& error);
void netParseStunOption(const char* value);
void netApplyStunOption();
void netPrintStunStatus();
constexpr int kNetStunEndpointColors = 8;
const char* netGetListenStunEndpoint(int* colorIndex = nullptr);
#ifdef __EMSCRIPTEN__
const char* netGetListenLocalEndpoint();
#endif
std::string netGetScoreboardEndpoint(int& colorIndex);

// Presentation-only session information. Packet demos never expose a live
// endpoint, and clients only become connected after their first snapshot.
struct NetPresenceInfo
{
    bool server = false;
    uint32_t session = 0;
    int players = 0, maxPlayers = 0;
    std::string address;
    std::string joinUri;
    uint16_t port = 0;
};
bool netGetPresenceInfo(NetPresenceInfo& info);


struct PKT_STARTGAME {
    short version;
    char gameType, difficulty, monsterSettings, weaponSettings, itemSettings, respawnSettings;
    char episodeId, levelId;
    int unk;
    char userMap, userMapName[BMAX_PATH];
    int weaponsV10x;
    bool bFriendlyFire;
    PLAYERKEYSMODE bPlayerKeys;
};

extern PKT_STARTGAME gPacketStartGame;


void netResetState(void);
void netResetToSinglePlayer(bool resetMenu = true);
void netBroadcastMessage(int nPlayer, const char *pzMessage);
bool netTeamChatAvailable();
bool netSendChat(const char* text, bool teamOnly);
void netWaitForEveryone(char a1);
void netGetPackets(void);
void netBroadcastTaunt(int nPlayer, int nTaunt);
void CalcGameChecksum(void);
void netBroadcastPlayerLogoff(int nPlayer);
void netBroadcastMyLogoff(bool bRestart);
enum class NetInitResult { Initialized, Failure, ListenBindFailed };
NetInitResult netInitialize(bool bConsole, int listenMinPlayers = 0);
void netBroadcastPlayerInfo(int nPlayer);
void netCheckSync(void);
void netMasterUpdate(void);
void netGetInput(void);
void netPlayerQuit(int nPlayer);
void netUpdate(void);
void netDeinitialize(void);
struct BloodSpawnRules;
void netBroadcastNewGame(int coopLives, int autoAim, int spawnProtectionSeconds, bool exitLevel, const BloodSpawnRules& spawn);

// Authoritative protocol lifecycle; offline FIFO/demo behavior is unchanged.
extern int gNetPacketCopies;
extern int gNetSnapshotRate;
bool netIsLive();
bool netIsServer();
bool netIsClient();
int netServerHumanPlayerCount();
// Remains true while displaying the final frame after a packet demo ends.
bool netIsDemoPlayback();
int netLocalAutoAim();
bool netCanSetLocalAutoAim();
bool netSetLocalAutoAim(int mode);
// Authoritative Bloodbath permissions; offline and other game modes allow both.
bool netAllowHolsterWeapon();
bool netAllowChaseView();
int netCoopLifeLimit(); // Zero outside limited co-op sessions.
int netCoopLivesRemaining(int player); // Includes the current life; -1 if unlimited.
bool netCoopPlayerIsSpectator(int player);
bool netCoopPlayerIsDowned(int player);
int netCoopGiveUpProgress(int player); // Percent of the three-second hold.
void netOnPlayerDowned(int player);
bool netProcessCoopDownedInput(int player, bool useHeld);
void netOnPlayerRevived(int player, int rescuer);
void netOnPlayerDeath(int player);
void netOnPlayerSpawned(int player, bool respawn);
bool netPlayerHasSpawnProtection(int player);
unsigned netPlayerSpawnProtectionSeconds(int player);
bool netClientHasSnapshot();
bool netWaitForIdleServer();
bool netServerBeginTick();
fix16_t netServerInterpolationFraction();
void netServerEndTick();
void netOnLevelStarted();
void netOnLevelChanging();
void netOnPlayerStarting(int player);
void netQueueEpisodeOutro(int episode, int level);
bool netCinematicActive();
void netBeginIntermission();
bool netIntermissionActive();
bool netIntermissionFinished();
int netIntermissionSecondsRemaining();
void netDrawCinematic();
void netClientPump();
void netDrawConnectionStatus();
void netPrintStatus();
void netParseRconPasswordOption(const char* value);
void netRegisterRconConsole();
void netPumpRcon();
void netDisconnect(bool resetMenu = true);
bool netIsPacketDemoExtension(const char *extension);
extern int32_t gDemoAutorecord;
extern bool gRecordServerDemos;
bool netStartPacketRecording(const char *path);
bool netIsAutoPacketRecording();
void netStopPacketRecording();
bool netStartPacketPlayback(const char *path);
bool netCyclePacketDemoView();
bool netPacketDemoHasSelectedView();
bool netDemoReplayPacket(const uint8_t *data, size_t size);

struct NetDemoPlayback
{
    bool active = false;
    bool paused = false;
    bool seeking = false;
    uint64_t position = 0;
    uint64_t duration = 0;
    uint32_t tickRate = 30;
    double speed = 1.;
    std::string error;
};
bool netCanPlayPacketDemos();
bool netOpenPacketDemo(const char *path, std::string &error);
void netClosePacketDemo();
NetDemoPlayback const &netGetPacketDemoPlayback();
void netSetPacketDemoPaused(bool paused);
void netSetPacketDemoSpeed(double speed);
void netSeekPacketDemo(uint64_t position);

void netSendEvent(const uint8_t* data, size_t size, int target = -1);
bool netInServerTick();
uint32_t netAppliedCommandSequence(int player);
struct NetLagCompensationTime;
bool netGetLagCompensationTime(int player, NetLagCompensationTime &time);
void netPrepareCurrentMapSettings();
int netTeamShufflePlayerCount();
bool netShuffleTeams(std::string& error);
void netCallMapVote(const char* action, const char* mapName);
void netCastMapVote(bool yes);
void netListVoteMaps();
void netPrintVoteStatus();
int netDrawMapVote(int y);
const netscoreboard::State& netGetScoreboard();
struct NetScoreboardLimits
{
    int remainingSeconds = -1; // No active time limit.
    uint32_t scoreLimit = 0;
};
NetScoreboardLimits netGetScoreboardLimits();
bool netScoreboardRowIsLocal(const netscoreboard::Row& row);
