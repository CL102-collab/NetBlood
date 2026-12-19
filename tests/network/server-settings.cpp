// SPDX-License-Identifier: GPL-2.0-or-later
// Run the real dedicated rule parser and limit checker against controlled state.
// Section GC removes unrelated startup, filesystem and map-loading functions.
#include "../../source/blood/src/netserver.cpp"

#include <cstdio>
#include <cstdlib>
#include <cstdarg>
#include <limits>
#include <stdexcept>

bool gDedicated = true, gGameStarted = true, gStartNewGame = false;
bool ready2send = true;
int gLevelTime = 0;
int gNextLevel = 0;
int32_t gAutoAim = 1;
int gNetPlayers = 8, gNetPort = kNetDefaultPort;
int connecthead = -1, connectpoint2[MAXMULTIPLAYERS];
GAMEOPTIONS gGameOptions = {};
PKT_STARTGAME gPacketStartGame = {};
EPISODEINFO gEpisodeInfo[kMaxEpisodes] = {};
int gEpisodeCount = kMaxEpisodes;
static bool isServer = true;
static bool isLive = true;
static bool cinematicActive = false;
static bool intermissionActive = false;
static uint32_t nowMilliseconds = 0, intermissionStarted = 0;
static unsigned intermissions = 0;
static int queuedOutros = 0, outroEpisode = -1, outroLevel = -1;
static int preparedMaps = 0;
static std::string readMapName;
static bool mapReadable = true, shuffleSucceeds = true;
static int shufflePlayers = 2, shuffles = 0;
void _SetErrorLoc(const char*, int) {}
void _ThrowError(const char* format, ...)
{
    char message[1024];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(message, sizeof(message), format, arguments);
    va_end(arguments);
    throw std::runtime_error(message);
}
bool netIsServer() { return isServer; }
bool netIsLive() { return isLive; }
int netTeamShufflePlayerCount() { return shufflePlayers; }
bool netShuffleTeams(std::string& error)
{
    if (!shuffleSucceeds)
    {
        error = "The player roster changed before the shuffle could be applied.";
        return false;
    }
    ++shuffles;
    return true;
}
bool netCinematicActive() { return cinematicActive; }
bool netIntermissionActive() { return intermissionActive; }
bool netIntermissionFinished() { return intermissionActive && nowMilliseconds - intermissionStarted >= 15000; }
void netBeginIntermission()
{
    if (intermissionActive) return;
    intermissionActive = true;
    intermissionStarted = nowMilliseconds;
    ++intermissions;
}
void netQueueEpisodeOutro(int episode, int level)
{
    ++queuedOutros;
    outroEpisode = episode;
    outroLevel = level;
}
void levelSetupOptions(int episode, int level)
{
    gGameOptions.nEpisode = episode;
    gGameOptions.nLevel = level;
    std::strcpy(gGameOptions.zLevelName, gEpisodeInfo[episode].levelsInfo[level].Filename);
}
// Vote application retains the custom-map loading branch at link time. These
// policy scenarios use stock metadata; unexpected filesystem use is a failure.
void ChangeExtension(char*, const char*) { std::abort(); }
IniFile::IniFile(const char*, char) { std::abort(); }
IniFile::~IniFile() {}
void levelLoadMapInfo(IniFile*, LEVELINFO*, const char*) { std::abort(); }
bool netMapRead(const char* name, std::vector<uint8_t>&, std::string& error)
{
    readMapName = name;
    if (!mapReadable) error = "Map file is missing.";
    return mapReadable; // File I/O is outside this policy test.
}
void netPrepareCurrentMapSettings()
{
    ++preparedMaps;
    // The real network bootstrap marks named custom maps for registration.
    // Restart must suppress that registration while preserving the map's
    // standalone identity in GAMEOPTIONS for subsequent voting policy.
    gPacketStartGame.userMap = gGameOptions.szUserMap[0] != 0;
    gPacketStartGame.episodeId = gGameOptions.nEpisode;
    gPacketStartGame.levelId = gGameOptions.nLevel;
}
int seqRegisterClient(void (*)(int, int)) { return 0; }
void levelGetNextLevels(int episode, int level, int* normal, int* secret)
{
    *normal = gEpisodeInfo[episode].levelsInfo[level].EndingA;
    *secret = gEpisodeInfo[episode].levelsInfo[level].EndingB;
}
namespace loguru {
Verbosity current_verbosity_cutoff() { return Verbosity_OFF; }
void log(Verbosity, const char*, unsigned, const char*, ...) {}
}

