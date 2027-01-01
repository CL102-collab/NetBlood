// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "netspawn.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace rnet { namespace rules {
constexpr int UnsetAutoAim = -1;
constexpr int MaxSpawnProtection = 30;
constexpr int SpawnWeaponDefault = 0;
constexpr int SpawnWeaponRandom = 12;
constexpr int SpawnWeaponAll = 13;

struct HostSettings
{
    int mode = 0, friendlyFire = 0, fragLimit = 0, timeLimit = 0, difficulty = 2;
    int autoAim = 0;
    int weaponStay = 1, items = 0, monsters = -1, inventory = 0, keys = 0;
    int lifeLimit = 3;
    int instantHitscan = 0;
    int spawnProtection = 0;
    int exitLevel = 0;
    int telefrag = 1;
    int spawnArea = kNetSpawnRandom;
    int spawnWeapon = SpawnWeaponDefault;
};

void setHostSettings(const HostSettings& host);
void setInstantHitscan(bool enabled);
void setExitLevel(bool enabled);
bool instantHitscan();
void startup();
void shutdown();
void applySettings();
void mapChanging(bool restart);
void mapStart();
void playerJoined(int player);
void playerLeft(int player);
void tick();
int localAutoAim();
bool canSetLocalAutoAimPreference();
bool setLocalAutoAimPreference(int mode);
void sendLocalAutoAimPreference();
void draw();
void registerCommands();
bool parseArgument(int argc, const char* const* argv, int& index);
bool message(int player, uint8_t type, const uint8_t* data, size_t size);
// State body for a packet-demo bootstrap; does not send a network message.
std::vector<uint8_t> demoState();
bool coop();
bool teams();
bool frozen();
bool intermission();
unsigned remainingSeconds();
int matchSecondsRemaining(); // -1 when there is no active time limit.
int scoreLimit();
int lives(int player); // -1 means unlimited.
int32_t score(int player); // Server score; client scoreboards receive roster scores.
bool downed(int player);
bool spectating(int player);
unsigned giveUpProgress(int player); // percent
bool death(int player); // true: handled by the co-op life rules.
bool allowRespawn(int player);
void respawned(int player, bool afterDeath);
bool spawnProtected(int player);
bool damageAllowed(int victim, int attacker);
bool canTelefrag(int victim);
NetSpawnArea spawnArea();
bool spawnWeaponAvailable(int weapon);
bool canHolster();
bool canChase();
bool canExitLevel();
bool keepKeys();
bool respawnSprite(int spriteNum);
bool respawnMarker(int spriteNum);
void status();
void beginIntermission(bool restart = false);
void levelEnded(bool mapExit);
void nextMap();
void shuffleRotation();
const std::vector<std::string>& rotation();
bool validMap(const std::string& map, bool requireRotation = true);
void cutsceneBegin();
void cutsceneDone();
void cutsceneSkip(); // For everybody
bool cutsceneWaiting();
bool cinematicPlaying();
// Implemented beside the legacy cinematic code, called only from graphical clients.
void playCutscene();
} }
