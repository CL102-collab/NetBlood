// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "netspawn.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Dedicated rules live outside GAMEOPTIONS to preserve the legacy demo layout.
constexpr int kNetAutoAimUnset = -1;
constexpr int kNetMaxSpawnProtectionSeconds = 30;
enum BloodSpawnWeapon
{
    kBloodSpawnPitchfork = 0,
    kBloodSpawnRandomWeapon = 12,
    kBloodSpawnAllWeapons = 13,
};

struct BloodSpawnRules
{
    int area = kNetSpawnRandom;
    int weapon = kBloodSpawnPitchfork;
    bool telefrag = true;
};

struct NetServerSettings
{
    int gameType = 1;
    int maxPlayers = 8;
    int minPlayers = 0;
    int autoAim = kNetAutoAimUnset;
    int weaponSettings = 1; // No respawn, permanent, respawn, respawn with markers.
    int itemSettings = 0; // No respawn, respawn, respawn with markers.
    int monsterSettings = -1; // None, spawn, respawn; -1 selects the game-type default.
    bool friendlyFire = false;
    bool holsterWeapon = false; // Bloodbath only.
    bool chaseView = false; // Bloodbath only.
    bool exitLevel = false; // Competitive games only; co-op always allows exits.
    bool mapVoteEnabled = true;
    int timeLimitMinutes = 0;
    int scoreLimit = 0;
    int spawnProtectionSeconds = 0;
    BloodSpawnRules spawn;
    int difficulty = 2;
    int coopLives = 4; // Includes the initial life; replenished each level. Zero keeps legacy respawning.
    bool loseKeys = true;
    int episode = 0; // one-based; zero means no episode was selected explicitly
    size_t rotationIndex = 0;
    size_t rotationCount = 0;
    std::string mapList;
};

enum class NetServerLimit { NotReached, Time, Score };
// Gameplay ticks run at 30 Hz. Use wide arithmetic for long-running servers.
inline NetServerLimit netServerLimitReached(const NetServerSettings& settings, uint64_t elapsedTicks,
                                            const int* scores, size_t scoreCount)
{
    if (settings.timeLimitMinutes > 0 && elapsedTicks >= uint64_t(settings.timeLimitMinutes) * 60 * 30)
        return NetServerLimit::Time;
    if (settings.scoreLimit > 0 && settings.gameType >= 2)
        for (size_t i = 0; i < scoreCount; ++i)
            if (scores[i] >= settings.scoreLimit)
                return NetServerLimit::Score;
    return NetServerLimit::NotReached;
}

const NetServerSettings& netServerSettings();
void netServerParseOption(const char* name, const char* value);
void netServerValidateOptions(int gameType, bool hasUserMap);
void netServerInitializeSettings();
void netServerApplySettings();
void netServerPrepareUserMap(const char* name);
bool netServerPrepareEpisodeLevel(int episode, int level);
void netServerCheckLimits();
// Called from the network pump while gameplay is frozen for the final scoreboard.
void netServerUpdateIntermission();
// Clear a deferred limit transition when an administrator changes maps or the session ends.
void netServerCancelIntermission();
void netServerSetListenExitLevel(bool enabled);
void netServerSetListenSpawnRules(const BloodSpawnRules& spawn);
bool netServerAllowsLevelExit();
bool netServerHandleLevelExit(int exitType);
void netServerAdvanceMap();
void netServerRestartLevel();

enum class NetServerVoteAction { Map, Restart, Next, Shuffle };
// Competitive map targets are the configured rotation entries. All multiplayer
// modes expose Restart, co-op also exposes Next, and teams expose Shuffle.
// Restart and Shuffle do not require a rotation.
// The network layer binds resolved votes to a map generation.
std::vector<std::string> netServerVoteMaps();
bool netServerResolveVote(NetServerVoteAction action, const std::string& map,
                          size_t& rotationIndex, std::string& error);
bool netServerApplyVote(NetServerVoteAction action, size_t rotationIndex, std::string& error);
bool netServerApplyRconAction(NetServerVoteAction action, const std::string& map, std::string& error);