namespace {
unsigned assertions = 0;
void check(bool condition, const char* expression, int line)
{
    ++assertions;
    if (!condition) { std::fprintf(stderr, "FAIL line %d: %s\n", line, expression); std::exit(1); }
}
#define CHECK(value) check(bool(value), #value, __LINE__)

void reset()
{
    settings = NetServerSettings();
    settings.gameType = kGameTypeBloodBath;
    hasDedicatedOptions = hasMaxPlayers = hasServerPlayers = hasAutoAim = false;
    hasDifficulty = hasLoseKeys = hasCoopLives = false;
    serverPlayers = 8;
    pendingAdvance = false;
    pendingLimit = NetServerLimit::NotReached;
    rotation.clear();
    initialMaps.clear();
    gDedicated = gGameStarted = isServer = true;
    isLive = true;
    netServerSetListenExitLevel(false);
    gStartNewGame = false;
    cinematicActive = false;
    intermissionActive = false;
    intermissions = 0;
    nowMilliseconds = intermissionStarted = 0;
    preparedMaps = 0;
    readMapName.clear();
    mapReadable = shuffleSucceeds = true;
    shufflePlayers = 2;
    shuffles = 0;
    queuedOutros = 0;
    outroEpisode = outroLevel = -1;
    ready2send = 1;
    gLevelTime = 0;
    gGameOptions = {};
    gGameOptions.nEpisode = 1;
    gGameOptions.nLevel = 0;
    nextEpisode = nextLevel = -9;
    connecthead = 0;
    std::fill(std::begin(connectpoint2), std::end(connectpoint2), -1);
    for (auto& player : gPlayer) player.fragCount = 0;
    std::fill(std::begin(gPlayerScores), std::end(gPlayerScores), 0);
}

void playerCapacityRules()
{
    reset();
    netServerValidateOptions(kGameTypeCoop, false);
    CHECK(settings.maxPlayers == 8 && gNetPlayers == 8);

    for (const char* option : {"server", "maxplayers"})
    {
        reset();
        netServerParseOption(option, "16");
        netServerValidateOptions(kGameTypeCoop, false);
        CHECK(settings.maxPlayers == 16 && gNetPlayers == 16);

        reset();
        bool rejected = false;
        try { netServerParseOption(option, "17"); }
        catch (const std::runtime_error&) { rejected = true; }
        CHECK(rejected);
    }

    reset();
    gDedicated = false;
    netServerParseOption("server", "16");
    netServerValidateOptions(kGameTypeBloodBath, false);
    CHECK(gNetPlayers == 16);
}

void autoAimRules()
{
    for (bool explicitUnset : {false, true})
    {
        reset();
        if (explicitUnset)
            netServerParseOption("autoaim", "UnSeT");
        gAutoAim = 1;
        for (auto& profile : gProfile) profile.nAutoAim = 3;
        netServerValidateOptions(kGameTypeBloodBath, false);
        netServerApplySettings();
        CHECK(netServerSettings().autoAim == kNetAutoAimUnset && gAutoAim == 1);
        for (auto const& profile : gProfile) CHECK(profile.nAutoAim == 3);
    }

    const char* names[] = { "off", "on", "HiTsCaN" };
    for (int aim = 0; aim < 3; ++aim)
    {
        reset();
        netServerParseOption("autoaim", names[aim]);
        netServerValidateOptions(kGameTypeBloodBath, false);
        netServerApplySettings();
        CHECK(netServerSettings().autoAim == aim && gAutoAim == aim);
        for (auto const& profile : gProfile) CHECK(profile.nAutoAim == aim);
    }

    reset();
    gDedicated = false;
    netServerValidateOptions(kGameTypeBloodBath, false);
    CHECK(netServerSettings().autoAim == 0);

    const char* listenModes[] = { "unset", "off", "on", "hitscan" };
    for (int aim = kNetAutoAimUnset; aim < 3; ++aim)
    {
        reset();
        gDedicated = false;
        netServerParseOption("autoaim", listenModes[aim - kNetAutoAimUnset]);
        netServerValidateOptions(kGameTypeBloodBath, false);
        CHECK(netServerSettings().autoAim == aim);
    }

    reset();
    gDedicated = isServer = false;
    netServerParseOption("autoaim", "unset");
    bool rejected = false;
    try { netServerValidateOptions(kGameTypeBloodBath, false); }
    catch (const std::runtime_error&) { rejected = true; }
    CHECK(rejected);
}

void pickupAndMonsterRules()
{
    const char* weapons[] = {"norespawn", "permanent", "respawn", "markers"};
    const char* items[] = {"norespawn", "respawn", "markers"};
    const char* monsters[] = {"none", "spawn", "respawn"};
    for (int gameType : {kGameTypeCoop, kGameTypeBloodBath, kGameTypeTeams})
    {
        reset();
        // Startup configuration must not inherit an old game's pickup or
        // monster fields. Co-op's legacy default spawns monsters once.
        gGameOptions.nWeaponSettings = 3;
        gGameOptions.nItemSettings = 2;
        gGameOptions.nMonsterSettings = 2;
        netServerValidateOptions(gameType, false);
        netServerApplySettings();
        CHECK(gGameOptions.nWeaponSettings == 1);
        CHECK(gGameOptions.nItemSettings == 0);
        CHECK(gGameOptions.nMonsterSettings == (gameType == kGameTypeCoop ? 1 : 0));
        CHECK(settings.monsterSettings == int(gGameOptions.nMonsterSettings));

        for (int weapon = 0; weapon < 4; ++weapon)
            for (int item = 0; item < 3; ++item)
                for (int monster = 0; monster < 3; ++monster)
                {
                    reset();
                    netServerParseOption("weaponsstay", weapons[weapon]);
                    netServerParseOption("itemsstay", items[item]);
                    netServerParseOption("monsters", monsters[monster]);
                    netServerValidateOptions(gameType, false);
                    netServerApplySettings();
                    CHECK(settings.weaponSettings == weapon && gGameOptions.nWeaponSettings == weapon);
                    CHECK(settings.itemSettings == item && gGameOptions.nItemSettings == item);
                    CHECK(settings.monsterSettings == monster && gGameOptions.nMonsterSettings == monster);
                    CHECK(gGameOptions.nGameType == gameType);

                    // Stock-map rotation must reinstall the chosen modes even
                    // when intervening map setup has overwritten GAMEOPTIONS.
                    rotation = {"E2M1", "E2M2"};
                    settings.rotationCount = rotation.size();
                    for (int level = 0; level < 2; ++level)
                    {
                        MapEntry entry = {};
                        entry.episode = 1;
                        entry.level = level;
                        std::strcpy(entry.metadata.Filename, rotation[level].c_str());
                        initialMaps.push_back(entry);
                    }
                    gGameOptions.nWeaponSettings = (weapon + 1) % 4;
                    gGameOptions.nItemSettings = (item + 1) % 3;
                    gGameOptions.nMonsterSettings = (monster + 1) % 3;
                    netServerAdvanceMap();
                    CHECK(settings.rotationIndex == 1 && preparedMaps == 1);
                    CHECK(gGameOptions.nWeaponSettings == weapon);
                    CHECK(gGameOptions.nItemSettings == item);
                    CHECK(gGameOptions.nMonsterSettings == monster);
                }
    }

    struct ModeCase { const char* option; const char* value; int expected; };
    for (const auto& rule : {
             ModeCase{"weaponsstay", "NoReSpAwN", 0}, ModeCase{"weaponsstay", "PERMANENT", 1},
             ModeCase{"weaponsstay", "ReSpAwN", 2}, ModeCase{"weaponsstay", "MARKERS", 3},
             ModeCase{"itemsstay", "NoReSpAwN", 0}, ModeCase{"itemsstay", "RESPAWN", 1},
             ModeCase{"itemsstay", "MaRkErS", 2}, ModeCase{"monsters", "NONE", 0},
             ModeCase{"monsters", "SpAwN", 1}, ModeCase{"monsters", "RESPAWN", 2}})
    {
        reset();
        netServerParseOption(rule.option, rule.value);
        netServerValidateOptions(kGameTypeTeams, false);
        netServerApplySettings();
        int const installed = !std::strcmp(rule.option, "weaponsstay") ? gGameOptions.nWeaponSettings
            : !std::strcmp(rule.option, "itemsstay") ? gGameOptions.nItemSettings : gGameOptions.nMonsterSettings;
        CHECK(installed == rule.expected);
    }

    for (const auto& option : {"weaponsstay", "itemsstay", "monsters"})
    {
        for (const char* value : {static_cast<const char*>(nullptr), "", "invalid", "1", "respawn-extra", " respawn", "on", "off", "ON", "OFF"})
        {
            reset();
            bool rejected = false;
            try { netServerParseOption(option, value); }
            catch (const std::runtime_error& error)
            {
                rejected = true;
                CHECK(std::string(error.what()).find(option) != std::string::npos);
            }
            CHECK(rejected);
        }
        reset();
        netServerParseOption(option, "respawn");
        gDedicated = false;
        bool rejected = false;
        try { netServerValidateOptions(kGameTypeBloodBath, false); }
        catch (const std::runtime_error& error)
        {
            rejected = true;
            CHECK(std::string(error.what()).find("dedicated") != std::string::npos);
        }
        CHECK(rejected);
    }

    // The CLI translates dedicated -nodudes to monsters=none. Repeated
    // explicit settings use their command-line order, including this alias.
    reset();
    netServerParseOption("monsters", "none");
    netServerParseOption("monsters", "respawn");
    netServerValidateOptions(kGameTypeBloodBath, false);
    netServerApplySettings();
    CHECK(gGameOptions.nMonsterSettings == 2);
    netServerParseOption("monsters", "none");
    netServerApplySettings();
    CHECK(gGameOptions.nMonsterSettings == 0);

    reset();
    netServerParseOption("weaponsstay", "markers");
    netServerParseOption("weaponsstay", "respawn");
    netServerParseOption("itemsstay", "markers");
    netServerParseOption("itemsstay", "norespawn");
    netServerValidateOptions(kGameTypeCoop, false);
    netServerApplySettings();
    CHECK(gGameOptions.nWeaponSettings == 2 && gGameOptions.nItemSettings == 0);
    gDedicated = false;
    gGameOptions.nWeaponSettings = 3;
    gGameOptions.nItemSettings = 2;
    gGameOptions.nMonsterSettings = 0;
    netServerApplySettings();
    CHECK(gGameOptions.nWeaponSettings == 3 && gGameOptions.nItemSettings == 2 && gGameOptions.nMonsterSettings == 0);
}

void limitBoundaries()
{
    NetServerSettings rule;
    int scores[] = {-100, 0, 4, 9};
    CHECK(netServerLimitReached(rule, UINT64_MAX, scores, 4) == NetServerLimit::NotReached);
    rule.gameType = kGameTypeBloodBath;
    rule.timeLimitMinutes = 1;
    CHECK(netServerLimitReached(rule, 1799, nullptr, 0) == NetServerLimit::NotReached);
    CHECK(netServerLimitReached(rule, 1800, nullptr, 0) == NetServerLimit::Time);
    CHECK(netServerLimitReached(rule, UINT64_MAX, nullptr, 0) == NetServerLimit::Time);
    rule.timeLimitMinutes = 10080;
    CHECK(netServerLimitReached(rule, 18143999, nullptr, 0) == NetServerLimit::NotReached);
    CHECK(netServerLimitReached(rule, 18144000, nullptr, 0) == NetServerLimit::Time);
    rule.timeLimitMinutes = 0;
    rule.scoreLimit = 10;
    CHECK(netServerLimitReached(rule, UINT64_MAX, scores, 4) == NetServerLimit::NotReached);
    scores[3] = 10;
    CHECK(netServerLimitReached(rule, 0, scores, 4) == NetServerLimit::Score);
    CHECK(netServerLimitReached(rule, 0, scores, 3) == NetServerLimit::NotReached);
    rule.gameType = kGameTypeTeams;
    CHECK(netServerLimitReached(rule, 0, scores, 4) == NetServerLimit::Score);
    rule.gameType = kGameTypeCoop;
    CHECK(netServerLimitReached(rule, UINT64_MAX, scores, 4) == NetServerLimit::NotReached);
    rule.gameType = kGameTypeBloodBath;
    rule.scoreLimit = INT_MAX;
    scores[3] = INT_MAX - 1;
    CHECK(netServerLimitReached(rule, 0, scores, 4) == NetServerLimit::NotReached);
    scores[3] = INT_MAX;
    CHECK(netServerLimitReached(rule, 0, scores, 4) == NetServerLimit::Score);
    rule.timeLimitMinutes = 1;
    CHECK(netServerLimitReached(rule, 1800, scores, 4) == NetServerLimit::Time);
}

void authoritativeScores()
{
    // The real checker must read active individual frag counts for Bloodbath.
    reset(); settings.scoreLimit = 5;
    connectpoint2[0] = 3;
    gPlayer[1].fragCount = 100; // Disconnected stale slot must not finish a map.
    gPlayerScores[0] = 100; // Team scores do not count in Bloodbath.
    gPlayer[3].fragCount = 4;
    netServerCheckLimits(); CHECK(!pendingAdvance);
    gPlayer[3].fragCount = 5;
    netServerCheckLimits(); CHECK(intermissionActive && pendingLimit == NetServerLimit::Score);
    CHECK(!pendingAdvance && !gStartNewGame);
    CHECK((gGameOptions.uGameFlags & kGameFlagContinuing) == 0);
    CHECK(nextEpisode == -9 && nextLevel == -9);
    nowMilliseconds = 14999;
    netServerUpdateIntermission(); CHECK(preparedMaps == 0 && !gStartNewGame);
    nowMilliseconds = 15000;
    netServerUpdateIntermission(); CHECK(preparedMaps == 1 && gStartNewGame);
    CHECK(nextEpisode == 1 && nextLevel == 0 && pendingLimit == NetServerLimit::NotReached);

    // Teams use team counters; individual frags cannot prematurely end a map.
    reset(); settings.gameType = kGameTypeTeams; settings.scoreLimit = 20;
    gPlayer[0].fragCount = 100;
    gPlayerScores[0] = 19; gPlayerScores[1] = -1;
    netServerCheckLimits(); CHECK(!pendingAdvance);
    gPlayerScores[1] = 20;
    netServerCheckLimits(); CHECK(intermissionActive && pendingLimit == NetServerLimit::Score);
    CHECK(!pendingAdvance && !gStartNewGame);

    reset(); settings.scoreLimit = 1; connecthead = -1;
    gPlayer[0].fragCount = 100;
    netServerCheckLimits(); CHECK(!pendingAdvance);
}

void joiningPlayerScoreReset()
{
    reset();
    gPlayer[0].fragCount = 8;
    gPlayer[3].fragCount = 17;
    std::fill(std::begin(gPlayer[3].fragInfo), std::end(gPlayer[3].fragInfo), 9);
    for (int i = 0; i < kMaxPlayers; ++i) {
        gPlayerScores[i] = 10 + i;
        gPlayerScoreTicks[i] = 100 + i;
    }
    // Hot-join uses this mode: initialize the joining player's personal score
    // while retaining an ongoing team's progress toward the configured limit.
    playerResetScores(3, false);
    CHECK(gPlayer[3].fragCount == 0 && gPlayer[0].fragCount == 8);
    for (int i = 0; i < kMaxPlayers; ++i) {
        CHECK(gPlayer[3].fragInfo[i] == 0);
        CHECK(gPlayerScores[i] == 10 + i);
        CHECK(int(gPlayerScoreTicks[i]) == 100 + i);
    }
    // The existing default remains appropriate for beginning a fresh match.
    playerResetScores(3);
    for (int i = 0; i < kMaxPlayers; ++i) {
        CHECK(gPlayerScores[i] == 0);
        CHECK(int(gPlayerScoreTicks[i]) == 0);
    }
}

void clockAndGuards()
{
    reset(); settings.timeLimitMinutes = 1; connecthead = -1;
    gLevelTime = 1799;
    netServerCheckLimits(); CHECK(!pendingAdvance);
    gLevelTime = 1800;
    netServerCheckLimits(); CHECK(intermissionActive); // Empty servers still rotate after the pause.
    netServerCheckLimits(); CHECK(intermissions == 1 && !pendingAdvance);
    CHECK(pendingLimit == NetServerLimit::Time);
    nowMilliseconds = 14999;
    netServerUpdateIntermission(); CHECK(preparedMaps == 0 && !gStartNewGame);
    nowMilliseconds = 15000;
    netServerUpdateIntermission(); CHECK(preparedMaps == 1 && gStartNewGame);
    netServerUpdateIntermission(); CHECK(preparedMaps == 1); // Only once, even before the new map loads.
    for (int guard = 0; guard < 4; ++guard) {
        reset(); settings.timeLimitMinutes = 1; gLevelTime = 1800;
        if (guard == 0) gDedicated = false;
        if (guard == 1) isServer = false;
        if (guard == 2) gGameStarted = false;
        if (guard == 3) gStartNewGame = true;
        netServerCheckLimits(); CHECK(!pendingAdvance && !intermissionActive);
    }
}

void intermissionRotation()
{
    for (bool timeLimit : {false, true})
    {
        reset();
        rotation = {"E2M1", "E2M2"};
        settings.rotationCount = rotation.size();
        settings.rotationIndex = 1; // Verify wrapping to the first map after the pause.
        for (int level = 0; level < 2; ++level)
        {
            MapEntry entry = {};
            entry.episode = 1;
            entry.level = level;
            std::strcpy(entry.metadata.Filename, rotation[level].c_str());
            initialMaps.push_back(entry);
        }
        gGameOptions.nLevel = 1;
        std::strcpy(gGameOptions.zLevelName, "E2M2");
        if (timeLimit) { settings.timeLimitMinutes = 1; gLevelTime = 1800; }
        else { settings.scoreLimit = 5; gPlayer[0].fragCount = 5; }
        nowMilliseconds = 20000;
        netServerCheckLimits();
        CHECK(intermissions == 1 && !pendingAdvance && !gStartNewGame);
        CHECK(settings.rotationIndex == 1 && gGameOptions.nLevel == 1);
        CHECK(!(gGameOptions.uGameFlags & kGameFlagContinuing));

        // Exits, resolved votes, and an already-passed vote must not skip the pause.
        std::string error;
        size_t index = 99;
        CHECK(netServerHandleLevelExit(kLevelExitNormal) && !pendingAdvance);
        CHECK(!netServerResolveVote(NetServerVoteAction::Map, "E2M1", index, error));
        CHECK(!netServerApplyVote(NetServerVoteAction::Map, 0, error));
        CHECK(index == 99 && !error.empty());
        netServerAdvanceMap();
        CHECK(settings.rotationIndex == 1 && preparedMaps == 0 && !gStartNewGame);

        for (uint32_t elapsed : {0u, 1000u, 14999u})
        {
            nowMilliseconds = 20000 + elapsed;
            netServerCheckLimits();
            netServerUpdateIntermission();
            CHECK(intermissions == 1 && !gStartNewGame && preparedMaps == 0);
            CHECK(settings.rotationIndex == 1 && gGameOptions.nLevel == 1);
            CHECK(gLevelTime == (timeLimit ? 1800 : 0));
        }
        nowMilliseconds = 35000;
        netServerUpdateIntermission();
        CHECK(gStartNewGame && preparedMaps == 1);
        CHECK(settings.rotationIndex == 0 && gGameOptions.nLevel == 0);
        CHECK(!pendingAdvance && pendingLimit == NetServerLimit::NotReached);
        nowMilliseconds = 50000;
        netServerUpdateIntermission();
        CHECK(preparedMaps == 1 && settings.rotationIndex == 0);
    }

    // An explicit administrator restart cancels the pending limit transition.
    reset(); settings.scoreLimit = 1; gPlayer[0].fragCount = 1;
    netServerCheckLimits(); CHECK(intermissionActive);
    netServerRestartLevel();
    CHECK(gStartNewGame && pendingLimit == NetServerLimit::NotReached);
    nowMilliseconds = 15000;
    netServerUpdateIntermission(); CHECK(preparedMaps == 1);

    // Console map/changelevel and disconnection use the network lifecycle reset,
    // bypassing AdvanceMap/RestartLevel. Their old deferred limit must not stop
    // the next match from recognizing a newly reached limit.
    reset(); settings.scoreLimit = 1; gPlayer[0].fragCount = 1;
    netServerCheckLimits(); CHECK(intermissionActive && intermissions == 1);
    netServerCancelIntermission();
    CHECK(pendingLimit == NetServerLimit::NotReached);
    intermissionActive = false; // The network lifecycle also clears its presentation state.
    gPlayer[0].fragCount = 0;
    nowMilliseconds = 15000;
    netServerUpdateIntermission(); CHECK(preparedMaps == 0 && !gStartNewGame);
    netServerCheckLimits(); CHECK(!intermissionActive);
    gPlayer[0].fragCount = 1;
    netServerCheckLimits(); CHECK(intermissionActive && intermissions == 2);
    nowMilliseconds = 29999;
    netServerUpdateIntermission(); CHECK(preparedMaps == 0 && !gStartNewGame);
    nowMilliseconds = 30000;
    netServerUpdateIntermission(); CHECK(preparedMaps == 1 && gStartNewGame);
}

void coopRoutes()
{
    for (int exitType : {kLevelExitNormal, kLevelExitSecret}) {
        reset(); settings.gameType = kGameTypeCoop; settings.episode = 2;
        gEpisodeInfo[1].nLevels = 3;
        gEpisodeInfo[1].levelsInfo[0].EndingA = 1;
        gEpisodeInfo[1].levelsInfo[0].EndingB = 2;
        CHECK(netServerHandleLevelExit(exitType));
        CHECK(pendingAdvance && nextEpisode == 1);
        CHECK(nextLevel == (exitType == kLevelExitNormal ? 1 : 2));
        CHECK(preserveInventory);
        CHECK((gGameOptions.uGameFlags & kGameFlagContinuing) != 0);
        CHECK(queuedOutros == 0); // Moving within an episode has no episode outro.
    }
    reset(); settings.gameType = kGameTypeCoop; settings.episode = 2;
    gEpisodeInfo[1].nLevels = 3;
    gEpisodeInfo[1].levelsInfo[0].EndingA = -1;
    CHECK(netServerHandleLevelExit(kLevelExitNormal));
    CHECK(nextEpisode == 1 && nextLevel == 0); // Episode loops when complete.
    CHECK(!preserveInventory);
    CHECK(queuedOutros == 1 && outroEpisode == 1 && outroLevel == 0);
    CHECK(netServerHandleLevelExit(kLevelExitNormal));
    CHECK(queuedOutros == 1); // Repeated exits cannot queue the same outro twice.
    reset(); settings.gameType = kGameTypeCoop; settings.timeLimitMinutes = 1;
    gEpisodeInfo[1].nLevels = 3;
    gEpisodeInfo[1].levelsInfo[0].EndingA = 1;
    gLevelTime = 1800;
    netServerCheckLimits();
    CHECK(intermissionActive && !pendingAdvance && !gStartNewGame);
    nowMilliseconds = 15000;
    netServerUpdateIntermission();
    CHECK(gStartNewGame && nextLevel == 0 && !preserveInventory); // Single-map timer restarts.
    CHECK(queuedOutros == 0);
    reset(); settings.gameType = kGameTypeCoop; settings.timeLimitMinutes = 1; settings.episode = 2;
    gLevelTime = 1800;
    netServerCheckLimits();
    CHECK(intermissionActive && !pendingAdvance && !gStartNewGame);
    nowMilliseconds = 15000;
    netServerUpdateIntermission();
    CHECK(gStartNewGame && nextLevel == 1 && preserveInventory); // Episode timer advances.
    CHECK(queuedOutros == 0);
    reset(); settings.gameType = kGameTypeCoop; settings.episode = 2;
    gGameOptions.nLevel = 2;
    gEpisodeInfo[1].levelsInfo[2].EndingA = -1;
    CHECK(netServerHandleLevelExit(kLevelExitNormal));
    CHECK(queuedOutros == 1 && outroEpisode == 1 && outroLevel == 2);
    CHECK(nextLevel == 0 && !preserveInventory);
    reset(); settings.gameType = kGameTypeCoop; settings.episode = 2;
    rotation = {"E2M1", "E2M2"};
    gEpisodeInfo[1].levelsInfo[0].EndingA = -1;
    CHECK(netServerHandleLevelExit(kLevelExitNormal));
    CHECK(queuedOutros == 0); // A rotation does not complete the selected episode.
    reset(); gDedicated = false; gGameOptions.nGameType = kGameTypeCoop;
    CHECK(!netServerHandleLevelExit(kLevelExitNormal) && !pendingAdvance);
    reset(); isServer = false;
    CHECK(netServerHandleLevelExit(kLevelExitNormal) && !pendingAdvance);
}

void competitiveExits()
{
    for (bool dedicated : {false, true})
        for (int gameType : {kGameTypeBloodBath, kGameTypeTeams})
            for (int exitType : {kLevelExitNormal, kLevelExitSecret})
            {
                reset();
                gDedicated = dedicated;
                settings.gameType = gGameOptions.nGameType = gameType;
                gEpisodeInfo[1].nLevels = 3;
                gEpisodeInfo[1].levelsInfo[0].EndingA = 1;
                gEpisodeInfo[1].levelsInfo[0].EndingB = 2;

                CHECK(!netServerAllowsLevelExit());
                CHECK(netServerHandleLevelExit(exitType));
                CHECK(!pendingAdvance && !(gGameOptions.uGameFlags & kGameFlagContinuing));

                if (dedicated) netServerParseOption("exitlevel", nullptr);
                else netServerSetListenExitLevel(true);
                CHECK(netServerAllowsLevelExit());
                CHECK(netServerHandleLevelExit(exitType));
                CHECK(pendingAdvance && !preserveInventory);
                netServerAdvanceMap();
                CHECK(gGameOptions.nEpisode == 1);
                CHECK(gGameOptions.nLevel == (exitType == kLevelExitNormal ? 1 : 2));
                CHECK(preparedMaps == 1 && queuedOutros == 0);
                CHECK(!(gGameOptions.uGameFlags & kGameFlagContinuing));
            }

    // A configured rotation takes precedence over a stock map's destination.
    reset();
    netServerParseOption("exitlevel", nullptr);
    rotation = {"E2M1", "E2M2"};
    settings.rotationCount = rotation.size();
    MapEntry rotationTarget = {1, 1, {}};
    std::strcpy(rotationTarget.metadata.Filename, "E2M2");
    initialMaps.push_back(rotationTarget);
    gEpisodeInfo[1].nLevels = 3;
    gEpisodeInfo[1].levelsInfo[0].EndingB = 2;
    CHECK(netServerHandleLevelExit(kLevelExitSecret));
    netServerAdvanceMap();
    CHECK(settings.rotationIndex == 1 && gGameOptions.nLevel == 1);

    // A listen host reuses its standalone map registration when restarting it.
    reset(); gDedicated = false; gGameOptions.nGameType = kGameTypeBloodBath;
    netServerSetListenExitLevel(true);
    std::strcpy(gGameOptions.szUserMap, "CUSTOM.MAP");
    CHECK(netServerHandleLevelExit(kLevelExitNormal));
    netServerAdvanceMap();
    CHECK(preparedMaps == 1 && !gPacketStartGame.userMap);
    CHECK(std::string(gGameOptions.szUserMap) == "CUSTOM.MAP");

    // A connected client cannot start an exit, even with a local preference.
    reset(); gDedicated = isServer = false;
    netServerSetListenExitLevel(true);
    CHECK(!netServerAllowsLevelExit());
    CHECK(netServerHandleLevelExit(kLevelExitNormal) && !pendingAdvance);
    isLive = false;
    CHECK(netServerAllowsLevelExit());
    CHECK(!netServerHandleLevelExit(kLevelExitNormal) && !pendingAdvance);

    reset(); gDedicated = false;
    netServerParseOption("exitlevel", nullptr);
    bool rejected = false;
    try { netServerValidateOptions(kGameTypeBloodBath, false); }
    catch (const std::runtime_error&) { rejected = true; }
    CHECK(rejected);
}

void mapVotePolicy()
{
    std::string error, target;
    size_t index = 77;
    reset();
    CHECK(settings.mapVoteEnabled);
    CHECK(netServerVoteMaps().empty());
    CHECK(!netServerResolveVote(NetServerVoteAction::Map, "E1M2", index, error));
    CHECK(error.find("rotation") != std::string::npos && index == 77);
    rotation = {"E1M1", "E1M2.MAP", "maps/custom.map"};
    settings.rotationCount = rotation.size();
    CHECK(netServerVoteMaps() == rotation);
    const GAMEOPTIONS original = gGameOptions;
    for (const auto& name : {"E1M2", "e1m2", "E1M2.MAP", "e1m2.map"}) {
        CHECK(netServerResolveVote(NetServerVoteAction::Map, name, index, error));
        CHECK(index == 1 && error.empty());
        CHECK(std::memcmp(&gGameOptions, &original, sizeof(original)) == 0);
    }
    CHECK(netServerResolveVote(NetServerVoteAction::Map, "MAPS\\CUSTOM.MAP", index, error) && index == 2);
    for (const auto& name : {"E1M3", "E1M", "../E1M2", "E1M2.MAP extra", ""}) {
        index = 77;
        CHECK(!netServerResolveVote(NetServerVoteAction::Map, name, index, error));
        CHECK(index == 77 && !error.empty());
    }
    CHECK(netServerResolveVote(NetServerVoteAction::Restart, "", index, error));
    CHECK(!netServerResolveVote(NetServerVoteAction::Next, "", index, error));
    settings.gameType = kGameTypeTeams;
    CHECK(netServerResolveVote(NetServerVoteAction::Map, "E1M1", index, error) && index == 0);
    CHECK(netServerVoteMaps() == rotation);
    settings.mapVoteEnabled = false;
    CHECK(netServerVoteMaps().empty());
    CHECK(!netServerResolveVote(NetServerVoteAction::Map, "E1M1", index, error));
    CHECK(error.find("disabled") != std::string::npos);

    for (int guard = 0; guard < 8; ++guard) {
        reset(); rotation = {"E1M1"};
        if (guard == 0) isServer = false;
        if (guard == 1) gGameStarted = false;
        if (guard == 2) gStartNewGame = true;
        if (guard == 3) pendingAdvance = true;
        if (guard == 4) gGameOptions.uGameFlags = kGameFlagContinuing;
        if (guard == 5) ready2send = 0;
        if (guard == 6) cinematicActive = true;
        if (guard == 7) intermissionActive = true;
        CHECK(!netServerResolveVote(NetServerVoteAction::Map, "E1M1", index, error));
        CHECK(!error.empty());
    }

    reset(); settings.gameType = kGameTypeCoop; settings.episode = 2;
    gEpisodeInfo[1].nLevels = 3;
    gEpisodeInfo[1].levelsInfo[0].EndingA = 1;
    gEpisodeInfo[1].levelsInfo[0].EndingB = 2;
    std::strcpy(gEpisodeInfo[1].levelsInfo[0].Filename, "E2M1");
    std::strcpy(gEpisodeInfo[1].levelsInfo[1].Filename, "E2M2");
    std::strcpy(gEpisodeInfo[1].levelsInfo[2].Filename, "E2M3");
    std::strcpy(gGameOptions.zLevelName, "E2M1");
    CHECK(netServerVoteMaps().empty());
    CHECK(!netServerResolveVote(NetServerVoteAction::Map, "E2M2", index, error));
    CHECK(netServerResolveVote(NetServerVoteAction::Restart, "", index, error));
    CHECK(netServerResolveVote(NetServerVoteAction::Next, "", index, error));
    cinematicActive = true;
    CHECK(!netServerResolveVote(NetServerVoteAction::Restart, "", index, error));
    CHECK(!netServerResolveVote(NetServerVoteAction::Next, "", index, error));
    CHECK(error.find("in progress") != std::string::npos);
    cinematicActive = false;
    CHECK(nextVoteMap(target, error) && target == "E2M2");
    VoteNextLevel next;
    CHECK(nextVoteEpisode(next, error) && next.episode == 1 && next.level == 1 && next.preserveInventory);
    CHECK(!netServerResolveVote(NetServerVoteAction::Restart, "E2M1", index, error));
    CHECK(!netServerResolveVote(NetServerVoteAction::Next, "E2M2", index, error));
    gEpisodeInfo[1].levelsInfo[0].EndingA = -1;
    CHECK(nextVoteMap(target, error) && target == "E2M1");
    CHECK(nextVoteEpisode(next, error) && next.episode == 1 && next.level == 0 && !next.preserveInventory);
    rotation = {"E1M1", "E1M2"}; settings.rotationIndex = 1;
    CHECK(nextVoteMap(target, error) && target == "E1M1");
    rotation.clear();
    std::strcpy(gGameOptions.szUserMap, "custom.map");
    CHECK(netServerResolveVote(NetServerVoteAction::Restart, "", index, error));
    CHECK(!netServerResolveVote(NetServerVoteAction::Next, "", index, error));
    gGameOptions.szUserMap[0] = 0;

    // Listen servers use their actual game mode, never stale dedicated rules.
    gDedicated = false; gGameOptions.nGameType = kGameTypeCoop;
    settings.gameType = kGameTypeBloodBath;
    CHECK(netServerResolveVote(NetServerVoteAction::Restart, "", index, error));
    CHECK(netServerResolveVote(NetServerVoteAction::Next, "", index, error));
    CHECK(nextVoteMap(target, error) && target == "E2M1");
    rotation = {"E1M1"}; settings.gameType = kGameTypeCoop;
    gGameOptions.nGameType = kGameTypeBloodBath;
    CHECK(netServerVoteMaps().empty());
    CHECK(!netServerResolveVote(NetServerVoteAction::Map, "E1M1", index, error));
    CHECK(netServerResolveVote(NetServerVoteAction::Restart, "", index, error));
}

void listenCustomRestart()
{
    reset();
    gDedicated = false;
    gGameOptions.nGameType = kGameTypeCoop;
    gGameOptions.nEpisode = 0;
    gGameOptions.nLevel = 9;
    // GUI hosting reaches this path with an already registered map slot and
    // szUserMap populated by netBroadcastNewGame, unlike CLI -map startup.
    std::strcpy(gGameOptions.szUserMap, "custom.map");
    std::strcpy(gGameOptions.zLevelName, "custom");
    gPacketStartGame = {};
    preparedMaps = 0;
    const GAMEOPTIONS original = gGameOptions;
    std::string error;
    CHECK(netServerApplyVote(NetServerVoteAction::Restart, 0, error));
    CHECK(error.empty() && readMapName == "custom.map" && preparedMaps == 1);
    CHECK(gStartNewGame && gPacketStartGame.userMap == 0);
    CHECK(gPacketStartGame.episodeId == 0 && gPacketStartGame.levelId == 9);
    CHECK(std::memcmp(&original, &gGameOptions, sizeof(original)) == 0);
    CHECK(queuedOutros == 0);
}

void restartVotePolicy()
{
    std::string error;
    size_t index = 77;
    for (bool dedicated : {false, true})
        for (int mode : {-1, int(kGameTypeSinglePlayer), int(kGameTypeTeams) + 1})
        {
            reset(); gDedicated = dedicated;
            settings.gameType = dedicated ? mode : kGameTypeCoop;
            gGameOptions.nGameType = mode;
            CHECK(!netServerResolveVote(NetServerVoteAction::Restart, "", index, error));
            CHECK(error.find("game mode") != std::string::npos && index == 77);
            CHECK(!netServerApplyVote(NetServerVoteAction::Restart, 0, error));
            CHECK(shuffles == 0 && preparedMaps == 0 && !gStartNewGame && readMapName.empty());
        }
    for (int guard = 0; guard < 10; ++guard)
    {
        reset();
        if (guard == 0) isServer = false;
        if (guard == 1) gGameStarted = false;
        if (guard == 2) gStartNewGame = true;
        if (guard == 3) pendingAdvance = true;
        if (guard == 4) gGameOptions.uGameFlags = kGameFlagContinuing;
        if (guard == 5) gGameOptions.uGameFlags = kGameFlagEnding;
        if (guard == 6) ready2send = false;
        if (guard == 7) cinematicActive = true;
        if (guard == 8) intermissionActive = true;
        if (guard == 9) settings.mapVoteEnabled = false;
        CHECK(!netServerResolveVote(NetServerVoteAction::Restart, "", index, error));
        CHECK(!netServerApplyVote(NetServerVoteAction::Restart, 0, error));
        CHECK(!error.empty() && index == 77);
        CHECK(shuffles == 0 && preparedMaps == 0 && readMapName.empty());
    }

    for (bool dedicated : {false, true})
        for (int mode : {kGameTypeCoop, kGameTypeBloodBath, kGameTypeTeams})
            for (bool hasRotation : {false, true})
                for (bool custom : {false, true})
                {
                    reset(); gDedicated = dedicated;
                    // Listen hosts must use their actual game mode, regardless
                    // of any retained dedicated-server settings.
                    settings.gameType = dedicated ? mode : kGameTypeSinglePlayer;
                    gGameOptions.nGameType = mode;
                    settings.maxPlayers = 7; settings.timeLimitMinutes = 11;
                    settings.scoreLimit = 37; settings.autoAim = 0;
                    settings.weaponSettings = 2; settings.friendlyFire = true;
                    settings.coopLives = 8; settings.loseKeys = false;
                    settings.episode = mode == kGameTypeCoop ? 2 : 0;
                    settings.mapList = hasRotation ? "rotation.txt" : "";
                    if (hasRotation)
                    {
                        rotation = {"E2M1", "E2M2", "E2M3"};
                        settings.rotationIndex = 1; settings.rotationCount = 3;
                    }
                    gGameOptions.nEpisode = 1; gGameOptions.nLevel = 1;
                    gGameOptions.nDifficulty = 3;
                    std::strcpy(gGameOptions.zLevelName, custom ? "custom" : "E2M2");
                    if (custom) std::strcpy(gGameOptions.szUserMap, "custom.map");
                    gGameOptions.uGameFlags = kGameFlagPlayIntro | kGameFlagPlayOutro;
                    GAMEOPTIONS expected = gGameOptions;
                    CHECK(!netServerResolveVote(NetServerVoteAction::Restart, "E2M3", index, error));
                    CHECK(error.find("map name") != std::string::npos);
                    CHECK(netServerResolveVote(NetServerVoteAction::Restart, "", index, error));
                    CHECK(error.empty() && index == 0);

                    mapReadable = false;
                    CHECK(!netServerApplyVote(NetServerVoteAction::Restart, index, error));
                    CHECK(error.find(custom ? "custom.map" : "E2M2") != std::string::npos);
                    CHECK(shuffles == 0 && preparedMaps == 0 && !gStartNewGame);
                    CHECK(std::memcmp(&gGameOptions, &expected, sizeof(expected)) == 0);
                    CHECK(settings.rotationIndex == (hasRotation ? 1u : 0u));

                    mapReadable = true;
                    CHECK(netServerApplyVote(NetServerVoteAction::Restart, index, error));
                    CHECK(error.empty() && preparedMaps == 1 && gStartNewGame);
                    CHECK(shuffles == 0 && !pendingAdvance && queuedOutros == 0 && !intermissionActive);
                    CHECK(readMapName == (custom ? "custom.map" : "E2M2"));
                    expected.uGameFlags &= ~kGameFlagPlayOutro;
                    CHECK(std::memcmp(&gGameOptions, &expected, sizeof(expected)) == 0);
                    CHECK(gPacketStartGame.episodeId == 1 && gPacketStartGame.levelId == 1);
                    CHECK(gPacketStartGame.userMap == (dedicated && custom));
                    CHECK(settings.rotationIndex == (hasRotation ? 1u : 0u));
                    CHECK(settings.rotationCount == (hasRotation ? 3u : 0u));
                    CHECK(settings.mapList == (hasRotation ? "rotation.txt" : ""));
                    CHECK(settings.gameType == (dedicated ? mode : kGameTypeSinglePlayer));
                    CHECK(settings.maxPlayers == 7 && settings.timeLimitMinutes == 11 && settings.scoreLimit == 37);
                    CHECK(settings.autoAim == 0 && settings.weaponSettings == 2 && settings.friendlyFire);
                    CHECK(settings.coopLives == 8 && !settings.loseKeys);
                    CHECK(settings.episode == (mode == kGameTypeCoop ? 2 : 0));
                }
}

void teamShufflePolicy()
{
    std::string error;
    size_t index = 77;
    for (int mode : {kGameTypeSinglePlayer, kGameTypeCoop, kGameTypeBloodBath})
    {
        reset(); settings.gameType = mode;
        CHECK(!netServerResolveVote(NetServerVoteAction::Shuffle, "", index, error));
        CHECK(error.find("team games") != std::string::npos && index == 77);
        CHECK(!netServerApplyVote(NetServerVoteAction::Shuffle, 0, error));
        CHECK(shuffles == 0 && preparedMaps == 0 && !gStartNewGame);
    }
    for (int guard = 0; guard < 12; ++guard)
    {
        reset(); settings.gameType = kGameTypeTeams;
        if (guard == 0) isServer = false;
        if (guard == 1) gGameStarted = false;
        if (guard == 2) gStartNewGame = true;
        if (guard == 3) pendingAdvance = true;
        if (guard == 4) gGameOptions.uGameFlags = kGameFlagContinuing;
        if (guard == 5) gGameOptions.uGameFlags = kGameFlagEnding;
        if (guard == 6) ready2send = false;
        if (guard == 7) cinematicActive = true;
        if (guard == 8) intermissionActive = true;
        if (guard == 9) settings.mapVoteEnabled = false;
        if (guard == 10) shufflePlayers = 0;
        if (guard == 11) shufflePlayers = 1;
        CHECK(!netServerResolveVote(NetServerVoteAction::Shuffle, "", index, error));
        CHECK(!netServerApplyVote(NetServerVoteAction::Shuffle, 0, error));
        CHECK(!error.empty() && index == 77);
        CHECK(shuffles == 0 && preparedMaps == 0 && readMapName.empty());
    }

    reset(); settings.gameType = kGameTypeTeams;
    CHECK(!netServerResolveVote(NetServerVoteAction::Shuffle, "E1M1", index, error));
    CHECK(error.find("map name") != std::string::npos);
    CHECK(netServerResolveVote(NetServerVoteAction::Shuffle, "", index, error));
    CHECK(error.empty() && index == 0 && shuffles == 0);
    shufflePlayers = 1; // A voter disconnected before voting completed.
    CHECK(!netServerApplyVote(NetServerVoteAction::Shuffle, index, error));
    CHECK(error.find("two players") != std::string::npos);
    CHECK(shuffles == 0 && preparedMaps == 0 && !gStartNewGame);

    reset(); settings.gameType = kGameTypeTeams;
    std::strcpy(gGameOptions.zLevelName, "E2M1");
    mapReadable = false;
    CHECK(netServerResolveVote(NetServerVoteAction::Shuffle, "", index, error));
    CHECK(!netServerApplyVote(NetServerVoteAction::Shuffle, index, error));
    CHECK(error.find("E2M1") != std::string::npos && error.find("missing") != std::string::npos);
    CHECK(shuffles == 0 && preparedMaps == 0 && !gStartNewGame);
    mapReadable = true; shuffleSucceeds = false;
    CHECK(!netServerApplyVote(NetServerVoteAction::Shuffle, index, error));
    CHECK(!error.empty() && shuffles == 0 && preparedMaps == 0 && !gStartNewGame);

    // Both hosting modes support a fresh shuffle of their current stock/custom
    // map, with or without a rotation. Rotations and locked settings never move.
    for (bool dedicated : {false, true})
        for (bool hasRotation : {false, true})
            for (bool custom : {false, true})
            {
                reset();
                gDedicated = dedicated;
                settings.gameType = dedicated ? kGameTypeTeams : kGameTypeCoop;
                gGameOptions.nGameType = kGameTypeTeams;
                settings.maxPlayers = 6; settings.timeLimitMinutes = 17;
                settings.scoreLimit = 23; settings.autoAim = 0;
                settings.weaponSettings = 2; settings.friendlyFire = true;
                settings.holsterWeapon = settings.chaseView = true;
                settings.mapList = hasRotation ? "rotation.txt" : "";
                if (hasRotation)
                {
                    rotation = {"E2M1", "E2M2", "E2M3"};
                    settings.rotationIndex = 1; settings.rotationCount = 3;
                }
                gGameOptions.nEpisode = 1; gGameOptions.nLevel = 1;
                gGameOptions.nDifficulty = 4;
                std::strcpy(gGameOptions.zLevelName, custom ? "custom" : "E2M2");
                if (custom) std::strcpy(gGameOptions.szUserMap, "custom.map");
                gGameOptions.uGameFlags = kGameFlagPlayIntro | kGameFlagPlayOutro;
                GAMEOPTIONS expected = gGameOptions;
                expected.uGameFlags &= ~kGameFlagPlayOutro;
                CHECK(netServerResolveVote(NetServerVoteAction::Shuffle, "", index, error));
                CHECK(netServerApplyVote(NetServerVoteAction::Shuffle, index, error));
                CHECK(error.empty() && shuffles == 1 && preparedMaps == 1 && gStartNewGame);
                CHECK(readMapName == (custom ? "custom.map" : "E2M2"));
                CHECK(std::memcmp(&gGameOptions, &expected, sizeof(expected)) == 0);
                CHECK(!pendingAdvance && queuedOutros == 0 && !intermissionActive);
                CHECK(gPacketStartGame.episodeId == 1 && gPacketStartGame.levelId == 1);
                CHECK(gPacketStartGame.userMap == (dedicated && custom));
                CHECK(settings.rotationIndex == (hasRotation ? 1u : 0u));
                CHECK(settings.rotationCount == (hasRotation ? 3u : 0u));
                CHECK(settings.mapList == (hasRotation ? "rotation.txt" : ""));
                CHECK(settings.gameType == (dedicated ? kGameTypeTeams : kGameTypeCoop));
                CHECK(settings.maxPlayers == 6 && settings.timeLimitMinutes == 17 && settings.scoreLimit == 23);
                CHECK(settings.autoAim == 0 && settings.weaponSettings == 2 && settings.friendlyFire);
                CHECK(settings.holsterWeapon && settings.chaseView);
            }

    reset(); gDedicated = false;
    settings.gameType = kGameTypeTeams; gGameOptions.nGameType = kGameTypeBloodBath;
    CHECK(!netServerResolveVote(NetServerVoteAction::Shuffle, "", index, error));
    CHECK(error.find("team games") != std::string::npos); // Listen mode wins over stale dedicated settings.
}

void listenCoopNextCinematic()
{
    for (bool finalLevel : {false, true})
    {
        reset();
        gDedicated = false;
        gGameOptions.nGameType = kGameTypeCoop;
        gGameOptions.nLevel = finalLevel ? 2 : 0;
        gEpisodeInfo[1].nLevels = 3;
        gEpisodeInfo[1].levelsInfo[0].EndingA = 1;
        gEpisodeInfo[1].levelsInfo[2].EndingA = -1;
        std::strcpy(gEpisodeInfo[1].levelsInfo[0].Filename, "E2M1");
        std::strcpy(gEpisodeInfo[1].levelsInfo[1].Filename, "E2M2");
        std::strcpy(gEpisodeInfo[1].levelsInfo[2].Filename, "E2M3");
        std::string error;
        CHECK(netServerApplyVote(NetServerVoteAction::Next, 0, error));
        CHECK(error.empty() && gStartNewGame);
        CHECK(gGameOptions.nEpisode == 1 && gGameOptions.nLevel == (finalLevel ? 0 : 1));
        CHECK(queuedOutros == (finalLevel ? 1 : 0));
        if (finalLevel)
            CHECK(outroEpisode == 1 && outroLevel == 2); // Capture the outgoing map before selecting the next one.
        else
            CHECK((gGameOptions.uGameFlags & kGameFlagContinuing) != 0);
    }
}
}

int main()
{
    playerCapacityRules();
    autoAimRules();
    competitiveExits();
    pickupAndMonsterRules(); limitBoundaries(); authoritativeScores(); joiningPlayerScoreReset(); clockAndGuards(); intermissionRotation(); coopRoutes(); mapVotePolicy(); listenCustomRestart(); restartVotePolicy(); teamShufflePolicy(); listenCoopNextCinematic();
    std::printf("PASS: player capacity, dedicated rules, limits, timed intermissions, hot-join scores, map/shuffle vote policy, cinematic guards and level exits (%u assertions)\n", assertions);
}
