// Authoritative-network presentation and local movement prediction.
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdint.h>
#include "build.h"
#include "controls.h"
#include "netcommandtime.h"

struct NetPredictionStats
{
    uint64_t commands = 0, replayedCommands = 0, reconciliations = 0;
    uint64_t historyOverflows = 0, discontinuities = 0;
    uint64_t predictedSounds = 0, suppressedSounds = 0;
    uint32_t pendingCommands = 0, acknowledgedCommand = 0;
    int32_t lastCorrection = 0, maxCorrection = 0;
};

// The transport calls Command only once for a new input sequence, never for a
// repeated UDP datagram. Snapshot hooks bracket a validated, complete install.
void netPredictReset();
void netPredictCommand(uint32_t sequence, GINPUT const &input);
void netPredictBeforeSnapshot();
void netPredictSnapshot(uint32_t acknowledgedCommand, uint32_t serverTick, bool discontinuity);
bool netPredictActive();
NetPredictionStats netPredictGetStats();
// The time used by the last rendered remote world, retained across subsequent
// snapshot installs until another frame is drawn.
NetLagCompensationTime netPredictViewTime();

// Rendering only: never leave interpolated geometry in authoritative arrays.
int netPredictLocalFraction();
void netPredictBeginRender(bool useLatestSnapshot = false);
void netPredictEndRender();
void netPredictInterpolateSprite(int spriteIndex, tspritetype *renderSprite);
struct NetPlayerView
{
    vec3_t position;
    int32_t spriteZ, weaponOffset;
    fix16_t angle, horizon, slopeHorizon;
    vec2_t bob, sway;
    int16_t sector;
};
bool netPredictPlayerView(int player, NetPlayerView &view);

// Weapon QAV callbacks submit visual launches while predicting a command.
// These sprites never enter the simulation's sprite or sector lists.
bool netPredictProjectileActive();
void netPredictSpawnProjectile(uspritetype const &appearance, vec3_t velocity, int sequenceId = -1);
unsigned netPredictProjectileSprites(tspritetype *output, unsigned capacity);

// Weapon presentation marks a sound before playing it. Authoritative sound
// events tagged with the generating command consume exactly one local match.
// Returns a cosmetic sound choice while tracking the full variant range.
// Call only for fresh feedback: replay must not emit or choose a new sound.
int netPredictLocalSound(int soundId, int variantCount = 1, int channel = -1);
// Fixed native sound IDs need no cosmetic RNG draw. Play first, then remember
// one echo only if the mixer accepted a voice on the local player's live step.
bool netPredictWeaponSoundActive(spritetype const *player);
void netPredictRememberSound(int soundId, int channel);
// Use inside WeaponPredictCommand for visual choices that must survive replay.
int netPredictCosmeticRandom(int upperExclusive);
bool netPredictSuppressSound(int spriteIndex, int soundId, uint32_t commandSequence, int channel = -1);
