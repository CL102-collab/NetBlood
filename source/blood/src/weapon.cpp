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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <deque>
#include "crc32.h"
#include "compat.h"
#include "build.h"
#include "mmulti.h"
#include "common_game.h"
#include "actor.h"
#include "blood.h"
#include "db.h"
#include "callback.h"
#include "config.h"
#include "eventq.h"
#include "fx.h"
#include "gameutil.h"
#include "globals.h"
#include "levels.h"
#include "loadsave.h"
#include "player.h"
#include "qav.h"
#include "resource.h"
#include "seq.h"
#include "sfx.h"
#include "sound.h"
#include "timer.h"
#include "trig.h"
#ifdef NOONE_EXTENSIONS
#include "nnexts.h"
#endif
#include "view.h"
#include "netlagcomp.h"
#include "netpredict.h"
#include "network.h"
#include "warp.h"

#define kQAVEndVanilla  125
#define kQAVCanDown2Fix 125 // custom qav for spray can unequip animation fix
#define kQAVEnd         126

#define kQAVCanDown2CRC 1233299925

void FirePitchfork(int, PLAYER *pPlayer);
void FireSpray(int, PLAYER *pPlayer);
void ThrowCan(int, PLAYER *pPlayer);
void DropCan(int, PLAYER *pPlayer);
void ExplodeCan(int, PLAYER *pPlayer);
void ThrowBundle(int, PLAYER *pPlayer);
void DropBundle(int, PLAYER *pPlayer);
void ExplodeBundle(int, PLAYER *pPlayer);
void ThrowProx(int, PLAYER *pPlayer);
void DropProx(int, PLAYER *pPlayer);
void ThrowRemote(int, PLAYER *pPlayer);
void DropRemote(int, PLAYER *pPlayer);
void FireRemote(int, PLAYER *pPlayer);
void FireShotgun(int nTrigger, PLAYER *pPlayer);
void EjectShell(int, PLAYER *pPlayer);
void FireTommy(int nTrigger, PLAYER *pPlayer);
void FireSpread(int nTrigger, PLAYER *pPlayer);
void AltFireSpread(int nTrigger, PLAYER *pPlayer);
void AltFireSpread2(int nTrigger, PLAYER *pPlayer);
void FireFlare(int nTrigger, PLAYER *pPlayer);
void AltFireFlare(int nTrigger, PLAYER *pPlayer);
void FireVoodoo(int nTrigger, PLAYER *pPlayer);
void AltFireVoodoo(int nTrigger, PLAYER *pPlayer);
void DropVoodoo(int nTrigger, PLAYER *pPlayer);
void FireTesla(int nTrigger, PLAYER *pPlayer);
void AltFireTesla(int nTrigger, PLAYER *pPlayer);
void FireNapalm(int nTrigger, PLAYER *pPlayer);
void FireNapalm2(int nTrigger, PLAYER *pPlayer);
void AltFireNapalm(int nTrigger, PLAYER *pPlayer);
void FireLifeLeech(int nTrigger, PLAYER *pPlayer);
void AltFireLifeLeech(int nTrigger, PLAYER *pPlayer);
void FireBeast(int nTrigger, PLAYER * pPlayer);

typedef void(*QAVTypeCast)(int, void *);

int nClientFirePitchfork = qavRegisterClient((QAVTypeCast)FirePitchfork);
int nClientFireSpray = qavRegisterClient((QAVTypeCast)FireSpray);
int nClientThrowCan = qavRegisterClient((QAVTypeCast)ThrowCan);
int nClientDropCan = qavRegisterClient((QAVTypeCast)DropCan);
int nClientExplodeCan = qavRegisterClient((QAVTypeCast)ExplodeCan);
int nClientThrowBundle = qavRegisterClient((QAVTypeCast)ThrowBundle);
int nClientDropBundle = qavRegisterClient((QAVTypeCast)DropBundle);
int nClientExplodeBundle = qavRegisterClient((QAVTypeCast)ExplodeBundle);
int nClientThrowProx = qavRegisterClient((QAVTypeCast)ThrowProx);
int nClientDropProx = qavRegisterClient((QAVTypeCast)DropProx);
int nClientThrowRemote = qavRegisterClient((QAVTypeCast)ThrowRemote);
int nClientDropRemote = qavRegisterClient((QAVTypeCast)DropRemote);
int nClientFireRemote = qavRegisterClient((QAVTypeCast)FireRemote);
int nClientFireShotgun = qavRegisterClient((QAVTypeCast)FireShotgun);
int nClientEjectShell = qavRegisterClient((QAVTypeCast)EjectShell);
int nClientFireTommy = qavRegisterClient((QAVTypeCast)FireTommy);
int nClientAltFireSpread2 = qavRegisterClient((QAVTypeCast)AltFireSpread2);
int nClientFireSpread = qavRegisterClient((QAVTypeCast)FireSpread);
int nClientAltFireSpread = qavRegisterClient((QAVTypeCast)AltFireSpread);
int nClientFireFlare = qavRegisterClient((QAVTypeCast)FireFlare);
int nClientAltFireFlare = qavRegisterClient((QAVTypeCast)AltFireFlare);
int nClientFireVoodoo = qavRegisterClient((QAVTypeCast)FireVoodoo);
int nClientAltFireVoodoo = qavRegisterClient((QAVTypeCast)AltFireVoodoo);
int nClientFireTesla = qavRegisterClient((QAVTypeCast)FireTesla);
int nClientAltFireTesla = qavRegisterClient((QAVTypeCast)AltFireTesla);
int nClientFireNapalm = qavRegisterClient((QAVTypeCast)FireNapalm);
int nClientFireNapalm2 = qavRegisterClient((QAVTypeCast)FireNapalm2);
int nClientFireLifeLeech = qavRegisterClient((QAVTypeCast)FireLifeLeech);
int nClientFireBeast = qavRegisterClient((QAVTypeCast)FireBeast);
int nClientAltFireLifeLeech = qavRegisterClient((QAVTypeCast)AltFireLifeLeech);
int nClientDropVoodoo = qavRegisterClient((QAVTypeCast)DropVoodoo);
int nClientAltFireNapalm = qavRegisterClient((QAVTypeCast)AltFireNapalm);

QAV *weaponQAV[kQAVEnd];

void QAV::PlaySound(int nSound)
{
    sndStartSample(nSound, -1, -1, 0);
}

void QAV::PlaySound3D(spritetype *pSprite, int nSound, int a3, int a4)
{
    sfxPlay3DSound(pSprite, nSound, a3, a4);
}

char checkLitSprayOrTNT(PLAYER *pPlayer)
{
    switch (pPlayer->curWeapon)
    {
    case kWeaponSprayCan:
        switch (pPlayer->weaponState)
        {
        case 5:
        case 6:
            return 1;
        case 7:
            if (VanillaMode())
                return 0;
            return 1;
        }
        break;
    case kWeaponTNT:
        switch (pPlayer->weaponState)
        {
        case 4:
        case 5:
        case 6:
            return 1;
        }
        break;
    }
    return 0;
}

char BannedUnderwater(int nWeapon)
{
    return nWeapon == kWeaponSprayCan || nWeapon == kWeaponTNT;
}

char CheckWeaponAmmo(PLAYER *pPlayer, int nWeapon, int nAmmo, int minAmmo)
{
    if (gInfiniteAmmo)
        return 1;
    if (nAmmo == -1)
        return 1;
    if (nWeapon == kWeaponRemoteTNT && pPlayer->weaponAmmo == 11 && pPlayer->weaponState == 11)
        return 1;
    if (nWeapon == kWeaponLifeLeech && pPlayer->pXSprite->health > 0)
        return 1;
    return pPlayer->ammoCount[nAmmo] >= minAmmo;
}

char CheckAmmo(PLAYER *pPlayer, int nAmmo, int minAmmo)
{
    if (gInfiniteAmmo)
        return 1;
    if (nAmmo == -1)
        return 1;
    if (pPlayer->curWeapon == kWeaponRemoteTNT && pPlayer->weaponAmmo == 11 && pPlayer->weaponState == 11)
        return 1;
    if (pPlayer->curWeapon == kWeaponLifeLeech && pPlayer->pXSprite->health >= (minAmmo<<4))
        return 1;
    return pPlayer->ammoCount[nAmmo] >= minAmmo;
}

char checkAmmo2(PLAYER *pPlayer, int ammotype, int amount)
{
    if (gInfiniteAmmo)
        return 1;
    if (ammotype == -1)
        return 1;
    return pPlayer->ammoCount[ammotype] >= amount;
}

void SpawnBulletEject(PLAYER *pPlayer, int a2, int a3)
{
    POSTURE *pPosture = &pPlayer->pPosture[pPlayer->lifeMode][pPlayer->posture];
    pPlayer->zView = pPlayer->pSprite->z-pPosture->eyeAboveZ;
    int dz = pPlayer->zWeapon-(pPlayer->zWeapon-pPlayer->zView)/2;
    fxSpawnEjectingBrass(pPlayer->pSprite, dz, a2, a3);
}

void SpawnShellEject(PLAYER *pPlayer, int a2, int a3)
{
    POSTURE *pPosture = &pPlayer->pPosture[pPlayer->lifeMode][pPlayer->posture];
    pPlayer->zView = pPlayer->pSprite->z-pPosture->eyeAboveZ;
    int t = pPlayer->zWeapon - pPlayer->zView;
    int dz = pPlayer->zWeapon-t+(t>>2);
    fxSpawnEjectingShell(pPlayer->pSprite, dz, a2, a3);
}

void WeaponInit(void)
{
    DICTNODE *hRes;
    char bFixCanDown2 = 0;
    for (int i = 0; i < kQAVEndVanilla; i++)
    {
        hRes = gSysRes.Lookup(i, "QAV");
        if (!hRes)
            ThrowError("Could not load QAV %d\n", i);
        weaponQAV[i] = (QAV*)gSysRes.Lock(hRes);
        weaponQAV[i]->nSprite = -1;
        if (i == 11)
            bFixCanDown2 = Bcrc32((void *)weaponQAV[i], hRes->size, 0) == kQAVCanDown2CRC;
    }
    hRes = gSysRes.Lookup("NEWCANDOWN2", "QAV");
    if (hRes && bFixCanDown2)
    {
        weaponQAV[kQAVCanDown2Fix] = (QAV*)gSysRes.Lock(hRes);
        weaponQAV[kQAVCanDown2Fix]->nSprite = -1;
    }
    else
        weaponQAV[kQAVCanDown2Fix] = NULL;
}

void WeaponPrecache(void)
{
    for (int i = 0; i < kQAVEnd; i++)
    {
        if (weaponQAV[i])
            weaponQAV[i]->Precache();
    }
}

void UpdateAimVector(PLAYER *player, uspritetype const *shooter = nullptr);

namespace
{
struct WeaponSound { int id, channel; };
constexpr int kMaxShotgunBarrels = 4;

constexpr WeaponSound kTommyBlast{431, -1}, kFlareBlast{420, 2}, kNapalmBlast{480, 2};
constexpr WeaponSound kTeslaBlast{470, 1}, kTeslaChargedBlast{471, 1}, kTeslaAltBlast{471, 2};
constexpr WeaponSound kThrowSound{455, 1}, kLeechThrowSound{455, 2}, kLeechBlast{494, 2}, kVoodooAltSound{461, 2};

struct TeslaMissile
{
    int offset, type, ammo;
    WeaponSound sound;
    int visibility, flash;
};
constexpr TeslaMissile teslaMissiles[] = {
    {0, kMissileTeslaRegular, 1, kTeslaBlast, 20, 1},
    {-140, kMissileTeslaRegular, 1, kTeslaBlast, 30, 1},
    {140, kMissileTeslaRegular, 1, kTeslaBlast, 30, 1},
    {0, kMissileTeslaAlt, 35, kTeslaChargedBlast, 40, 1},
    {-140, kMissileTeslaAlt, 35, kTeslaChargedBlast, 50, 1},
    {140, kMissileTeslaAlt, 35, kTeslaChargedBlast, 50, 1},
};

constexpr int muzzleOffset(int trigger, int spacing) { return trigger == 2 ? -spacing : trigger == 3 ? spacing : 0; }
int throwSpeed(int power) { return mulscale16(power, 0x177777) + 0x66666; }

constexpr WeaponSound shotgunBlast(int barrels) { return {barrels == 1 ? 411 : 412, 2}; }

void playWeaponSound(PLAYER *player, WeaponSound sound)
{
    sfxPlay3DSound(player->pSprite, sound.id, sound.channel, 0);
}

void predictWeaponSound(PLAYER *player, WeaponSound sound, bool replay)
{
    if (!replay)
        sfxPlayPredictedWeaponSound(player->pSprite, sound.id, sound.channel);
}

// This is a presentation state, deliberately not a PLAYER copy. In particular,
// prediction never calls WeaponProcess, StartQAV, QAV::Play, or an attack
// callback: those can consume ammo, create actors, deal damage, and advance RNG.
struct PredictedWeapon
{
    int weapon = kWeaponNone, qav = -1, timer = 0, state = 0;
    int callback = -1, ammo = 0;
    int throwTicks = 0, throwPower = 0;
    bool loop = false, valid = false;
} predictedWeapon;

enum class WeaponSwitchPhase { Inactive, Lower, LowerWithLighter, Raise };

struct WeaponSwitchAnimation
{
    int qav;
    WeaponSwitchPhase phase;
};

struct WeaponSwitchView
{
    std::deque<WeaponSwitchAnimation> animations;
    double startedAt = 0, requestedAt = 0;
    uint32_t requestSequence = 0;
    int lastWeapon = kWeaponNone, lastQav = -1;
    int requestedWeapon = -1, requestedState = 0;
    int confirmedQav = -1;
    bool started = false;
} weaponSwitchView;

void predictWeaponSwitch(PLAYER const &player, GINPUT const &input, uint32_t sequence);

WeaponSwitchPhase weaponSwitchPhase(PLAYER const &player, int previousWeapon)
{
    if (player.weaponState == 2 &&
        ((player.curWeapon == kWeaponSprayCan && player.weaponQav == 11) ||
         (player.curWeapon == kWeaponNone && player.weaponQav == 17)))
        return WeaponSwitchPhase::LowerWithLighter;

    // WeaponLower leaves the old QAV active with no weapon equipped.
    if (player.curWeapon == kWeaponNone)
    {
        switch (player.weaponQav)
        {
        case 3: case 7: case 11: case 17: case 19: case 26: case 34: case 35:
        case 44: case 49: case 58: case 63: case 68: case 72: case 81: case 88:
        case 92: case 99: case 109: case 119: case 124: case kQAVCanDown2Fix:
            return WeaponSwitchPhase::Lower;
        }
    }
    // Some raise QAVs are reused by the equipped weapon, for example when rearming TNT.
    else if (player.curWeapon != previousWeapon)
    {
        switch (player.weaponQav)
        {
        case 0: case 4: case 8: case 16: case 18: case 25: case 31: case 32:
        case 41: case 45: case 50: case 59: case 64: case 69: case 74: case 82:
        case 89: case 93: case 100: case 111: case 120:
            return WeaponSwitchPhase::Raise;
        }
    }
    return WeaponSwitchPhase::Inactive;
}

void observeWeaponSwitch(PLAYER const *player, uint32_t acknowledged)
{
    auto &view = weaponSwitchView;
    if (!player || !player->pXSprite || player->pXSprite->health <= 0 || player->sceneQav >= 0 || netIsDemoPlayback())
    {
        view.animations.clear();
        view.started = false;
        view.lastWeapon = kWeaponNone;
        view.lastQav = -1;
        view.requestedWeapon = -1;
        view.confirmedQav = -1;
        return;
    }

    const int qav = player->weaponQav;
    const auto phase = weaponSwitchPhase(*player, view.lastWeapon);
    if (qav != view.confirmedQav) view.confirmedQav = -1;
    bool useSnapshotAnimation = view.requestedWeapon < 0;
    if (!useSnapshotAnimation && int32_t(acknowledged - view.requestSequence) >= 0)
    {
        if (player->curWeapon == view.requestedWeapon)
        {
            view.requestedWeapon = -1;
            // The server can confirm the same switch with a different QAV variant.
            if (phase != WeaponSwitchPhase::Inactive) view.confirmedQav = qav;
        }
        else if (!player->input.newWeapon && !player->nextWeapon && !player->input.keyFlags.nextWeapon &&
                 !player->input.keyFlags.prevWeapon && !player->input.keyFlags.lastWeapon &&
                 phase != WeaponSwitchPhase::Lower && phase != WeaponSwitchPhase::LowerWithLighter)
        {
            // The server consumed the request and kept or selected another weapon.
            view.requestedWeapon = -1;
            view.animations.clear();
            view.started = false;
            useSnapshotAnimation = true;
        }
    }
    if (useSnapshotAnimation && (qav != view.lastQav || player->curWeapon != view.lastWeapon) &&
        unsigned(qav) < kQAVEnd && weaponQAV[qav] && weaponQAV[qav]->at10 > 0)
    {
        if (phase != WeaponSwitchPhase::Inactive)
        {
            // Keep the current phase and the newest transitions if drawing falls behind.
            if (view.animations.size() == 4)
                view.animations.erase(view.animations.begin() + 1);
            view.animations.push_back({qav, phase});
        }
    }
    view.lastWeapon = player->curWeapon;
    view.lastQav = qav;
}

void drawWeaponSwitchFrame(int &qav, int &ticks, int &subtick)
{
    auto &view = weaponSwitchView;
    if (view.animations.empty()) return;

    // Snapshot reconciliation can replay more ticks than the entire QAV lasts.
    // Start each transition on its first draw and use local time thereafter.
    const double now = timerGetFractionalTicks();
    if (view.requestedWeapon >= 0 && now - view.requestedAt > 5000)
    {
        view.requestedWeapon = -1;
        view.animations.clear();
        view.started = false;
        return;
    }
    if (view.started)
    {
        const auto &animation = view.animations.front();
        const int duration = weaponQAV[animation.qav]->at10;
        const double elapsed = (now - view.startedAt) * (kTicRate / 1000.0);
        if (elapsed < duration)
        {
            qav = animation.qav;
            ticks = int(elapsed);
            subtick = int((elapsed - ticks) * 65536);
            return;
        }
        if (view.animations.size() == 1 && (qav == animation.qav ||
            (qav >= 0 && qav == view.confirmedQav) || view.requestedWeapon >= 0))
        {
            if (animation.phase == WeaponSwitchPhase::Lower)
                qav = -1;
            else
            {
                qav = animation.qav;
                ticks = duration - 1;
                subtick = 0;
            }
            return;
        }
        view.animations.pop_front();
        view.started = false;
    }
    if (!view.animations.empty())
    {
        view.startedAt = now;
        view.started = true;
        qav = view.animations.front().qav;
        ticks = 0;
        subtick = 0;
    }
}

bool predictedHasAmmo(int amount)
{
    return gInfiniteAmmo || predictedWeapon.ammo >= amount;
}

void predictDischarge(PLAYER *player, WeaponSound sound, int cost, bool replay)
{
    if (!predictedHasAmmo(1)) return;
    if (!gInfiniteAmmo)
        predictedWeapon.ammo = max(0, predictedWeapon.ammo - cost);
    predictWeaponSound(player, sound, replay);
}

void predictProjectile(PLAYER const &player, int type, int offset = 0, int speed = 0, int slopeOffset = 0, int angle = -1)
{
    if (!netPredictProjectileActive() || netCoopPlayerIsDowned(player.nPlayer) || netCoopPlayerIsSpectator(player.nPlayer)) return;
    uspritetype shooter;
    int height, slope;
    vec3_t velocity;
    if (!viewPredictionWeaponPose(player, shooter, height, slope, velocity)) return;
    vec3_t direction = {0, 0, slope + slopeOffset};
    if (type >= kMissileBase && type < kMissileMax)
    {
        // Autoaim is a read-only query on the snapshot's targets. Compute it
        // on a copy so speculative aiming does not alter the received player.
        PLAYER aimPlayer = player;
        aimPlayer.zWeapon = height;
        aimPlayer.slope = slope;
        UpdateAimVector(&aimPlayer, &shooter);
        direction = {aimPlayer.aim.dx, aimPlayer.aim.dy, aimPlayer.aim.dz};
    }
    actPredictProjectile(shooter, height, offset, type, direction, velocity, speed, angle);
}

void predictWeaponCallback(PLAYER *player, int trigger, bool replay)
{
    // Predict the cue from the callback argument without running its gameplay code.
    const int callback = predictedWeapon.callback;
    if (callback == nClientFireShotgun && trigger <= kMaxShotgunBarrels)
        predictDischarge(player, shotgunBlast(trigger), trigger, replay);
    else if (callback == nClientFireTommy && trigger <= 2)
        predictDischarge(player, kTommyBlast, trigger, replay);
    else if (callback == nClientFireSpread || callback == nClientAltFireSpread || callback == nClientAltFireSpread2)
    {
        const bool dual = callback == nClientAltFireSpread ||
            (callback == nClientAltFireSpread2 && powerupCheck(player, kPwUpTwoGuns) && predictedHasAmmo(2));
        predictDischarge(player, kTommyBlast, dual ? 2 : 1, replay);
    }
    else if (callback == nClientFireFlare || callback == nClientAltFireFlare)
    {
        const bool alt = callback == nClientAltFireFlare;
        if (predictedHasAmmo(1))
            predictProjectile(*player, alt ? kMissileFlareAlt : kMissileFlareRegular, muzzleOffset(trigger, 120));
        predictDischarge(player, kFlareBlast, callback == nClientAltFireFlare ? 8 : 1, replay);
    }
    else if (callback == nClientFireTesla && unsigned(trigger - 1) < ARRAY_SIZE(teslaMissiles))
    {
        auto const &requested = teslaMissiles[trigger - 1];
        auto const &shot = predictedHasAmmo(requested.ammo) ? requested : teslaMissiles[0];
        if (predictedHasAmmo(1)) predictProjectile(*player, shot.type, shot.offset);
        predictDischarge(player, shot.sound, shot.ammo, replay);
    }
    else if (callback == nClientAltFireTesla)
    {
        if (predictedHasAmmo(1)) predictProjectile(*player, kMissileTeslaAlt);
        predictDischarge(player, kTeslaAltBlast, 35, replay);
    }
    else if (callback == nClientFireNapalm || callback == nClientFireNapalm2)
    {
        if (predictedHasAmmo(1))
        {
            if (callback == nClientFireNapalm2)
            {
                predictProjectile(*player, kMissileFireballNapalm, -120);
                predictProjectile(*player, kMissileFireballNapalm, 120);
            }
            else predictProjectile(*player, kMissileFireballNapalm, muzzleOffset(trigger, 50));
        }
        predictDischarge(player, kNapalmBlast, callback == nClientFireNapalm2 ? 2 : 1, replay);
    }
    else if (callback == nClientAltFireNapalm && predictedHasAmmo(1))
    {
        predictProjectile(*player, kThingNapalmBall, 0, throwSpeed(0x8000), -4730);
        if (!gInfiniteAmmo) predictedWeapon.ammo = max(0, predictedWeapon.ammo - 12);
    }
    else if (callback == nClientFireSpray && predictedHasAmmo(1))
    {
        predictProjectile(*player, kMissileFlameSpray);
        if (!gInfiniteAmmo) predictedWeapon.ammo = max(0, predictedWeapon.ammo - 4);
    }
    else if (callback == nClientFireLifeLeech && CheckAmmo(player, 8, 1))
    {
        predictProjectile(*player, kMissileLifeLeechRegular, 0, 0, 0, trigger == 2 ? 1024 : 0);
        if (!gInfiniteAmmo) predictedWeapon.ammo = max(0, predictedWeapon.ammo - 1);
    }
    else if (callback == nClientThrowCan || callback == nClientThrowBundle ||
             callback == nClientThrowProx || callback == nClientThrowRemote)
    {
        const int type = callback == nClientThrowCan ? kThingArmedSpray : callback == nClientThrowBundle ? kThingArmedTNTBundle
            : callback == nClientThrowProx ? kThingArmedProxBomb : kThingArmedRemoteBomb;
        predictProjectile(*player, type, 0, throwSpeed(predictedWeapon.throwPower), -9460);
        predictedWeapon.throwPower = 0;
        predictWeaponSound(player, kThrowSound, replay);
    }
}

void predictedWeaponFrames(PLAYER *player, int start, int end, bool replay)
{
    const int qavIndex = predictedWeapon.qav;
    if (unsigned(qavIndex) >= kQAVEnd) return;
    QAV const *qav = weaponQAV[qavIndex];
    if (!qav || qav->ticksPerFrame <= 0) return;
    // Use private cosmetic randomness; sound playback must not advance the
    // simulation RNG. Replay of old input never emits or rerolls a sound.
    for (int i = max(0, qav->FirstFrameAfter(start)); i < qav->nFrames && i * qav->ticksPerFrame <= end; ++i)
    {
        FRAMEINFO const &frame = qav->frames[i];
        SOUNDINFO const &sound = frame.sound;
        if (!replay && sound.sound > 0)
        {
            const int variants = !VanillaMode() && sound.sndRange > 0 ? (sound.sndRange == 1 ? 2 : sound.sndRange) : 1;
            const int sample = netPredictLocalSound(sound.sound, variants, 16 + sound.priority);
            sndStartSample(sample, -1, -1, 0);
        }
        if (frame.nCallbackId > 0 && predictedWeapon.callback >= 0)
            predictWeaponCallback(player, frame.nCallbackId, replay);
    }
}

void predictedWeaponStart(PLAYER *player, int qav, bool replay, int callback = -1, bool loop = false)
{
    if (qav < 0 || qav >= kQAVEnd || !weaponQAV[qav]) return;
    predictedWeapon.qav = qav;
    predictedWeapon.callback = callback;
    predictedWeapon.timer = max(0, weaponQAV[qav]->at10 - kTicsPerFrame);
    predictedWeapon.loop = loop;
    predictedWeaponFrames(player, -kTicsPerFrame, 0, replay);
}
}

void WeaponPredictReset(PLAYER const *player, uint32_t acknowledged)
{
    observeWeaponSwitch(player, acknowledged);
    predictedWeapon = {};
    if (!player) return;
    predictedWeapon.weapon = player->curWeapon;
    predictedWeapon.qav = player->weaponQav;
    predictedWeapon.timer = player->weaponTimer;
    predictedWeapon.state = player->weaponState;
    predictedWeapon.callback = player->qavCallback;
    predictedWeapon.ammo = unsigned(player->weaponAmmo) < ARRAY_SIZE(player->ammoCount)
        ? player->ammoCount[player->weaponAmmo] : INT_MAX;
    predictedWeapon.throwPower = player->throwPower;
    predictedWeapon.throwTicks = clamp(int32_t(uint32_t(gFrameClock) - uint32_t(player->throwTime)), 0, 240);
    predictedWeapon.loop = player->qavLoop;
    predictedWeapon.valid = true;
}

static void predictedWeaponRest(PLAYER *player, bool replay)
{
    auto &w = predictedWeapon;
    const bool akimbo = powerupCheck(player, kPwUpTwoGuns) != 0;
    switch (w.weapon)
    {
    case kWeaponPitchfork: w.qav = 1; break;
    case kWeaponFlare: w.qav = akimbo && w.state == 3 && checkAmmo2(player, 1, 2) ? 46 : 42; break;
    case kWeaponShotgun:
        if (w.state == 6) { w.state = akimbo && predictedHasAmmo(4) ? 7 : 1; break; }
        if (w.state == 1 && predictedHasAmmo(1))
        {
            w.state = akimbo && !VanillaMode() && predictedHasAmmo(4) ? 7 : (predictedHasAmmo(2) ? 3 : 2);
            predictedWeaponStart(player, 57, replay);
        }
        else w.qav = w.state == 7 ? 60 : (w.state == 3 ? 53 : (w.state == 2 ? 52 : 51));
        break;
    case kWeaponTommy: w.qav = akimbo && checkAmmo2(player, 3, 2) ? 70 : 65; break;
    case kWeaponNapalm: w.qav = akimbo && w.state == 3 && checkAmmo2(player, 4, 2) ? 121 : 90; break;
    case kWeaponSprayCan:
        if (w.state == 4) w.state = 3;
        if (w.state == 3) w.qav = 9;
        else if (w.state == 1) { w.state = 3; predictedWeaponStart(player, 8, replay); }
        break;
    case kWeaponTNT:
        if (w.state == 3) w.qav = 20;
        else if (w.state == 1 && CheckAmmo(player, 5, 1)) { w.state = 3; predictedWeaponStart(player, 16, replay); }
        break;
    case kWeaponProxyTNT:
        if (w.state == 8) { w.state = 7; predictedWeaponStart(player, 25, replay); }
        else if (w.state == 7) w.qav = 27;
        break;
    case kWeaponRemoteTNT:
        if (w.state == 10) w.qav = 36;
        else if (w.state == 11) w.qav = 37;
        break;
    case kWeaponTesla: if (w.state == 2) w.qav = akimbo && checkAmmo2(player, 7, 10) ? 83 : 75; break;
    case kWeaponLifeLeech: if (w.state == 2) w.qav = 112; break;
    case kWeaponVoodoo: w.qav = 101; break;
    case kWeaponBeast: w.qav = 94; break;
    }
}

void WeaponPredictCommand(PLAYER *player, GINPUT const &input, bool replay, uint32_t sequence)
{
    if (!player || !player->pXSprite || !predictedWeapon.valid) return;
#ifdef NOONE_EXTENSIONS
    if (gPlayerCtrl[player->nPlayer].qavScene.index >= 0 && player->pXSprite->health > 0) return;
#endif
    if (player->pXSprite->health <= 0)
    {
        predictedWeapon.qav = -1;
        predictedWeapon.loop = false;
        return;
    }
    if (!replay && !netIsDemoPlayback())
        predictWeaponSwitch(*player, input, sequence);
    auto &w = predictedWeapon;
    const bool primary = input.buttonFlags.shoot;
    const bool secondary = input.buttonFlags.shoot2 && !primary;
    if (w.qav >= 0 && w.qav < kQAVEnd && weaponQAV[w.qav] && w.timer > 0)
    {
        const int elapsed = weaponQAV[w.qav]->at10 - w.timer;
        predictedWeaponFrames(player, elapsed - kTicsPerFrame, elapsed, replay);
        w.timer -= kTicsPerFrame;
    }
    if (w.loop)
    {
        auto *qav = unsigned(w.qav) < kQAVEnd ? weaponQAV[w.qav] : nullptr;
        if (primary && predictedHasAmmo(1) && qav && qav->at10 > 0)
        {
            // Retain sub-frame carry at the loop boundary, as WeaponProcess does.
            while (w.timer <= 0)
                w.timer += qav->at10;
        }
        else
        {
            w.loop = false;
            w.timer = 0;
        }
        return;
    }
    w.timer = max(0, w.timer);
    if ((w.weapon == kWeaponTNT && w.state == 6) || (w.weapon == kWeaponSprayCan && w.state == 7) ||
        (w.weapon == kWeaponProxyTNT && w.state == 9) || (w.weapon == kWeaponRemoteTNT && w.state == 13))
    {
        w.throwTicks = min(w.throwTicks + kTicsPerFrame, 240);
        w.throwPower = divscale16(w.throwTicks, 240);
    }
    if (w.weapon == kWeaponTNT)
    {
        if (w.state == 4) { if (!secondary || primary) w.state = 5; return; }
        if (w.state == 5)
        {
            if (secondary) { w.state = 1; predictedWeaponStart(player, 22, replay); }
            else if (primary) { w.state = 6; w.throwTicks = 0; }
            return;
        }
        if (w.state == 6) { if (!primary) { w.state = 1; predictedWeaponStart(player, 23, replay, nClientThrowBundle); } return; }
    }
    if (w.weapon == kWeaponSprayCan)
    {
        if (w.state == 5) { if (!secondary || primary) w.state = 6; return; }
        if (w.state == 6)
        {
            if (secondary) { w.state = 3; predictedWeaponStart(player, 13, replay); }
            else if (primary) { w.state = 7; w.throwTicks = 0; }
            return;
        }
        if (w.state == 7) { if (!primary) { w.state = 1; predictedWeaponStart(player, 14, replay, nClientThrowCan); } return; }
    }
    if (w.weapon == kWeaponProxyTNT && w.state == 9)
    { if (!primary) { w.state = 8; predictedWeaponStart(player, 29, replay, nClientThrowProx); } return; }
    if (w.weapon == kWeaponRemoteTNT && w.state == 13)
    { if (!primary) { w.state = 11; predictedWeaponStart(player, 39, replay, nClientThrowRemote); } return; }
    if (w.timer > 0) return;
    if (w.weapon == kWeaponTesla && w.state == 4)
    {
        w.state = 5;
        predictedWeaponStart(player, powerupCheck(player, kPwUpTwoGuns) && predictedHasAmmo(10) ? 84 : 77,
                             replay, nClientFireTesla, true);
        return;
    }
    if (w.weapon == kWeaponTesla && ((w.state == 5 && !primary) || w.state == 7))
    {
        w.state = 2;
        predictedWeaponStart(player, powerupCheck(player, kPwUpTwoGuns) && checkAmmo2(player, 7, 10) ? 87 : 80, replay);
        return;
    }
    if (!primary && !secondary) { predictedWeaponRest(player, replay); return; }
    if (input.newWeapon || input.keyFlags.nextWeapon || input.keyFlags.prevWeapon ||
        input.keyFlags.lastWeapon || input.keyFlags.holsterWeapon) return;
    if (player->isUnderwater && BannedUnderwater(w.weapon)) return;
    if (!CheckAmmo(player, player->weaponAmmo, 1)) return;
    if (!predictedHasAmmo(1) && w.weapon != kWeaponLifeLeech && (w.weapon != kWeaponRemoteTNT || w.state != 11)) return;
    const bool akimbo = powerupCheck(player, kPwUpTwoGuns) != 0;
    switch (w.weapon)
    {
    case kWeaponPitchfork: predictedWeaponStart(player, 2, replay); break;
    case kWeaponSprayCan:
        if (w.state == 3)
        {
            w.state = secondary ? 5 : 4;
            predictedWeaponStart(player, secondary ? 12 : 10, replay, primary ? nClientFireSpray : -1, primary);
        }
        break;
    case kWeaponTNT:
        if (w.state == 3) { w.state = secondary ? 4 : 6; w.throwTicks = 0; predictedWeaponStart(player, 21, replay); }
        break;
    case kWeaponProxyTNT:
        if (w.state == 7) { w.state = secondary ? 8 : 9; w.throwTicks = 0; predictedWeaponStart(player, secondary ? 28 : 27, replay); }
        break;
    case kWeaponRemoteTNT:
        if (w.state == 10) { w.state = secondary ? 11 : 13; w.throwTicks = 0; predictedWeaponStart(player, secondary ? 38 : 36, replay); }
        else if (w.state == 11 && primary) { w.state = 12; predictedWeaponStart(player, 40, replay); }
        break;
    case kWeaponShotgun:
        if (w.state == 1 || w.state == 6) { predictedWeaponRest(player, replay); break; }
        if (w.state == 7) { w.state = 6; predictedWeaponStart(player, secondary ? 62 : 61, replay, nClientFireShotgun); }
        else if (w.state == 3) { w.state = secondary ? 1 : 2; predictedWeaponStart(player, secondary ? 56 : 54, replay, nClientFireShotgun); }
        else if (w.state == 2) { w.state = 1; predictedWeaponStart(player, 55, replay, nClientFireShotgun); }
        break;
    case kWeaponTommy:
        predictedWeaponStart(player, akimbo && predictedHasAmmo(2) ? (secondary ? 73 : 71) : (secondary ? 67 : 66),
                             replay, secondary ? nClientAltFireSpread2 : nClientFireTommy, primary);
        break;
    case kWeaponFlare:
    {
        const bool alt = secondary && predictedHasAmmo(8);
        predictedWeaponStart(player, akimbo && predictedHasAmmo(alt ? 16 : 2) ? 48 : 43,
                             replay, alt ? nClientAltFireFlare : nClientFireFlare);
        break;
    }
    case kWeaponTesla:
        if (secondary)
        {
            const bool charged = predictedHasAmmo(35);
            const bool dual = akimbo && predictedHasAmmo(charged ? 70 : 10);
            predictedWeaponStart(player, charged ? (dual ? 85 : 78) : (dual ? 84 : 77), replay, nClientFireTesla);
        }
        else if (w.state == 2 || w.state == 5)
        {
            if (w.state == 2) w.state = 4;
            predictedWeaponStart(player, akimbo && predictedHasAmmo(10) ? 84 : 77, replay, nClientFireTesla);
        }
        break;
    case kWeaponNapalm:
    {
        const bool dual = akimbo && (secondary || VanillaMode() || predictedHasAmmo(2));
        const bool legacyAlt = secondary && gGameOptions.weaponsV10x && !VanillaMode();
        const int callback = secondary && !legacyAlt ? nClientAltFireNapalm : legacyAlt && dual ? nClientFireNapalm2 : nClientFireNapalm;
        predictedWeaponStart(player, dual ? (legacyAlt ? 123 : 122) : 91, replay, callback);
        break;
    }
    case kWeaponLifeLeech:
        if (primary || (gGameOptions.nGameType <= kGameTypeCoop && !predictedHasAmmo(1) && player->pXSprite->health < (25 << 4)))
        {
            predictWeaponSound(player, kLeechBlast, replay);
            predictedWeaponStart(player, 116, replay, nClientFireLifeLeech);
        }
        else
        {
            predictedWeaponStart(player, 119, replay);
            predictWeaponSound(player, kLeechThrowSound, replay);
            predictProjectile(*player, kThingDroppedLifeLeech, 0, 0x19999, -4730);
            w.state = -1;
        }
        break;
    case kWeaponVoodoo:
        // The authoritative hit selection uses RNG; the prediction shows a
        // fixed stab and will reconcile to the selected animation on receipt.
        if (secondary) predictWeaponSound(player, kVoodooAltSound, replay);
        predictedWeaponStart(player, secondary ? 110 : (player->aimTarget < 0 ? 107 : 103), replay); break;
    case kWeaponBeast:
        // The local attack pose may vary, but replay must reuse the same
        // command's choice. Hit detection and damage remain authoritative.
        predictedWeaponStart(player, 95 + netPredictCosmeticRandom(4), replay); break;
    }
}

void WeaponDraw(PLAYER *pPlayer, int a2, int x, int y, int a5)
{
    dassert(pPlayer != NULL);
    const bool vanilla = VanillaMode();
    int qav = pPlayer->weaponQav, timer = pPlayer->weaponTimer, state = pPlayer->weaponState;
    int weapon = pPlayer->curWeapon;
    int ticks = -1, subtick = -1;
    if (netPredictActive() && pPlayer == gMe && predictedWeapon.valid)
    {
        qav = predictedWeapon.qav;
        timer = predictedWeapon.timer;
        state = predictedWeapon.state;
        weapon = predictedWeapon.weapon;
        drawWeaponSwitchFrame(qav, ticks, subtick);
        if (ticks < 0 && weapon == kWeaponNone && timer <= 0)
            return;
    }
    if (qav < 0 || qav >= kQAVEnd || !weaponQAV[qav])
        return;
    QAV * pQAV = weaponQAV[qav];
    if (ticks < 0 && timer == 0)
    {
        if (((state == -1) || (pPlayer->curWeapon == kWeaponShotgun && state == 7)) && !vanilla) // if shotgun with guns akimbo, or ran out of ammo, set to last seq frame
            ticks = pQAV->at10-1;
        else
            ticks = (int)totalclock % pQAV->at10;
    }
    else if (ticks < 0)
        ticks = ClipRange(pQAV->at10 - timer, 0, pQAV->at10-1);
    pQAV->x = x;
    pQAV->y = y;
    int flags = 2 | kQavOrientationQ16;
    // The spray can's firing state looks wrong when blended between poses.
    if (!vanilla && gWeaponInterpolate == kWeaponInterpolateAll && (weapon != kWeaponSprayCan || state != 4))
        flags |= RS_LERP;
    int nInv = powerupCheck(pPlayer, kPwUpShadowCloak);
    if (nInv >= 120 * 8 || (nInv != 0 && ((int)totalclock & 32)))
    {
        a2 = -128;
        flags |= 1;
    }
    pQAV->Draw(ticks, flags, a2, a5, vanilla ? 0 : W_WEAPON_START, subtick);
}

void WeaponPlay(PLAYER *pPlayer)
{
    dassert(pPlayer != NULL);
    if (pPlayer->weaponQav == -1)
        return;
    QAV *pQAV = weaponQAV[pPlayer->weaponQav];
    pQAV->nSprite = pPlayer->pSprite->index;
    int nTicks = pQAV->at10 - pPlayer->weaponTimer;
    pQAV->Play(nTicks-kTicsPerFrame, nTicks, pPlayer->qavCallback, pPlayer);
}

void StartQAV(PLAYER *pPlayer, int nWeaponQAV, int a3 = -1, char a4 = 0)
{
    dassert(nWeaponQAV < kQAVEnd);
    pPlayer->weaponQav = nWeaponQAV;
    pPlayer->weaponTimer = weaponQAV[nWeaponQAV]->at10;
    pPlayer->qavCallback = a3;
    pPlayer->qavLoop = a4;
    weaponQAV[nWeaponQAV]->Preload();
    WeaponPlay(pPlayer);
    pPlayer->weaponTimer -= kTicsPerFrame;
}

struct WEAPONTRACK
{
    int at0; // x aim speed
    int at4; // y aim speed
    int at8; // angle range
    int atc;
    int at10; // predict
    bool bIsProjectile;
};

WEAPONTRACK gWeaponTrack[] = {
    { 0, 0, 0, 0, 0, false },
    { 0x6000, 0x6000, 0x71, 0x55, 0x111111, false },
    { 0x8000, 0x8000, 0x71, 0x55, 0x2aaaaa, true },
    { 0x10000, 0x10000, 0x38, 0x1c, 0, false },
    { 0x6000, 0x8000, 0x38, 0x1c, 0, false },
    { 0x6000, 0x6000, 0x38, 0x1c, 0x2aaaaa, true },
    { 0x6000, 0x6000, 0x71, 0x55, 0, true },
    { 0x6000, 0x6000, 0x71, 0x38, 0, true },
    { 0x8000, 0x10000, 0x71, 0x55, 0x255555, true },
    { 0x10000, 0x10000, 0x71, 0, 0, true },
    { 0x10000, 0x10000, 0xaa, 0, 0, false },
    { 0x6000, 0x6000, 0x71, 0x55, 0, true },
    { 0x6000, 0x6000, 0x71, 0x55, 0, true },
    { 0x6000, 0x6000, 0x71, 0x55, 0, false },
};

void UpdateAimVector(PLAYER *pPlayer, uspritetype const *shooter)
{
    short nSprite;
    spritetype *pSprite;
    dassert(pPlayer != NULL);
    auto const *pPSprite = shooter ? shooter : reinterpret_cast<uspriteptr_t>(pPlayer->pSprite);
    // Hitscan autoaim must select the same historical targets as the trace.
    // Restore before weapon callbacks can apply damage or spawn projectiles.
    bool const hitscanWeapon = pPlayer->curWeapon == kWeaponPitchfork || pPlayer->curWeapon == kWeaponShotgun
        || pPlayer->curWeapon == kWeaponTommy || pPlayer->curWeapon == kWeaponBeast;
    NetLagCompensationScope lagCompensation(hitscanWeapon ? pPlayer->pSprite : nullptr);
    int x = pPSprite->x;
    int y = pPSprite->y;
    int z = pPlayer->zWeapon;
    int nSector = pPSprite->sectnum;
    Aim aim;
    aim.dx = Cos(pPSprite->ang)>>16;
    aim.dy = Sin(pPSprite->ang)>>16;
    aim.dz = pPlayer->slope;
    WEAPONTRACK *pWeaponTrack = &gWeaponTrack[pPlayer->curWeapon];
    int nTarget = -1;
    pPlayer->aimTargetsCount = 0;
    const char bAutoAimWeapon = pPlayer->curWeapon == kWeaponVoodoo || pPlayer->curWeapon == kWeaponLifeLeech || (gProfile[pPlayer->nPlayer].nAutoAim == 3 && pPlayer->curWeapon == kWeaponPitchfork); // always autoaim for these weapons
    if (gProfile[pPlayer->nPlayer].nAutoAim == 1 || (gProfile[pPlayer->nPlayer].nAutoAim == 2 && !pWeaponTrack->bIsProjectile) || bAutoAimWeapon)
    {
        int nClosest = 0x7fffffff;
        if (!VanillaMode()) // check for ror so autoaim can work peering above water
            CheckLink(&x, &y, &z, &nSector);
        for (nSprite = headspritestat[kStatDude]; nSprite >= 0; nSprite = nextspritestat[nSprite])
        {
            pSprite = &sprite[nSprite];
            if (pSprite->index == pPSprite->index)
                continue;
            if (!gGameOptions.bFriendlyFire && IsTargetTeammate(pPlayer, pSprite))
                continue;
            if (pSprite->flags&32)
                continue;
            if (!(pSprite->flags&8))
                continue;
            int x2 = pSprite->x;
            int y2 = pSprite->y;
            int z2 = pSprite->z;
            int nDist = approxDist(x2-x, y2-y);
            if (nDist == 0 || nDist > 51200)
                continue;
            if (pWeaponTrack->at10)
            {
                int t = divscale12(nDist,pWeaponTrack->at10);
                x2 += (xvel[nSprite]*t)>>12;
                y2 += (yvel[nSprite]*t)>>12;
                z2 += (zvel[nSprite]*t)>>8;
            }
            int lx = x + mulscale30(Cos(pPSprite->ang), nDist);
            int ly = y + mulscale30(Sin(pPSprite->ang), nDist);
            int lz = z + mulscale10(pPlayer->slope, nDist);
            int zRange = mulscale10(9460, nDist);
            int top, bottom;
            GetSpriteExtents(pSprite, &top, &bottom);
            if (lz-zRange>bottom || lz+zRange<top)
                continue;
            int angle = getangle(x2-x,y2-y);
            if (klabs(((angle-pPSprite->ang+1024)&2047)-1024) > pWeaponTrack->at8)
                continue;
            if (pPlayer->aimTargetsCount < 16 && cansee(x,y,z,nSector,x2,y2,z2,pSprite->sectnum))
                pPlayer->aimTargets[pPlayer->aimTargetsCount++] = nSprite;
            // Inlined?
            int dz = (lz-z2)>>8;
            int dy = (ly-y2)>>4;
            int dx = (lx-x2)>>4;
            int nDist2 = ksqrt(dx*dx+dy*dy+dz*dz);
            if (nDist2 >= nClosest)
                continue;
            DUDEINFO *pDudeInfo = getDudeInfo(pSprite->type);
            int center = (pSprite->yrepeat*pDudeInfo->aimHeight)<<2;
            int dzCenter = (z2-center)-z;
            if (cansee(x, y, z, nSector, x2, y2, z2, pSprite->sectnum))
            {
                nClosest = nDist2;
                aim.dx = Cos(angle)>>16;
                aim.dy = Sin(angle)>>16;
                aim.dz = divscale10(dzCenter, nDist);
                nTarget = nSprite;
            }
        }
        if (pWeaponTrack->atc > 0)
        {
            for (nSprite = headspritestat[kStatThing]; nSprite >= 0; nSprite = nextspritestat[nSprite])
            {
                pSprite = &sprite[nSprite];
                if (!gGameOptions.bFriendlyFire && IsTargetTeammate(pPlayer, pSprite))
                    continue;
                if (!(pSprite->flags&8))
                    continue;
                int x2 = pSprite->x;
                int y2 = pSprite->y;
                int z2 = pSprite->z;
                int dx = x2-x;
                int dy = y2-y;
                int dz = z2-z;
                int nDist = approxDist(dx, dy);
                if (nDist == 0 || nDist > 51200)
                    continue;
                int lx = x + mulscale30(Cos(pPSprite->ang), nDist);
                int ly = y + mulscale30(Sin(pPSprite->ang), nDist);
                int lz = z + mulscale10(pPlayer->slope, nDist);
                int zRange = mulscale10(9460, nDist);
                int top, bottom;
                GetSpriteExtents(pSprite, &top, &bottom);
                if (lz-zRange>bottom || lz+zRange<top)
                    continue;
                int angle = getangle(dx,dy);
                if (klabs(((angle-pPSprite->ang+1024)&2047)-1024) > pWeaponTrack->atc)
                    continue;
                if (pPlayer->aimTargetsCount < 16 && cansee(x,y,z,nSector,pSprite->x,pSprite->y,pSprite->z,pSprite->sectnum))
                    pPlayer->aimTargets[pPlayer->aimTargetsCount++] = nSprite;
                // Inlined?
                int dz2 = (lz-z2)>>8;
                int dy2 = (ly-y2)>>4;
                int dx2 = (lx-x2)>>4;
                int nDist2 = ksqrt(dx2*dx2+dy2*dy2+dz2*dz2);
                if (nDist2 >= nClosest)
                    continue;
                if (cansee(x, y, z, nSector, pSprite->x, pSprite->y, pSprite->z, pSprite->sectnum))
                {
                    nClosest = nDist2;
                    aim.dx = Cos(angle)>>16;
                    aim.dy = Sin(angle)>>16;
                    aim.dz = divscale10(dz, nDist);
                    nTarget = nSprite;
                }
            }
        }
    }
    Aim aim2;
    aim2 = aim;
    RotateVector((int*)&aim2.dx, (int*)&aim2.dy, -pPSprite->ang);
    aim2.dz -= pPlayer->slope;
    pPlayer->relAim.dx = interpolate(pPlayer->relAim.dx, aim2.dx, pWeaponTrack->at0);
    pPlayer->relAim.dy = interpolate(pPlayer->relAim.dy, aim2.dy, pWeaponTrack->at0);
    pPlayer->relAim.dz = interpolate(pPlayer->relAim.dz, aim2.dz, pWeaponTrack->at4);
    pPlayer->aim = pPlayer->relAim;
    RotateVector((int*)&pPlayer->aim.dx, (int*)&pPlayer->aim.dy, pPSprite->ang);
    pPlayer->aim.dz += pPlayer->slope;
    pPlayer->aimTarget = nTarget;
}

struct t_WeaponModes
{
    int at0;
    int at4;
};

t_WeaponModes weaponModes[] = {
    { 0, -1 },
    { 1, -1 },
    { 1, 1 },
    { 1, 2 },
    { 1, 3 },
    { 1, 4 },
    { 1, 5 },
    { 1, 6 },
    { 1, 7 },
    { 1, 8 },
    { 1, 9 },
    { 1, 10 },
    { 1, 11 },
    { 0, -1 },
};

namespace
{
// Only the authoritative switch plays QAV sounds and changes the live player.
template <bool preview>
void startSwitchQav(PLAYER *player, int qav)
{
    if (preview)
        player->weaponQav = qav;
    else
        StartQAV(player, qav, -1, 0);
}

template <bool preview>
void raiseWeapon(PLAYER *pPlayer)
{
    dassert(pPlayer != NULL);
    int prevWeapon = pPlayer->curWeapon;
    pPlayer->curWeapon = pPlayer->input.newWeapon;
    pPlayer->input.newWeapon = kWeaponNone;
    pPlayer->weaponAmmo = weaponModes[pPlayer->curWeapon].at4;
    switch (pPlayer->curWeapon)
    {
    case kWeaponPitchfork:
        pPlayer->weaponState = 0;
        startSwitchQav<preview>(pPlayer, 0);
        break;
    case kWeaponSprayCan:
        if (pPlayer->weaponState == 2)
        {
            pPlayer->weaponState = 3;
            startSwitchQav<preview>(pPlayer, 8);
        }
        else
        {
            pPlayer->weaponState = 0;
            startSwitchQav<preview>(pPlayer, 4);
        }
        break;
    case kWeaponTNT:
        if (gInfiniteAmmo || checkAmmo2(pPlayer, 5, 1))
        {
            if ((pPlayer->weaponState == 2) && (prevWeapon == kWeaponNone) && !VanillaMode()) // if quickly switching from tnt to spray can and back, don't put away lighter
                prevWeapon = kWeaponSprayCan;
            pPlayer->weaponState = 3;
            if (prevWeapon == kWeaponSprayCan)
                startSwitchQav<preview>(pPlayer, 16);
            else
                startSwitchQav<preview>(pPlayer, 18);
        }
        break;
    case kWeaponProxyTNT:
        if (gInfiniteAmmo || checkAmmo2(pPlayer, 10, 1))
        {
            pPlayer->weaponState = 7;
            startSwitchQav<preview>(pPlayer, 25);
        }
        break;
    case kWeaponRemoteTNT:
        if (gInfiniteAmmo || checkAmmo2(pPlayer, 11, 1))
        {
            pPlayer->weaponState = 10;
            startSwitchQav<preview>(pPlayer, 31);
        }
        else
        {
            startSwitchQav<preview>(pPlayer, 32);
            pPlayer->weaponState = 11;
        }
        break;
    case kWeaponShotgun:
        if (powerupCheck(pPlayer, kPwUpTwoGuns))
        {
            if (gInfiniteAmmo || pPlayer->ammoCount[2] >= 4)
                startSwitchQav<preview>(pPlayer, 59);
            else
                startSwitchQav<preview>(pPlayer, 50);
            if (gInfiniteAmmo || pPlayer->ammoCount[2] >= 4)
                pPlayer->weaponState = 7;
            else if (pPlayer->ammoCount[2] > 1)
                pPlayer->weaponState = 3;
            else if (pPlayer->ammoCount[2] > 0)
                pPlayer->weaponState = 2;
            else
                pPlayer->weaponState = 1;
        }
        else
        {
            if (gInfiniteAmmo || pPlayer->ammoCount[2] > 1)
                pPlayer->weaponState = 3;
            else if (pPlayer->ammoCount[2] > 0)
                pPlayer->weaponState = 2;
            else
                pPlayer->weaponState = 1;
            startSwitchQav<preview>(pPlayer, 50);
        }
        break;
    case kWeaponTommy:
        if (powerupCheck(pPlayer, kPwUpTwoGuns) && checkAmmo2(pPlayer, 3, 2))
        {
            pPlayer->weaponState = 1;
            startSwitchQav<preview>(pPlayer, 69);
        }
        else
        {
            pPlayer->weaponState = 0;
            startSwitchQav<preview>(pPlayer, 64);
        }
        break;
    case kWeaponVoodoo:
        if (gInfiniteAmmo || checkAmmo2(pPlayer, 9, 1))
        {
            pPlayer->weaponState = 2;
            startSwitchQav<preview>(pPlayer, 100);
        }
        break;
    case kWeaponFlare:
        if (powerupCheck(pPlayer, kPwUpTwoGuns) && checkAmmo2(pPlayer, 1, 2))
        {
            startSwitchQav<preview>(pPlayer, 45);
            pPlayer->weaponState = 3;
        }
        else
        {
            startSwitchQav<preview>(pPlayer, 41);
            pPlayer->weaponState = 2;
        }
        break;
    case kWeaponTesla:
        if (checkAmmo2(pPlayer, 7, 1))
        {
            pPlayer->weaponState = 2;
            if (powerupCheck(pPlayer, kPwUpTwoGuns))
                startSwitchQav<preview>(pPlayer, 82);
            else
                startSwitchQav<preview>(pPlayer, 74);
        }
        else
        {
            pPlayer->weaponState = 3;
            startSwitchQav<preview>(pPlayer, 74);
        }
        break;
    case kWeaponNapalm:
        if (powerupCheck(pPlayer, kPwUpTwoGuns))
        {
            startSwitchQav<preview>(pPlayer, 120);
            pPlayer->weaponState = 3;
        }
        else
        {
            startSwitchQav<preview>(pPlayer, 89);
            pPlayer->weaponState = 2;
        }
        break;
    case kWeaponLifeLeech:
        pPlayer->weaponState = 2;
        startSwitchQav<preview>(pPlayer, 111);
        break;
    case kWeaponBeast:
        pPlayer->weaponState = 2;
        startSwitchQav<preview>(pPlayer, 93);
        break;
    }
}

template <bool preview>
void lowerWeapon(PLAYER *pPlayer)
{
    dassert(pPlayer != NULL);
    if (checkLitSprayOrTNT(pPlayer))
        return;
    pPlayer->throwPower = 0;
    const int prevState = pPlayer->weaponState;
    const int prevWeapon = pPlayer->curWeapon;
    switch (pPlayer->curWeapon)
    {
    case kWeaponPitchfork:
        startSwitchQav<preview>(pPlayer, 3);
        break;
    case kWeaponSprayCan:
        if (!preview) sfxKill3DSound(pPlayer->pSprite, -1, 441);
        switch (prevState)
        {
        case 1:
            if (VanillaMode())
            {
                startSwitchQav<preview>(pPlayer, 7);
            }
            else if (pPlayer->input.newWeapon == kWeaponTNT) // do not put away lighter if TNT was selected while throwing a spray can
            {
                pPlayer->weaponState = 2;
                startSwitchQav<preview>(pPlayer, 11);
                raiseWeapon<preview>(pPlayer);
                return;
            }
            break;
        case 2:
            pPlayer->weaponState = 1;
            raiseWeapon<preview>(pPlayer);
            return;
        case 4:
            if (pPlayer->input.newWeapon == kWeaponTNT && !VanillaMode())
            {
                pPlayer->weaponState = 2;
                startSwitchQav<preview>(pPlayer, 11);
                return;
            }
            pPlayer->weaponState = 1;
            startSwitchQav<preview>(pPlayer, 11);
            if (VanillaMode())
                pPlayer->input.newWeapon = kWeaponNone;
            lowerWeapon<preview>(pPlayer);
            break;
        case 0:
            if ((pPlayer->input.newWeapon == kWeaponTNT) && !VanillaMode()) // if switched to tnt before lighter is ignited, don't execute spray can equip qav
            {
                pPlayer->weaponState = 3;
                startSwitchQav<preview>(pPlayer, 16);
                raiseWeapon<preview>(pPlayer);
                return;
            }
            break;
        case 3:
            if (pPlayer->input.newWeapon == kWeaponTNT)
            {
                pPlayer->weaponState = 2;
                startSwitchQav<preview>(pPlayer, 11);
                return;
            }
            pPlayer->weaponState = 1;
            if (pPlayer->input.newWeapon == kWeaponSprayCan)
            {
                startSwitchQav<preview>(pPlayer, 11);
                pPlayer->input.newWeapon = kWeaponNone;
                lowerWeapon<preview>(pPlayer);
            }
            else // use fixed qav animation for lowering spray can
                startSwitchQav<preview>(pPlayer, !VanillaMode() && weaponQAV[kQAVCanDown2Fix] ? kQAVCanDown2Fix : 11);
            break;
        case 7: // throwing ignited alt fire spray (this happens when submerging underwater while holding down throw spray can)
            if (VanillaMode() || (pPlayer->input.newWeapon != kWeaponNone))
                break;
            pPlayer->weaponState = 1;
            startSwitchQav<preview>(pPlayer, 11);
            break;
        }
        break;
    case kWeaponTNT:
        switch (prevState)
        {
        case 1:
            if (!VanillaMode() && (pPlayer->input.newWeapon == kWeaponSprayCan)) // do not put away lighter if switched to spray can
            {
                pPlayer->weaponState = 2;
                startSwitchQav<preview>(pPlayer, 11);
                raiseWeapon<preview>(pPlayer);
                return;
            }
            startSwitchQav<preview>(pPlayer, 7);
            break;
        case 2:
            raiseWeapon<preview>(pPlayer);
            break;
        case 3:
            if (pPlayer->input.newWeapon == kWeaponSprayCan)
            {
                pPlayer->weaponState = 2;
                startSwitchQav<preview>(pPlayer, 17);
            }
            else
            {
                startSwitchQav<preview>(pPlayer, 19);
            }
            break;
        default:
            break;
        }
        break;
    case kWeaponProxyTNT:
        switch (prevState)
        {
        case 7:
            startSwitchQav<preview>(pPlayer, 26);
            break;
        }
        break;
    case kWeaponRemoteTNT:
        switch (prevState)
        {
        case 10:
            startSwitchQav<preview>(pPlayer, 34);
            break;
        case 11:
            startSwitchQav<preview>(pPlayer, 35);
            break;
        }
        break;
    case kWeaponShotgun:
        if (powerupCheck(pPlayer, kPwUpTwoGuns) && (VanillaMode() || (gInfiniteAmmo || CheckAmmo(pPlayer, 2, 4))))
            startSwitchQav<preview>(pPlayer, 63);
        else
            startSwitchQav<preview>(pPlayer, 58);
        break;
    case kWeaponTommy:
        if (powerupCheck(pPlayer, kPwUpTwoGuns) && pPlayer->weaponState == 1)
            startSwitchQav<preview>(pPlayer, 72);
        else
            startSwitchQav<preview>(pPlayer, 68);
        break;
    case kWeaponFlare:
        if (powerupCheck(pPlayer, kPwUpTwoGuns) && pPlayer->weaponState == 3)
            startSwitchQav<preview>(pPlayer, 49);
        else
            startSwitchQav<preview>(pPlayer, 44);
        break;
    case kWeaponVoodoo:
        startSwitchQav<preview>(pPlayer, 109);
        break;
    case kWeaponTesla:
        if (checkAmmo2(pPlayer, 7, 10) && powerupCheck(pPlayer, kPwUpTwoGuns))
            startSwitchQav<preview>(pPlayer, 88);
        else
            startSwitchQav<preview>(pPlayer, 81);
        break;
    case kWeaponNapalm:
        if (powerupCheck(pPlayer, kPwUpTwoGuns) && (VanillaMode() || (gInfiniteAmmo || CheckAmmo(pPlayer, 4, 2))))
            startSwitchQav<preview>(pPlayer, 124);
        else
            startSwitchQav<preview>(pPlayer, 92);
        break;
    case kWeaponLifeLeech:
        startSwitchQav<preview>(pPlayer, 119);
        break;
    case kWeaponBeast:
        startSwitchQav<preview>(pPlayer, 99);
        break;
    }
    pPlayer->curWeapon = kWeaponNone;
    pPlayer->qavLoop = 0;

    if ((prevWeapon != kWeaponTNT && prevWeapon != kWeaponSprayCan) && !VanillaMode()) // reset weapon state after switching weapon (except when switching from tnt/spray)
        pPlayer->weaponState = 0;
}
}

void WeaponRaise(PLAYER *pPlayer)
{
    raiseWeapon<false>(pPlayer);
}

void WeaponLower(PLAYER *pPlayer)
{
    lowerWeapon<false>(pPlayer);
}

void WeaponUpdateState(PLAYER *pPlayer)
{
    static int lastWeapon = kWeaponNone;
    static int lastState = 0;
    XSPRITE *pXSprite = pPlayer->pXSprite;
    int va = pPlayer->curWeapon;
    int vb = pPlayer->weaponState;
    if (va != lastWeapon || vb != lastState)
    {
        lastWeapon = va;
        lastState = vb;
    }
    switch (lastWeapon)
    {
    case kWeaponPitchfork:
        pPlayer->weaponQav = 1;
        break;
    case kWeaponSprayCan:
        switch (vb)
        {
        case 0:
            pPlayer->weaponState = 1;
            StartQAV(pPlayer, 5, -1, 0);
            break;
        case 1:
            if (CheckAmmo(pPlayer, 6, 1))
            {
                pPlayer->weaponState = 3;
                StartQAV(pPlayer, 8, -1, 0);
            }
            else
                pPlayer->weaponQav = 6;
            break;
        case 3:
            pPlayer->weaponQav = 9;
            break;
        case 4:
            if (CheckAmmo(pPlayer, 6, 1))
            {
                pPlayer->weaponQav = 9;
                pPlayer->weaponState = 3;
            }
            else
            {
                pPlayer->weaponState = 1;
                StartQAV(pPlayer, 11, -1, 0);
            }
            sfxKill3DSound(pPlayer->pSprite, -1, 441);
            break;
        }
        break;
    case kWeaponTNT:
        switch (vb)
        {
        case 1:
            if (pPlayer->weaponAmmo == 5 && CheckAmmo(pPlayer, 5, 1))
            {
                pPlayer->weaponState = 3;
                StartQAV(pPlayer, 16, -1, 0);
            }
            break;
        case 0:
            pPlayer->weaponState = 1;
            StartQAV(pPlayer, 5, -1, 0);
            break;
        case 2:
            if (pPlayer->ammoCount[5] > 0)
            {
                pPlayer->weaponState = 3;
                StartQAV(pPlayer, 16, -1, 0);
            }
            else
                pPlayer->weaponQav = 6;
            break;
        case 3:
            pPlayer->weaponQav = 20;
            break;
        }
        break;
    case kWeaponProxyTNT:
        switch (vb)
        {
        case 7:
            pPlayer->weaponQav = 27;
            break;
        case 8:
            pPlayer->weaponState = 7;
            StartQAV(pPlayer, 25, -1, 0);
            break;
        }
        break;
    case kWeaponRemoteTNT:
        switch (vb)
        {
        case 10:
            pPlayer->weaponQav = 36;
            break;
        case 11:
            pPlayer->weaponQav = 37;
            break;
        case 12:
            if (pPlayer->ammoCount[11] > 0)
            {
                pPlayer->weaponState = 10;
                StartQAV(pPlayer, 31, -1, 0);
            }
            else
                pPlayer->weaponState = -1;
            break;
        }
        break;
    case kWeaponShotgun:
        switch (vb)
        {
        case 6:
            if (powerupCheck(pPlayer, kPwUpTwoGuns) && (gInfiniteAmmo || CheckAmmo(pPlayer, 2, 4)))
                pPlayer->weaponState = 7;
            else
                pPlayer->weaponState = 1;
            break;
        case 7:
            pPlayer->weaponQav = 60;
            break;
        case 1:
            if (CheckAmmo(pPlayer, 2, 1))
            {
                sfxPlay3DSound(pPlayer->pSprite, 410, 3, 2);
                StartQAV(pPlayer, 57, nClientEjectShell, 0);
                if (powerupCheck(pPlayer, kPwUpTwoGuns) && (gInfiniteAmmo || CheckAmmo(pPlayer, 2, 4)) && !VanillaMode()) // if we now have enough ammo to carry two shotguns, update the gun state and give back our second shotgun
                    pPlayer->weaponState = 7;
                else if (gInfiniteAmmo || pPlayer->ammoCount[2] > 1)
                    pPlayer->weaponState = 3;
                else
                    pPlayer->weaponState = 2;
            }
            else
                pPlayer->weaponQav = 51;
            break;
        case 2:
            pPlayer->weaponQav = 52;
            break;
        case 3:
            pPlayer->weaponQav = 53;
            break;
        }
        break;
    case kWeaponTommy:
        if (powerupCheck(pPlayer, kPwUpTwoGuns) && checkAmmo2(pPlayer, 3, 2))
        {
            pPlayer->weaponQav = 70;
            pPlayer->weaponState = 1;
        }
        else
        {
            pPlayer->weaponQav = 65;
            pPlayer->weaponState = 0;
        }
        break;
    case kWeaponFlare:
        if (powerupCheck(pPlayer, kPwUpTwoGuns))
        {
            if (vb == 3 && checkAmmo2(pPlayer, 1, 2))
                pPlayer->weaponQav = 46;
            else
            {
                pPlayer->weaponQav = 42;
                pPlayer->weaponState = 2;
            }
        }
        else
            pPlayer->weaponQav = 42;
        break;
    case kWeaponVoodoo:
        if (pXSprite->height < 256 && klabs(pPlayer->swayHeight) > 768)
            pPlayer->weaponQav = 102;
        else
            pPlayer->weaponQav = 101;
        break;
    case kWeaponTesla:
        switch (vb)
        {
        case 2:
            if (checkAmmo2(pPlayer, 7, 10) && powerupCheck(pPlayer, kPwUpTwoGuns))
                pPlayer->weaponQav = 83;
            else
                pPlayer->weaponQav = 75;
            break;
        case 3:
            pPlayer->weaponQav = 76;
            break;
        }
        break;
    case kWeaponNapalm:
        switch (vb)
        {
        case 3:
            if (powerupCheck(pPlayer, kPwUpTwoGuns) && (gInfiniteAmmo || CheckAmmo(pPlayer, 4, VanillaMode() ? 4 : 2)))
                pPlayer->weaponQav = 121;
            else
                pPlayer->weaponQav = 90;
            break;
        case 2:
            pPlayer->weaponQav = 90;
            break;
        }
        break;
    case kWeaponLifeLeech:
        switch (vb)
        {
        case 2:
            pPlayer->weaponQav = 112;
            break;
        }
        break;
    case kWeaponBeast:
        pPlayer->weaponQav = 94;
        break;
    }
}

void FirePitchfork(int nTrigger, PLAYER *pPlayer)
{
    Aim *aim = &pPlayer->aim;
#ifdef NOONE_EXTENSIONS
    if (nTrigger == 1024)
    {
        // for WLB
        for (int i = 0; i < 4; i++)
            actFireVector(pPlayer->pSprite, 0, pPlayer->zWeapon - pPlayer->pSprite->z, aim->dx, aim->dy, aim->dz, kVectorTine);
    }
    else
#endif
    {
        int r1 = Random2(2000);
        int r2 = Random2(2000);
        int r3 = Random2(2000);

        for (int i = 0; i < 4; i++)
            actFireVector(pPlayer->pSprite, (2 * i - 3) * 40, pPlayer->zWeapon - pPlayer->pSprite->z, aim->dx + r1, aim->dy + r2, aim->dz + r3, kVectorTine);
    }
}

void FireSpray(int, PLAYER *pPlayer)
{
    playerFireMissile(pPlayer, 0, pPlayer->aim.dx, pPlayer->aim.dy, pPlayer->aim.dz, kMissileFlameSpray);
    UseAmmo(pPlayer, 6, 4);
    if (CheckAmmo(pPlayer, 6, 1))
        sfxPlay3DSound(pPlayer->pSprite, 441, 1, 2);
    else
        sfxKill3DSound(pPlayer->pSprite, -1, 441);
}

void ThrowCan(int, PLAYER *pPlayer)
{
    sfxKill3DSound(pPlayer->pSprite, -1, 441);
    int nSpeed = throwSpeed(pPlayer->throwPower);
    playWeaponSound(pPlayer, kThrowSound);
    spritetype *pSprite = playerFireThing(pPlayer, 0, -9460, kThingArmedSpray, nSpeed);
    if (pSprite)
    {
        sfxPlay3DSound(pSprite, 441, 0, 0);
        pSprite->shade = -128;
        evPost(pSprite->index, 3, pPlayer->fuseTime, kCmdOn, pPlayer->nSprite);
        int nXSprite = pSprite->extra;
        XSPRITE *pXSprite = &xsprite[nXSprite];
        pXSprite->Impact = 1;
        UseAmmo(pPlayer, 6, gAmmoItemData[0].count);
        pPlayer->throwPower = 0;
    }
}

void DropCan(int, PLAYER *pPlayer)
{
    sfxKill3DSound(pPlayer->pSprite, -1, 441);
    spritetype *pSprite = playerFireThing(pPlayer, 0, 0, kThingArmedSpray, 0);
    if (pSprite)
    {
        evPost(pSprite->index, 3, pPlayer->fuseTime, kCmdOn, pPlayer->nSprite);
        UseAmmo(pPlayer, 6, gAmmoItemData[0].count);
    }
}

void ExplodeCan(int, PLAYER *pPlayer)
{
    sfxKill3DSound(pPlayer->pSprite, -1, 441);
    spritetype *pSprite = playerFireThing(pPlayer, 0, 0, kThingArmedSpray, 0);
    evPost(pSprite->index, 3, 0, kCmdOn, pPlayer->nSprite);
    UseAmmo(pPlayer, 6, gAmmoItemData[0].count);
    StartQAV(pPlayer, 15, -1);
    pPlayer->curWeapon = kWeaponNone;
    pPlayer->throwPower = 0;
}

void ThrowBundle(int, PLAYER *pPlayer)
{
    sfxKill3DSound(pPlayer->pSprite, 16, -1);
    int nSpeed = throwSpeed(pPlayer->throwPower);
    playWeaponSound(pPlayer, kThrowSound);
    spritetype *pSprite = playerFireThing(pPlayer, 0, -9460, kThingArmedTNTBundle, nSpeed);
    int nXSprite = pSprite->extra;
    XSPRITE *pXSprite = &xsprite[nXSprite];
    if (pPlayer->fuseTime < 0)
        pXSprite->Impact = 1;
    else
        evPost(pSprite->index, 3, pPlayer->fuseTime, kCmdOn, pPlayer->nSprite);
    UseAmmo(pPlayer, 5, 1);
    pPlayer->throwPower = 0;
}

void DropBundle(int, PLAYER *pPlayer)
{
    sfxKill3DSound(pPlayer->pSprite, 16, -1);
    spritetype *pSprite = playerFireThing(pPlayer, 0, 0, kThingArmedTNTBundle, 0);
    evPost(pSprite->index, 3, pPlayer->fuseTime, kCmdOn, pPlayer->nSprite);
    UseAmmo(pPlayer, 5, 1);
}

void ExplodeBundle(int, PLAYER *pPlayer)
{
    sfxKill3DSound(pPlayer->pSprite, 16, -1);
    spritetype *pSprite = playerFireThing(pPlayer, 0, 0, kThingArmedTNTBundle, 0);
    evPost(pSprite->index, 3, 0, kCmdOn, pPlayer->nSprite);
    UseAmmo(pPlayer, 5, 1);
    StartQAV(pPlayer, 24, -1, 0);
    pPlayer->curWeapon = kWeaponNone;
    pPlayer->throwPower = 0;
}

void ThrowProx(int, PLAYER *pPlayer)
{
    int nSpeed = throwSpeed(pPlayer->throwPower);
    playWeaponSound(pPlayer, kThrowSound);
    spritetype *pSprite = playerFireThing(pPlayer, 0, -9460, kThingArmedProxBomb, nSpeed);
    evPost(pSprite->index, 3, 240, kCmdOn, pPlayer->nSprite);
    UseAmmo(pPlayer, 10, 1);
    pPlayer->throwPower = 0;
}

void DropProx(int, PLAYER *pPlayer)
{
    spritetype *pSprite = playerFireThing(pPlayer, 0, 0, kThingArmedProxBomb, 0);
    evPost(pSprite->index, 3, 240, kCmdOn, pPlayer->nSprite);
    UseAmmo(pPlayer, 10, 1);
}

void ThrowRemote(int, PLAYER *pPlayer)
{
    int nSpeed = throwSpeed(pPlayer->throwPower);
    playWeaponSound(pPlayer, kThrowSound);
    spritetype *pSprite = playerFireThing(pPlayer, 0, -9460, kThingArmedRemoteBomb, nSpeed);
    int nXSprite = pSprite->extra;
    XSPRITE *pXSprite = &xsprite[nXSprite];
    pXSprite->rxID = remoteBombChannel(pPlayer->nPlayer);
    UseAmmo(pPlayer, 11, 1);
    pPlayer->throwPower = 0;
}

void DropRemote(int, PLAYER *pPlayer)
{
    spritetype *pSprite = playerFireThing(pPlayer, 0, 0, kThingArmedRemoteBomb, 0);
    int nXSprite = pSprite->extra;
    XSPRITE *pXSprite = &xsprite[nXSprite];
    pXSprite->rxID = remoteBombChannel(pPlayer->nPlayer);
    UseAmmo(pPlayer, 11, 1);
}

void FireRemote(int, PLAYER *pPlayer)
{
    evSend(0, 0, remoteBombChannel(pPlayer->nPlayer), kCmdOn, pPlayer->nSprite);
}

void FireShotgun(int nTrigger, PLAYER *pPlayer)
{
    dassert(nTrigger > 0 && nTrigger <= kMaxShotgunBarrels);
    playWeaponSound(pPlayer, shotgunBlast(nTrigger));
    if (nTrigger == 1)
    {
        pPlayer->tiltEffect = 30;
        pPlayer->visibility = 20;
    }
    else
    {
        pPlayer->tiltEffect = 50;
        pPlayer->visibility = 40;
    }
    int n = nTrigger<<4;
    for (int i = 0; i < n; i++)
    {
        int r1, r2, r3;
        VECTOR_TYPE nType;
        if (nTrigger == 1)
        {
            r1 = Random3(1500);
            r2 = Random3(1500);
            r3 = Random3(500);
            nType = kVectorShell;
        }
        else
        {
            r1 = Random3(2500);
            r2 = Random3(2500);
            r3 = Random3(1500);
            nType = kVectorShellAP;
        }
        actFireVector(pPlayer->pSprite, 0, pPlayer->zWeapon-pPlayer->pSprite->z, pPlayer->aim.dx+r1, pPlayer->aim.dy+r2, pPlayer->aim.dz+r3, nType);
    }
    UseAmmo(pPlayer, pPlayer->weaponAmmo, nTrigger);
    pPlayer->flashEffect = 1;
    if (pPlayer == gMe && powerupCheck(pPlayer, kPwUpTwoGuns))
        ctrlJoystickRumble(n>>2);
}

void EjectShell(int, PLAYER *pPlayer)
{
    SpawnShellEject(pPlayer, 25, 35);
    SpawnShellEject(pPlayer, 48, 35);
}

void FireTommy(int nTrigger, PLAYER *pPlayer)
{
    Aim *aim = &pPlayer->aim;
    playWeaponSound(pPlayer, kTommyBlast);
    switch (nTrigger)
    {
    case 1:
    {
        int r1 = Random3(400);
        int r2 = Random3(1200);
        int r3 = Random3(1200);
        actFireVector(pPlayer->pSprite, 0, pPlayer->zWeapon-pPlayer->pSprite->z, aim->dx+r3, aim->dy+r2, aim->dz+r1, kVectorTommyregular);
        SpawnBulletEject(pPlayer, -15, -45);
        pPlayer->visibility = 20;
        break;
    }
    case 2:
    {
        int r1 = Random3(400);
        int r2 = Random3(1200);
        int r3 = Random3(1200);
        actFireVector(pPlayer->pSprite, -120, pPlayer->zWeapon-pPlayer->pSprite->z, aim->dx+r3, aim->dy+r2, aim->dz+r1, kVectorTommyregular);
        SpawnBulletEject(pPlayer, -140, -45);
        r1 = Random3(400);
        r2 = Random3(1200);
        r3 = Random3(1200);
        actFireVector(pPlayer->pSprite, 120, pPlayer->zWeapon-pPlayer->pSprite->z, aim->dx+r3, aim->dy+r2, aim->dz+r1, kVectorTommyregular);
        SpawnBulletEject(pPlayer, 140, 45);
        pPlayer->visibility = 30;
        break;
    }
    }
    UseAmmo(pPlayer, pPlayer->weaponAmmo, nTrigger);
    pPlayer->flashEffect = 1;
    if (pPlayer == gMe && powerupCheck(pPlayer, kPwUpTwoGuns))
        ctrlJoystickRumble(nTrigger<<3);
}

#define kMaxSpread 14

void FireSpread(int nTrigger, PLAYER *pPlayer)
{
    dassert(nTrigger > 0 && nTrigger <= kMaxSpread);
    Aim *aim = &pPlayer->aim;
    int angle = (getangle(aim->dx, aim->dy)+((112*(nTrigger-1))/14-56))&2047;
    int dx = Cos(angle)>>16;
    int dy = Sin(angle)>>16;
    playWeaponSound(pPlayer, kTommyBlast);
    int r1, r2, r3;
    r1 = Random3(300);
    r2 = Random3(600);
    r3 = Random3(600);
    actFireVector(pPlayer->pSprite, 0, pPlayer->zWeapon-pPlayer->pSprite->z, dx+r3, dy+r2, aim->dz+r1, kVectorTommyAP);
    r1 = Random2(90);
    r2 = Random2(30);
    SpawnBulletEject(pPlayer, r2, r1);
    pPlayer->visibility = 20;
    UseAmmo(pPlayer, pPlayer->weaponAmmo, 1);
    pPlayer->flashEffect = 1;
}

void AltFireSpread(int nTrigger, PLAYER *pPlayer)
{
    dassert(nTrigger > 0 && nTrigger <= kMaxSpread);
    Aim *aim = &pPlayer->aim;
    int angle = (getangle(aim->dx, aim->dy)+((112*(nTrigger-1))/14-56))&2047;
    int dx = Cos(angle)>>16;
    int dy = Sin(angle)>>16;
    playWeaponSound(pPlayer, kTommyBlast);
    int r1, r2, r3;
    r1 = Random3(300);
    r2 = Random3(600);
    r3 = Random3(600);
    actFireVector(pPlayer->pSprite, -120, pPlayer->zWeapon-pPlayer->pSprite->z, dx+r3, dy+r2, aim->dz+r1, kVectorTommyAP);
    r1 = Random2(45);
    r2 = Random2(120);
    SpawnBulletEject(pPlayer, r2, r1);
    r1 = Random3(300);
    r2 = Random3(600);
    r3 = Random3(600);
    actFireVector(pPlayer->pSprite, 120, pPlayer->zWeapon-pPlayer->pSprite->z, dx+r3, dy+r2, aim->dz+r1, kVectorTommyAP);
    r1 = Random2(-45);
    r2 = Random2(-120);
    SpawnBulletEject(pPlayer, r2, r1);
    pPlayer->tiltEffect = 20;
    pPlayer->visibility = 30;
    UseAmmo(pPlayer, pPlayer->weaponAmmo, 2);
    pPlayer->flashEffect = 1;
}

void AltFireSpread2(int nTrigger, PLAYER *pPlayer)
{
    dassert(nTrigger > 0 && nTrigger <= kMaxSpread);
    Aim *aim = &pPlayer->aim;
    int angle = (getangle(aim->dx, aim->dy)+((112*(nTrigger-1))/14-56))&2047;
    int dx = Cos(angle)>>16;
    int dy = Sin(angle)>>16;
    playWeaponSound(pPlayer, kTommyBlast);
    if (powerupCheck(pPlayer, kPwUpTwoGuns) && checkAmmo2(pPlayer, 3, 2))
    {
        int r1, r2, r3;
        r1 = Random3(300);
        r2 = Random3(600);
        r3 = Random3(600);
        actFireVector(pPlayer->pSprite, -120, pPlayer->zWeapon-pPlayer->pSprite->z, dx+r3, dy+r2, aim->dz+r1, kVectorTommyAP);
        r1 = Random2(45);
        r2 = Random2(120);
        SpawnBulletEject(pPlayer, r2, r1);
        r1 = Random3(300);
        r2 = Random3(600);
        r3 = Random3(600);
        actFireVector(pPlayer->pSprite, 120, pPlayer->zWeapon-pPlayer->pSprite->z, dx+r3, dy+r2, aim->dz+r1, kVectorTommyAP);
        r1 = Random2(-45);
        r2 = Random2(-120);
        SpawnBulletEject(pPlayer, r2, r1);
        pPlayer->tiltEffect = 30;
        pPlayer->visibility = 45;
        UseAmmo(pPlayer, pPlayer->weaponAmmo, 2);
    }
    else
    {
        int r1, r2, r3;
        r1 = Random3(300);
        r2 = Random3(600);
        r3 = Random3(600);
        actFireVector(pPlayer->pSprite, 0, pPlayer->zWeapon-pPlayer->pSprite->z, dx+r3, dy+r2, aim->dz+r1, kVectorTommyAP);
        r1 = Random2(90);
        r2 = Random2(30);
        SpawnBulletEject(pPlayer, r2, r1);
        pPlayer->tiltEffect = 20;
        pPlayer->visibility = 30;
        UseAmmo(pPlayer, pPlayer->weaponAmmo, 1);
    }
    pPlayer->flashEffect = 1;
    if (!checkAmmo2(pPlayer, 3, 1))
    {
        WeaponLower(pPlayer);
        pPlayer->weaponState = -1;
    }
    if (pPlayer == gMe && powerupCheck(pPlayer, kPwUpTwoGuns))
        ctrlJoystickRumble(nTrigger<<3);
}

void FireFlare(int nTrigger, PLAYER *pPlayer)
{
    int offset = muzzleOffset(nTrigger, 120);
    playerFireMissile(pPlayer, offset, pPlayer->aim.dx, pPlayer->aim.dy, pPlayer->aim.dz, kMissileFlareRegular);
    UseAmmo(pPlayer, 1, 1);
    playWeaponSound(pPlayer, kFlareBlast);
    pPlayer->visibility = 30;
    pPlayer->flashEffect = 1;
}

void AltFireFlare(int nTrigger, PLAYER *pPlayer)
{
    int offset = muzzleOffset(nTrigger, 120);
    playerFireMissile(pPlayer, offset, pPlayer->aim.dx, pPlayer->aim.dy, pPlayer->aim.dz, kMissileFlareAlt);
    UseAmmo(pPlayer, 1, 8);
    playWeaponSound(pPlayer, kFlareBlast);
    pPlayer->visibility = 45;
    pPlayer->flashEffect = 1;
}

void FireVoodoo(int nTrigger, PLAYER *pPlayer)
{
    nTrigger--;
    int nSprite = pPlayer->nSprite;
    spritetype *pSprite = pPlayer->pSprite;
    if (nTrigger == 4)
    {
        actDamageSprite(nSprite, pSprite, kDamageBullet, 1<<4);
        return;
    }
    dassert(pPlayer->voodooTarget >= 0);
    spritetype *pTarget = &sprite[pPlayer->voodooTarget];
    if (!gGameOptions.bFriendlyFire && IsTargetTeammate(pPlayer, pTarget))
        return;
    switch (nTrigger)
    {
    case 0:
    {
        sfxPlay3DSound(pSprite, 460, 2, 0);
        fxSpawnBlood(pTarget, 17<<4);
        int nDamage = actDamageSprite(nSprite, pTarget, kDamageSpirit, 17<<4);
        UseAmmo(pPlayer, 9, nDamage/4);
        break;
    }
    case 1:
    {
        sfxPlay3DSound(pSprite, 460, 2, 0);
        fxSpawnBlood(pTarget, 17<<4);
        int nDamage = actDamageSprite(nSprite, pTarget, kDamageSpirit, 9<<4);
        if (IsPlayerSprite(pTarget))
            WeaponLower(&gPlayer[playerSlotFromSpriteType(pTarget->type)]);
        UseAmmo(pPlayer, 9, nDamage/4);
        break;
    }
    case 3:
    {
        sfxPlay3DSound(pSprite, 463, 2, 0);
        fxSpawnBlood(pTarget, 17<<4);
        int nDamage = actDamageSprite(nSprite, pTarget, kDamageSpirit, 49<<4);
        UseAmmo(pPlayer, 9, nDamage/4);
        break;
    }
    case 2:
    {
        sfxPlay3DSound(pSprite, 460, 2, 0);
        fxSpawnBlood(pTarget, 17<<4);
        int nDamage = actDamageSprite(nSprite, pTarget, kDamageSpirit, 11<<4);
        if (IsPlayerSprite(pTarget))
        {
            PLAYER *pOtherPlayer = &gPlayer[playerSlotFromSpriteType(pTarget->type)];
            pOtherPlayer->blindEffect = 128;
        }
        UseAmmo(pPlayer, 9, nDamage/4);
        break;
    }
    }
}

void AltFireVoodoo(int nTrigger, PLAYER *pPlayer)
{
    vec3_t pos = pPlayer->pSprite->xyz;
    if (!VanillaMode()) // check for ror so voodoo doll attack can work peering above water
    {
        pos.z = pPlayer->zWeapon; // offset view height to weapon level
        int nSector = pPlayer->pSprite->sectnum;
        CheckLink(&pos.x, &pos.y, &pos.z, &nSector);
    }
    if (nTrigger == 2) {

        // by NoOne: trying to simulate v1.0x voodoo here.
        // dunno how exactly it works, but at least it not spend all the ammo on alt fire
        if (gGameOptions.weaponsV10x && !VanillaMode()) {
            int nCount = ClipHigh(pPlayer->ammoCount[9], pPlayer->aimTargetsCount);
            if (nCount > 0)
            {
                for (int i = 0; i < pPlayer->aimTargetsCount; i++)
                {
                    int nTarget = pPlayer->aimTargets[i];
                    spritetype* pTarget = &sprite[nTarget];
                    if (!gGameOptions.bFriendlyFire && IsTargetTeammate(pPlayer, pTarget))
                        continue;
                    int nDist = approxDist(pTarget->x - pos.x, pTarget->y - pos.y);
                    if (nDist > 0 && nDist < 51200)
                    {
                        int vc = pPlayer->ammoCount[9] >> 3;
                        int v8 = pPlayer->ammoCount[9] << 1;
                        int nDamage = (v8 + Random(vc)) << 4;
                        nDamage = (nDamage * ((51200 - nDist) + 1)) / 51200;
                        nDamage = actDamageSprite(pPlayer->nSprite, pTarget, kDamageSpirit, nDamage);

                        if (IsPlayerSprite(pTarget))
                        {
                            PLAYER* pOtherPlayer = &gPlayer[playerSlotFromSpriteType(pTarget->type)];
                            if (!pOtherPlayer->godMode || !powerupCheck(pOtherPlayer, kPwUpDeathMask))
                                powerupActivate(pOtherPlayer, kPwUpDeliriumShroom);
                        }
                        fxSpawnBlood(pTarget, 0);
                    }
                }
            }

            UseAmmo(pPlayer, 9, 20);
            pPlayer->weaponState = 0;
            return;
        }

        //int nAmmo = pPlayer->ammCount[9];
        int nCount = ClipHigh(pPlayer->ammoCount[9], pPlayer->aimTargetsCount);
        if (nCount > 0)
        {
            int v4 = pPlayer->ammoCount[9] - (pPlayer->ammoCount[9] / nCount) * nCount;
            for (int i = 0; i < pPlayer->aimTargetsCount; i++)
            {
                int nTarget = pPlayer->aimTargets[i];
                spritetype* pTarget = &sprite[nTarget];
                if (!gGameOptions.bFriendlyFire && IsTargetTeammate(pPlayer, pTarget))
                    continue;
                if (v4 > 0)
                    v4--;
                int nDist = approxDist(pTarget->x - pos.x, pTarget->y - pos.y);
                if (nDist > 0 && nDist < 51200)
                {
                    int vc = pPlayer->ammoCount[9] >> 3;
                    int v8 = pPlayer->ammoCount[9] << 1;
                    int nDamage = (v8 + Random2(vc)) << 4;
                    nDamage = (nDamage * ((51200 - nDist) + 1)) / 51200;
                    nDamage = actDamageSprite(pPlayer->nSprite, pTarget, kDamageSpirit, nDamage);
                    UseAmmo(pPlayer, 9, nDamage);
                    if (IsPlayerSprite(pTarget))
                    {
                        PLAYER* pOtherPlayer = &gPlayer[playerSlotFromSpriteType(pTarget->type)];
                        if (!pOtherPlayer->godMode || !powerupCheck(pOtherPlayer, kPwUpDeathMask))
                            powerupActivate(pOtherPlayer, kPwUpDeliriumShroom);
                    }
                    fxSpawnBlood(pTarget, 0);
                }
            }
        }
        UseAmmo(pPlayer, 9, pPlayer->ammoCount[9]);
        pPlayer->hasWeapon[kWeaponVoodoo] = 0;
        pPlayer->weaponState = -1;
    }
}

void DropVoodoo(int nTrigger, PLAYER *pPlayer)
{
    UNREFERENCED_PARAMETER(nTrigger);
    sfxPlay3DSound(pPlayer->pSprite, 455, 2, 0);
    spritetype *pSprite = playerFireThing(pPlayer, 0, -4730, kThingVoodooHead, 0xccccc);
    if (pSprite)
    {
        int nXSprite = pSprite->extra;
        XSPRITE *pXSprite = &xsprite[nXSprite];
        pXSprite->data1 = pPlayer->ammoCount[9];
        evPost(pSprite->index, 3, 90, kCallbackDropVoodoo);
        UseAmmo(pPlayer, 6, gAmmoItemData[0].count);
        UseAmmo(pPlayer, 9, pPlayer->ammoCount[9]);
        pPlayer->hasWeapon[kWeaponVoodoo] = 0;
    }
}

void FireTesla(int nTrigger, PLAYER *pPlayer)
{
    if (unsigned(nTrigger - 1) < ARRAY_SIZE(teslaMissiles))
    {
        auto const *pMissile = &teslaMissiles[nTrigger - 1];
        if (!checkAmmo2(pPlayer, 7, pMissile->ammo))
        {
            pMissile = &teslaMissiles[0];
            if (!checkAmmo2(pPlayer, 7, pMissile->ammo))
            {
                pPlayer->weaponState = -1;
                pPlayer->weaponQav = 76;
                pPlayer->flashEffect = 0;
                return;
            }
        }
        playerFireMissile(pPlayer, pMissile->offset, pPlayer->aim.dx, pPlayer->aim.dy, pPlayer->aim.dz, pMissile->type);
        UseAmmo(pPlayer, pPlayer->weaponAmmo, pMissile->ammo);
        playWeaponSound(pPlayer, pMissile->sound);
        pPlayer->visibility = pMissile->visibility;
        pPlayer->flashEffect = pMissile->flash;
    }
}

void AltFireTesla(int nTrigger, PLAYER *pPlayer)
{
    UNREFERENCED_PARAMETER(nTrigger);
    playerFireMissile(pPlayer, 0, pPlayer->aim.dx, pPlayer->aim.dy, pPlayer->aim.dz, kMissileTeslaAlt);
    UseAmmo(pPlayer, pPlayer->weaponAmmo, 35);
    playWeaponSound(pPlayer, kTeslaAltBlast);
    pPlayer->visibility = 40;
    pPlayer->flashEffect = 1;
}

void FireNapalm(int nTrigger, PLAYER *pPlayer)
{
    int offset = muzzleOffset(nTrigger, 50);
    playerFireMissile(pPlayer, offset, pPlayer->aim.dx, pPlayer->aim.dy, pPlayer->aim.dz, kMissileFireballNapalm);
    playWeaponSound(pPlayer, kNapalmBlast);
    UseAmmo(pPlayer, 4, 1);
    pPlayer->flashEffect = 1;
}

void FireNapalm2(int nTrigger, PLAYER *pPlayer)
{
    UNREFERENCED_PARAMETER(nTrigger);
    playerFireMissile(pPlayer, -120, pPlayer->aim.dx, pPlayer->aim.dy, pPlayer->aim.dz, kMissileFireballNapalm);
    playerFireMissile(pPlayer, 120, pPlayer->aim.dx, pPlayer->aim.dy, pPlayer->aim.dz, kMissileFireballNapalm);
    playWeaponSound(pPlayer, kNapalmBlast);
    UseAmmo(pPlayer, 4, 2);
    pPlayer->flashEffect = 1;
}

void AltFireNapalm(int nTrigger, PLAYER *pPlayer)
{
    UNREFERENCED_PARAMETER(nTrigger);
    char UNUSED(bAkimbo) = powerupCheck(pPlayer, kPwUpTwoGuns);
    int nSpeed = throwSpeed(0x8000);
    spritetype *pMissile = playerFireThing(pPlayer, 0, -4730, kThingNapalmBall, nSpeed);
    if (pMissile)
    {
        XSPRITE *pXSprite = &xsprite[pMissile->extra];
        pXSprite->data4 = ClipHigh(pPlayer->ammoCount[4], 12);
        UseAmmo(pPlayer, 4, pXSprite->data4);
        seqSpawn(22, 3, pMissile->extra, -1);
        actBurnSprite(actSpriteIdToOwnerId(pPlayer->pSprite->index), pXSprite, 600);
        evPost(pMissile->index, 3, 0, kCallbackFXFlameLick);
        sfxPlay3DSound(pMissile, 480, 2, 0);
        pPlayer->visibility = 30;
        pPlayer->flashEffect = 1;
    }
}

void FireLifeLeech(int nTrigger, PLAYER *pPlayer)
{
    if (!CheckAmmo(pPlayer, 8, 1))
        return;
    int r1 = Random2(2000);
    int r2 = Random2(2000);
    int r3 = Random2(1000);
    spritetype *pMissile = playerFireMissile(pPlayer, 0, pPlayer->aim.dx+r1, pPlayer->aim.dy+r2, pPlayer->aim.dz+r3, kMissileLifeLeechRegular);
    if (pMissile)
    {
        XSPRITE *pXSprite = &xsprite[pMissile->extra];
        pXSprite->target = pPlayer->aimTarget;
        pMissile->ang = (nTrigger==2) ? 1024 : 0;
    }
    if (checkAmmo2(pPlayer, 8, 1))
        UseAmmo(pPlayer, 8, 1);
    else
        actDamageSprite(pPlayer->nSprite, pPlayer->pSprite, kDamageSpirit, 16);
    pPlayer->visibility = ClipHigh(pPlayer->visibility+5, 50);
}

void AltFireLifeLeech(int nTrigger, PLAYER *pPlayer)
{
    UNREFERENCED_PARAMETER(nTrigger);
    playWeaponSound(pPlayer, kLeechThrowSound);
    spritetype *pMissile = playerFireThing(pPlayer, 0, -4730, kThingDroppedLifeLeech, 0x19999);
    if (pMissile)
    {
        pMissile->cstat |= 4096;
        XSPRITE *pXSprite = &xsprite[pMissile->extra];
        pXSprite->Push = 1;
        pXSprite->Proximity = 1;
        pXSprite->DudeLockout = 1;
        pXSprite->stateTimer = 1;
        evPost(pMissile->index, 3, 120, kCallbackLeechStateTimer);
        if (gGameOptions.nGameType <= kGameTypeCoop)
        {
            int nAmmo = pPlayer->ammoCount[8];
            if (nAmmo < 25 && pPlayer->pXSprite->health > ((25-nAmmo)<<4))
            {
                actDamageSprite(pPlayer->nSprite, pPlayer->pSprite, kDamageSpirit, ((25-nAmmo)<<4));
                nAmmo = 25;
            }
            pXSprite->data3 = nAmmo;
            UseAmmo(pPlayer, 8, nAmmo);
        }
        else
        {
            pXSprite->data3 = pPlayer->ammoCount[8];
            pPlayer->ammoCount[8] = 0;
        }
        pPlayer->hasWeapon[kWeaponLifeLeech] = 0;
    }
}

void FireBeast(int nTrigger, PLAYER * pPlayer)
{
    UNREFERENCED_PARAMETER(nTrigger);
    int r1 = Random2(2000);
    int r2 = Random2(2000);
    int r3 = Random2(2000);
    actFireVector(pPlayer->pSprite, 0, pPlayer->zWeapon-pPlayer->pSprite->z, pPlayer->aim.dx+r1, pPlayer->aim.dy+r2, pPlayer->aim.dz+r3, kVectorBeastSlash);
}

char WeaponIsEquipable(PLAYER *pPlayer, int nWeapon, char checkUnderwater = true)
{
    if (!(nWeapon >= kWeaponPitchfork && nWeapon <= kWeaponRemoteTNT)) // invalid weapon
        return 0;
    if (checkUnderwater && pPlayer->isUnderwater && BannedUnderwater(nWeapon))
        return 0;
    if (pPlayer->hasWeapon[nWeapon])
    {
        for (int j = 0; j < weaponModes[nWeapon].at0; j++)
        {
            if (CheckWeaponAmmo(pPlayer, nWeapon, weaponModes[nWeapon].at4, 1))
                return 1;
        }
    }
    return 0;
}

char gWeaponUpgrade[][13] = {
    { 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 },
    { 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 },
    { 0, 0, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0 },
    { 0, 0, 1, 1, 1, 0, 1, 0, 0, 0, 0, 0, 0 },
    { 0, 0, 1, 1, 1, 0, 0, 1, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0, 0, 0 },
    { 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 1, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0 },
    { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 },
};

char WeaponUpgrade(PLAYER *pPlayer, char newWeapon)
{
    char weapon = pPlayer->curWeapon;
    if (!checkLitSprayOrTNT(pPlayer) && (gProfile[pPlayer->nPlayer].nWeaponSwitch&1) && (gWeaponUpgrade[pPlayer->curWeapon][newWeapon] || (gProfile[pPlayer->nPlayer].nWeaponSwitch&2)))
        weapon = newWeapon;
    return weapon;
}

int OrderNext[] = { kWeaponPitchfork, kWeaponFlare, kWeaponShotgun, kWeaponTommy, kWeaponNapalm, kWeaponTNT, kWeaponSprayCan, kWeaponTesla, kWeaponLifeLeech, kWeaponVoodoo, kWeaponProxyTNT, kWeaponRemoteTNT, kWeaponPitchfork, kWeaponPitchfork };
int OrderPrev[] = { kWeaponRemoteTNT, kWeaponRemoteTNT, kWeaponPitchfork, kWeaponFlare, kWeaponShotgun, kWeaponTommy, kWeaponNapalm, kWeaponTNT, kWeaponSprayCan, kWeaponTesla, kWeaponLifeLeech, kWeaponVoodoo, kWeaponProxyTNT, kWeaponPitchfork };

char WeaponFindNext(PLAYER *pPlayer, int *a2, char bDir)
{
    int weapon = pPlayer->curWeapon;
    int attempts = 0;
    do
    {
        if (bDir)
            weapon = OrderNext[weapon];
        else
            weapon = OrderPrev[weapon];
        if (weaponModes[weapon].at0 && pPlayer->hasWeapon[weapon])
        {
            if (weapon == kWeaponLifeLeech)
            {
                if (CheckAmmo(pPlayer, weaponModes[weapon].at4, 1))
                    break;
            }
            else
            {
                if (checkAmmo2(pPlayer, weaponModes[weapon].at4, 1))
                    break;
            }
        }
    } while (weapon != pPlayer->curWeapon && ++attempts < kWeaponMax);
    if (attempts == kWeaponMax)
        weapon = pPlayer->curWeapon;
    if (weapon == pPlayer->curWeapon)
    {
        if (!weaponModes[weapon].at0 || !CheckAmmo(pPlayer, weaponModes[weapon].at4, 1))
            weapon = kWeaponPitchfork;
    }
    if (a2)
        *a2 = 0;
    return weapon;
}

namespace
{
int cycleExplosives(PLAYER *player)
{
    const bool tnt = !player->isUnderwater && checkAmmo2(player, 5, 1);
    const bool proxy = checkAmmo2(player, 10, 1);
    const bool remote = checkAmmo2(player, 11, 1);
    switch (player->curWeapon)
    {
    case kWeaponTNT: return proxy ? kWeaponProxyTNT : remote ? kWeaponRemoteTNT : kWeaponTNT;
    case kWeaponProxyTNT: return remote ? kWeaponRemoteTNT : kWeaponTNT;
    case kWeaponRemoteTNT: return !tnt && proxy ? kWeaponProxyTNT : kWeaponTNT;
    default: return tnt ? kWeaponTNT : proxy ? kWeaponProxyTNT : remote ? kWeaponRemoteTNT : kWeaponTNT;
    }
}

int nextSelectableWeapon(PLAYER *player, int weapon, bool forward)
{
    const int previous = player->curWeapon;
    for (int i = 0; i < 3 && BannedUnderwater(weapon); ++i)
    {
        player->curWeapon = weapon;
        weapon = WeaponFindNext(player, nullptr, forward);
    }
    player->curWeapon = previous;
    return weapon;
}

void predictWeaponSwitch(PLAYER const &player, GINPUT const &input, uint32_t sequence)
{
    if (!input.newWeapon && !input.keyFlags.nextWeapon && !input.keyFlags.prevWeapon &&
        !input.keyFlags.lastWeapon && !input.keyFlags.holsterWeapon)
        return;
#ifdef NOONE_EXTENSIONS
    if (gModernMap && (player.pXSprite->sysData1 & kInputProcessNone)) return;
#endif
    auto &view = weaponSwitchView;
    PLAYER preview = player;
    if (view.requestedWeapon >= 0)
    {
        preview.curWeapon = view.requestedWeapon;
        preview.weaponState = view.requestedState;
        preview.weaponAmmo = weaponModes[preview.curWeapon].at4;
    }
    else if (predictedWeapon.weapon == preview.curWeapon)
        preview.weaponState = predictedWeapon.state;
    if (checkLitSprayOrTNT(&preview)) return;

    const bool holster = input.keyFlags.holsterWeapon && netAllowHolsterWeapon();
    int target = input.newWeapon;
    if (holster)
        target = kWeaponNone;
    else if (!VanillaMode() && input.keyFlags.lastWeapon && preview.curWeapon != kWeaponNone &&
             preview.curWeapon != preview.lastWeapon && WeaponIsEquipable(&preview, preview.lastWeapon))
        target = preview.lastWeapon;
    else if (input.keyFlags.nextWeapon || input.keyFlags.prevWeapon)
    {
        target = WeaponFindNext(&preview, nullptr, !input.keyFlags.prevWeapon);
        if (preview.isUnderwater && !VanillaMode())
            target = nextSelectableWeapon(&preview, target, input.keyFlags.nextWeapon);
        if (VanillaMode() && target == kWeaponTNT)
            target = cycleExplosives(&preview);
    }
    else if (target == kWeaponTNT)
        target = cycleExplosives(&preview);

    if (target == preview.curWeapon || (!holster && !WeaponIsEquipable(&preview, target))) return;

    const bool continueAnimation = view.started && !view.animations.empty();
    const bool alreadyLowering = continueAnimation && view.animations.front().phase != WeaponSwitchPhase::Raise;
    WeaponSwitchAnimation lower{-1, WeaponSwitchPhase::Lower}, raise{-1, WeaponSwitchPhase::Raise};
    preview.input.newWeapon = target;
    preview.weaponQav = -1;
    if (preview.curWeapon != kWeaponNone)
        lowerWeapon<true>(&preview);
    if (preview.curWeapon != target || target == kWeaponNone)
    {
        if (!alreadyLowering)
        {
            lower.qav = preview.weaponQav;
            if (weaponSwitchPhase(preview, player.curWeapon) == WeaponSwitchPhase::LowerWithLighter)
                lower.phase = WeaponSwitchPhase::LowerWithLighter;
        }
        if (target != kWeaponNone)
        {
            preview.input.newWeapon = target;
            preview.weaponQav = -1;
            raiseWeapon<true>(&preview);
        }
    }
    if (target != kWeaponNone)
        raise.qav = preview.weaponQav;

    const auto playable = [](WeaponSwitchAnimation const &animation) {
        return unsigned(animation.qav) < kQAVEnd && weaponQAV[animation.qav] && weaponQAV[animation.qav]->at10 > 0;
    };
    const bool playLower = playable(lower), playRaise = playable(raise);
    if (!playLower && !playRaise && !alreadyLowering) return;

    // A newer selection replaces phases that have not appeared yet.
    if (continueAnimation)
        view.animations.erase(view.animations.begin() + 1, view.animations.end());
    else
        view.animations.clear();
    if (playLower) view.animations.push_back(lower);
    if (playRaise) view.animations.push_back(raise);
    view.requestedWeapon = target;
    view.requestedState = preview.weaponState;
    view.requestSequence = sequence;
    view.requestedAt = timerGetFractionalTicks();
    view.confirmedQav = -1;
}
}

char WeaponFindLoaded(PLAYER *pPlayer, int *a2)
{
    char weapon = kWeaponPitchfork;
    int v14 = 0;
    if (weaponModes[pPlayer->curWeapon].at0 > 1)
    {
        for (int i = 0; i < weaponModes[pPlayer->curWeapon].at0; i++)
        {
            if (CheckAmmo(pPlayer, weaponModes[pPlayer->curWeapon].at4, 1))
            {
                v14 = i;
                weapon = pPlayer->curWeapon;
                break;
            }
        }
    }
    if (weapon == kWeaponPitchfork)
    {
        int vc = 0;
        for (int i = 0; i < kWeaponMax; i++)
        {
            int weapon = pPlayer->weaponOrder[vc][i];
            if (pPlayer->hasWeapon[weapon])
            {
                for (int j = 0; j < weaponModes[weapon].at0; j++)
                {
                    if (CheckWeaponAmmo(pPlayer, weapon, weaponModes[weapon].at4, 1))
                    {
                        if (a2)
                            *a2 = j;
                        return weapon;
                    }
                }
            }
        }
    }
    if (a2)
        *a2 = v14;
    return weapon;
}

char processSprayCan(PLAYER *pPlayer)
{
    const char bUseShootAsThrow = !VanillaMode() && pPlayer->input.buttonFlags.shoot;
    switch (pPlayer->weaponState)
    {
    case 5:
        if (!pPlayer->input.buttonFlags.shoot2 || bUseShootAsThrow)
            pPlayer->weaponState = 6;
        return 1;
    case 6:
        if (pPlayer->input.buttonFlags.shoot2 && !bUseShootAsThrow)
        {
            pPlayer->weaponState = 3;
            pPlayer->fuseTime = pPlayer->weaponTimer;
            StartQAV(pPlayer, 13, nClientDropCan, 0);
        }
        else if (pPlayer->input.buttonFlags.shoot)
        {
            pPlayer->weaponState = 7;
            pPlayer->fuseTime = 0;
            pPlayer->throwTime = (int)gFrameClock;
        }
        return 1;
    case 7:
    {
        pPlayer->throwPower = ClipHigh(divscale16((int)gFrameClock-pPlayer->throwTime,240), 65536);
        if (!pPlayer->input.buttonFlags.shoot)
        {
            if (!pPlayer->fuseTime)
                pPlayer->fuseTime = pPlayer->weaponTimer;
            pPlayer->weaponState = 1;
            StartQAV(pPlayer, 14, nClientThrowCan, 0);
        }
        return 1;
    }
    }
    return 0;
}

char processTNT(PLAYER *pPlayer)
{
    const char bUseShootAsThrow = !VanillaMode() && pPlayer->input.buttonFlags.shoot;
    switch (pPlayer->weaponState)
    {
    case 4:
        if (!pPlayer->input.buttonFlags.shoot2 || bUseShootAsThrow)
            pPlayer->weaponState = 5;
        return 1;
    case 5:
        if (pPlayer->input.buttonFlags.shoot2 && !bUseShootAsThrow)
        {
            pPlayer->weaponState = 1;
            pPlayer->fuseTime = pPlayer->weaponTimer;
            StartQAV(pPlayer, 22, nClientDropBundle, 0);
        }
        else if (pPlayer->input.buttonFlags.shoot)
        {
            pPlayer->weaponState = 6;
            pPlayer->fuseTime = 0;
            pPlayer->throwTime = (int)gFrameClock;
        }
        return 1;
    case 6:
    {
        pPlayer->throwPower = ClipHigh(divscale16((int)gFrameClock-pPlayer->throwTime,240), 65536);
        if (!pPlayer->input.buttonFlags.shoot)
        {
            if (!pPlayer->fuseTime)
                pPlayer->fuseTime = pPlayer->weaponTimer;
            pPlayer->weaponState = 1;
            StartQAV(pPlayer, 23, nClientThrowBundle, 0);
        }
        return 1;
    }
    }
    return 0;
}

char processProxy(PLAYER *pPlayer)
{
    switch (pPlayer->weaponState)
    {
    case 9:
        pPlayer->throwPower = ClipHigh(divscale16((int)gFrameClock-pPlayer->throwTime,240), 65536);
        pPlayer->weaponTimer = 0;
        if (!pPlayer->input.buttonFlags.shoot)
        {
            pPlayer->weaponState = 8;
            StartQAV(pPlayer, 29, nClientThrowProx, 0);
        }
        return 1;
    }
    return 0;
}

char processRemote(PLAYER *pPlayer)
{
    switch (pPlayer->weaponState)
    {
    case 13:
        pPlayer->throwPower = ClipHigh(divscale16((int)gFrameClock-pPlayer->throwTime,240), 65536);
        if (!pPlayer->input.buttonFlags.shoot)
        {
            pPlayer->weaponState = 11;
            StartQAV(pPlayer, 39, nClientThrowRemote, 0);
        }
        return 1;
    }
    return 0;
}

char processLeech(PLAYER *pPlayer)
{
    switch (pPlayer->weaponState)
    {
    case 4:
        pPlayer->weaponState = 6;
        StartQAV(pPlayer, 114, nClientFireLifeLeech, 1);
        return 1;
    case 6:
        if (!pPlayer->input.buttonFlags.shoot2)
        {
            pPlayer->weaponState = 2;
            StartQAV(pPlayer, 118, -1, 0);
            return 1;
        }
        break;
    case 8:
        pPlayer->weaponState = 2;
        StartQAV(pPlayer, 118, -1, 0);
        return 1;
    }
    return 0;
}

char processTesla(PLAYER *pPlayer)
{
    switch (pPlayer->weaponState)
    {
    case 4:
        pPlayer->weaponState = 5;
        if (checkAmmo2(pPlayer, 7, 10) && powerupCheck(pPlayer, kPwUpTwoGuns))
            StartQAV(pPlayer, 84, nClientFireTesla, 1);
        else
            StartQAV(pPlayer, 77, nClientFireTesla, 1);
        return 1;
    case 5:
        if (!pPlayer->input.buttonFlags.shoot)
        {
            pPlayer->weaponState = 2;
            if (checkAmmo2(pPlayer, 7, 10) && powerupCheck(pPlayer, kPwUpTwoGuns))
                StartQAV(pPlayer, 87, -1, 0);
            else
                StartQAV(pPlayer, 80, -1, 0);
            return 1;
        }
        break;
    case 7:
        pPlayer->weaponState = 2;
        if (checkAmmo2(pPlayer, 7, 10) && powerupCheck(pPlayer, kPwUpTwoGuns))
            StartQAV(pPlayer, 87, -1, 0);
        else
            StartQAV(pPlayer, 80, -1, 0);
        return 1;
    }
    return 0;
}

void WeaponProcess(PLAYER *pPlayer) {

    pPlayer->flashEffect = ClipLow(pPlayer->flashEffect - 1, 0);
    
    #ifdef NOONE_EXTENSIONS
    if (gPlayerCtrl[pPlayer->nPlayer].qavScene.index >= 0 && pPlayer->pXSprite->health > 0) {
        playerQavSceneProcess(pPlayer, &gPlayerCtrl[pPlayer->nPlayer].qavScene);
        UpdateAimVector(pPlayer);
        return;
    }
    #endif

    char bAlreadySetLastWeapon = 0;
    char bTNTRemoteProxyCycling = 1;
    if (pPlayer->pXSprite->health == 0)
    {
        pPlayer->qavLoop = 0;
        sfxKill3DSound(pPlayer->pSprite, 1, -1);
    }
    if (pPlayer->isUnderwater && BannedUnderwater(pPlayer->curWeapon))
    {
        pPlayer->lastWeapon = pPlayer->curWeapon;
        if (checkLitSprayOrTNT(pPlayer))
        {
            if (pPlayer->curWeapon == kWeaponSprayCan)
            {
                pPlayer->fuseTime = pPlayer->weaponTimer;
                DropCan(1, pPlayer);
                pPlayer->weaponState = 3;
            }
            else if (pPlayer->curWeapon == kWeaponTNT)
            {
                pPlayer->fuseTime = pPlayer->weaponTimer;
                DropBundle(1, pPlayer);
                pPlayer->weaponState = 1;
            }
        }
        WeaponLower(pPlayer);
        pPlayer->throwPower = 0;
    }
    WeaponPlay(pPlayer);
    UpdateAimVector(pPlayer);
    pPlayer->weaponTimer -= kTicsPerFrame;
    char bShoot = pPlayer->input.buttonFlags.shoot;
    char bShoot2 = pPlayer->input.buttonFlags.shoot2;
    if (pPlayer->qavLoop && pPlayer->pXSprite->health > 0)
    {
        if (bShoot && CheckAmmo(pPlayer, pPlayer->weaponAmmo, 1))
        {
            while (pPlayer->weaponTimer <= 0)
                pPlayer->weaponTimer += weaponQAV[pPlayer->weaponQav]->at10;
        }
        else
        {
            pPlayer->weaponTimer = 0;
            pPlayer->qavLoop = 0;
        }
        return;
    }
    pPlayer->weaponTimer = ClipLow(pPlayer->weaponTimer, 0);
    switch (pPlayer->curWeapon)
    {
    case kWeaponSprayCan:
        if (processSprayCan(pPlayer))
            return;
        break;
    case kWeaponTNT:
        if (processTNT(pPlayer))
            return;
        break;
    case kWeaponProxyTNT:
        if (processProxy(pPlayer))
            return;
        break;
    case kWeaponRemoteTNT:
        if (processRemote(pPlayer))
            return;
        break;
    }
    if (pPlayer->weaponTimer > 0)
        return;
    if (pPlayer->pXSprite->health == 0 || pPlayer->curWeapon == kWeaponNone)
        pPlayer->weaponQav = -1;
    switch (pPlayer->curWeapon)
    {
    case kWeaponLifeLeech:
        if (processLeech(pPlayer))
            return;
        break;
    case kWeaponTesla:
        if (processTesla(pPlayer))
            return;
        break;
    }
    if (pPlayer->nextWeapon && VanillaMode())
    {
        sfxKill3DSound(pPlayer->pSprite, -1, 441);
        pPlayer->weaponState = 0;
        pPlayer->input.newWeapon = pPlayer->nextWeapon;
        pPlayer->nextWeapon = kWeaponNone;
    }
    if ((pPlayer->curWeapon == kWeaponNone) && (pPlayer->input.newWeapon != kWeaponNone) && !VanillaMode()) // if player is switching weapon (and not holstered), clear next/prev keyflags
    {
        pPlayer->input.keyFlags.nextWeapon = 0;
        pPlayer->input.keyFlags.prevWeapon = 0;
        pPlayer->input.keyFlags.lastWeapon = 0;
    }
    if (pPlayer->input.keyFlags.lastWeapon)
    {
        pPlayer->input.keyFlags.lastWeapon = 0;
        if (!VanillaMode())
        {
            const int weapon = pPlayer->curWeapon;
            if (weapon && (weapon != pPlayer->lastWeapon)) // if current weapon is different to last weapon
            {
                if (WeaponIsEquipable(pPlayer, pPlayer->lastWeapon)) // if last weapon can be switched to
                {
                    pPlayer->input.keyFlags.nextWeapon = 0;
                    pPlayer->input.keyFlags.prevWeapon = 0;
                    pPlayer->nextWeapon = kWeaponNone;
                    pPlayer->weaponMode[pPlayer->lastWeapon] = 0;
                    pPlayer->input.newWeapon = pPlayer->lastWeapon;
                    pPlayer->lastWeapon = weapon;
                    bAlreadySetLastWeapon = 1;
                    bTNTRemoteProxyCycling = 0;
                }
            }
        }
        else
        {
            viewSetMessage("Last weapon button disabled for vanilla mode...", 0, MESSAGE_PRIORITY_PICKUP);
        }
    }
    const KEYFLAGS oldKeyFlags = pPlayer->input.keyFlags; // used to fix next/prev weapon issue for banned weapons
    if (pPlayer->input.keyFlags.nextWeapon)
    {
        pPlayer->input.keyFlags.nextWeapon = 0;
        if (VanillaMode())
        {
            pPlayer->weaponState = 0;
        }
        pPlayer->nextWeapon = kWeaponNone;
        int t;
        char weapon = WeaponFindNext(pPlayer, &t, 1);
        pPlayer->weaponMode[weapon] = t;
        if (VanillaMode())
        {
            if (pPlayer->curWeapon)
            {
                WeaponLower(pPlayer);
                pPlayer->nextWeapon = weapon;
                return;
            }
        }
        else
        {
            bTNTRemoteProxyCycling = 0; // next weapon should bypass tnt cycling logic
        }
        pPlayer->input.newWeapon = weapon;
    }
    if (pPlayer->input.keyFlags.prevWeapon)
    {
        pPlayer->input.keyFlags.prevWeapon = 0;
        if (VanillaMode())
        {
            pPlayer->weaponState = 0;
        }
        pPlayer->nextWeapon = kWeaponNone;
        int t;
        char weapon = WeaponFindNext(pPlayer, &t, 0);
        pPlayer->weaponMode[weapon] = t;
        if (VanillaMode())
        {
            if (pPlayer->curWeapon)
            {
                WeaponLower(pPlayer);
                pPlayer->nextWeapon = weapon;
                return;
            }
        }
        else
        {
            bTNTRemoteProxyCycling = 0; // prev weapon should bypass tnt cycling logic
        }
        pPlayer->input.newWeapon = weapon;
    }
    if (pPlayer->nextWeapon && !VanillaMode())
    {
        sfxKill3DSound(pPlayer->pSprite, -1, 441);
        pPlayer->input.newWeapon = pPlayer->nextWeapon;
        pPlayer->nextWeapon = kWeaponNone;
    }
    if (pPlayer->weaponState == -1)
    {
        pPlayer->weaponState = 0;
        int t;
        char weapon = WeaponFindLoaded(pPlayer, &t);
        pPlayer->weaponMode[weapon] = t;
        if (pPlayer->curWeapon)
        {
            pPlayer->lastWeapon = pPlayer->curWeapon;
            WeaponLower(pPlayer);
            pPlayer->nextWeapon = weapon;
            return;
        }
        pPlayer->input.newWeapon = weapon;
    }
    if (pPlayer->input.newWeapon)
    {
        if (pPlayer->isUnderwater && BannedUnderwater(pPlayer->input.newWeapon) && !checkLitSprayOrTNT(pPlayer) && !VanillaMode() &&
            (oldKeyFlags.nextWeapon || oldKeyFlags.prevWeapon))
        {
            pPlayer->input.newWeapon = nextSelectableWeapon(pPlayer, pPlayer->input.newWeapon, oldKeyFlags.nextWeapon != 0);
            if (!BannedUnderwater(pPlayer->input.newWeapon))
                pPlayer->weaponMode[pPlayer->input.newWeapon] = 0;
        }
        if (bTNTRemoteProxyCycling && pPlayer->input.newWeapon == kWeaponTNT)
            pPlayer->input.newWeapon = cycleExplosives(pPlayer);
        else if ((pPlayer->input.newWeapon == kWeaponSprayCan) && !VanillaMode())
        {
            if ((pPlayer->curWeapon == kWeaponSprayCan) && (pPlayer->weaponState == 2)) // fix spray can state glitch when switching from spray to tnt and back quickly
            {
                pPlayer->weaponState = 1;
                pPlayer->input.newWeapon = kWeaponNone;
                return;
            }
        }
        if (pPlayer->pXSprite->health == 0 || pPlayer->hasWeapon[pPlayer->input.newWeapon] == 0)
        {
            pPlayer->input.newWeapon = kWeaponNone;
            return;
        }
        if (pPlayer->isUnderwater && BannedUnderwater(pPlayer->input.newWeapon) && !checkLitSprayOrTNT(pPlayer))
        {
            pPlayer->input.newWeapon = kWeaponNone;
            return;
        }
        int nWeapon = pPlayer->input.newWeapon;
        int v4c = weaponModes[nWeapon].at0;
        if (!pPlayer->curWeapon)
        {
            int nAmmoType = weaponModes[nWeapon].at4;
            if (v4c > 1)
            {
                if (CheckAmmo(pPlayer, nAmmoType, 1) || nAmmoType == 11)
                    WeaponRaise(pPlayer);
                pPlayer->input.newWeapon = kWeaponNone;
            }
            else
            {
                if (CheckWeaponAmmo(pPlayer, nWeapon, nAmmoType, 1))
                    WeaponRaise(pPlayer);
                else
                {
                    pPlayer->weaponState = 0;
                    int t;
                    char weapon = WeaponFindLoaded(pPlayer, &t);
                    pPlayer->weaponMode[weapon] = t;
                    if (pPlayer->curWeapon)
                    {
                        WeaponLower(pPlayer);
                        pPlayer->nextWeapon = weapon;
                        return;
                    }
                    pPlayer->input.newWeapon = weapon;
                }
            }
            return;
        }
        if (nWeapon == pPlayer->curWeapon && v4c <= 1)
        {
            pPlayer->input.newWeapon = kWeaponNone;
            return;
        }
        int i = 0;
        if (nWeapon == pPlayer->curWeapon)
            i = 1;
        for (; i <= v4c; i++)
        {
            int v6c = (pPlayer->weaponMode[nWeapon]+i)%v4c;
            if (CheckWeaponAmmo(pPlayer, nWeapon, weaponModes[nWeapon].at4, 1))
            {
                if (!bAlreadySetLastWeapon) // set new weapon to last weapon slot
                    pPlayer->lastWeapon = pPlayer->curWeapon;
                WeaponLower(pPlayer);
                pPlayer->weaponMode[nWeapon] = v6c;
                return;
            }
        }
        pPlayer->input.newWeapon = kWeaponNone;
        return;
    }
    if (pPlayer->curWeapon && !CheckAmmo(pPlayer, pPlayer->weaponAmmo, 1) && pPlayer->weaponAmmo != 11)
    {
        pPlayer->weaponState = -1;
        return;
    }
    if (bShoot)
    {
        switch (pPlayer->curWeapon)
        {
        case kWeaponPitchfork:
            StartQAV(pPlayer, 2, nClientFirePitchfork, 0);
            return;
        case kWeaponSprayCan:
            switch (pPlayer->weaponState)
            {
            case 3:
                pPlayer->weaponState = 4;
                StartQAV(pPlayer, 10, nClientFireSpray, 1);
                return;
            }
            break;
        case kWeaponTNT:
            switch (pPlayer->weaponState)
            {
            case 3:
                pPlayer->weaponState = 6;
                pPlayer->fuseTime = -1;
                pPlayer->throwTime = (int)gFrameClock;
                StartQAV(pPlayer, 21, nClientExplodeBundle, 0);
                return;
            }
            break;
        case kWeaponProxyTNT:
            switch (pPlayer->weaponState)
            {
            case 7:
                pPlayer->weaponQav = 27;
                pPlayer->weaponState = 9;
                pPlayer->throwTime = (int)gFrameClock;
                return;
            }
            break;
        case kWeaponRemoteTNT:
            switch (pPlayer->weaponState)
            {
            case 10:
                pPlayer->weaponQav = 36;
                pPlayer->weaponState = 13;
                pPlayer->throwTime = (int)gFrameClock;
                return;
            case 11:
                pPlayer->weaponState = 12;
                StartQAV(pPlayer, 40, nClientFireRemote, 0);
                return;
            }
            break;
        case kWeaponShotgun:
            switch (pPlayer->weaponState)
            {
            case 7:
                pPlayer->weaponState = 6;
                StartQAV(pPlayer, 61, nClientFireShotgun, 0);
                return;
            case 3:
                pPlayer->weaponState = 2;
                StartQAV(pPlayer, 54, nClientFireShotgun, 0);
                return;
            case 2:
                pPlayer->weaponState = 1;
                StartQAV(pPlayer, 55, nClientFireShotgun, 0);
                return;
            }
            break;
        case kWeaponTommy:
            if (powerupCheck(pPlayer, kPwUpTwoGuns) && checkAmmo2(pPlayer, 3, 2))
                StartQAV(pPlayer, 71, nClientFireTommy, 1);
            else
                StartQAV(pPlayer, 66, nClientFireTommy, 1);
            return;
        case kWeaponFlare:
            if (powerupCheck(pPlayer, kPwUpTwoGuns) && checkAmmo2(pPlayer, 1, 2))
                StartQAV(pPlayer, 48, nClientFireFlare, 0);
            else
                StartQAV(pPlayer, 43, nClientFireFlare, 0);
            return;
        case kWeaponVoodoo:
        {
            static int nChance[] = { 0xa000, 0xc000, 0xe000, 0x10000 };
            int nRand = wrand()*2;
            int i;
            for (i = 0; nChance[i] < nRand; i++)
            {
            }
            pPlayer->voodooTarget = pPlayer->aimTarget;
            if (pPlayer->voodooTarget == -1 || sprite[pPlayer->voodooTarget].statnum != kStatDude)
                i = 4;
            StartQAV(pPlayer,103+i, nClientFireVoodoo, 0);
            return;
        }
        case kWeaponTesla:
            switch (pPlayer->weaponState)
            {
            case 2:
                pPlayer->weaponState = 4;
                if (checkAmmo2(pPlayer, 7, 10) && powerupCheck(pPlayer, kPwUpTwoGuns))
                    StartQAV(pPlayer, 84, nClientFireTesla, 0);
                else
                    StartQAV(pPlayer, 77, nClientFireTesla, 0);
                return;
            case 5:
                if (checkAmmo2(pPlayer, 7, 10) && powerupCheck(pPlayer, kPwUpTwoGuns))
                    StartQAV(pPlayer, 84, nClientFireTesla, 0);
                else
                    StartQAV(pPlayer, 77, nClientFireTesla, 0);
                return;
            }
            break;
        case kWeaponNapalm:
            if (powerupCheck(pPlayer, kPwUpTwoGuns) && (VanillaMode() || (gInfiniteAmmo || CheckAmmo(pPlayer, 4, 2))))
                StartQAV(pPlayer, 122, nClientFireNapalm, 0);
            else
                StartQAV(pPlayer, 91, nClientFireNapalm, 0);
            return;
        case kWeaponLifeLeech:
            playWeaponSound(pPlayer, kLeechBlast);
            StartQAV(pPlayer, 116, nClientFireLifeLeech, 0);
            return;
        case kWeaponBeast:
            StartQAV(pPlayer, 95+Random(4), nClientFireBeast, 0);
            return;
        }
    }
    if (bShoot2)
    {
        switch (pPlayer->curWeapon)
        {
        case kWeaponPitchfork:
            StartQAV(pPlayer, 2, nClientFirePitchfork, 0);
            return;
        case kWeaponSprayCan:
            switch (pPlayer->weaponState)
            {
            case 3:
                pPlayer->weaponState = 5;
                StartQAV(pPlayer, 12, nClientExplodeCan, 0);
                return;
            }
            break;
        case kWeaponTNT:
            switch (pPlayer->weaponState)
            {
            case 3:
                pPlayer->weaponState = 4;
                StartQAV(pPlayer, 21, nClientExplodeBundle, 0);
                return;
            case 7:
                pPlayer->weaponState = 8;
                StartQAV(pPlayer, 28, nClientDropProx, 0);
                return;
            case 10:
                pPlayer->weaponState = 11;
                StartQAV(pPlayer, 38, nClientDropRemote, 0);
                return;
            case 11:
                if (pPlayer->ammoCount[11] > 0)
                {
                    pPlayer->weaponState = 10;
                    StartQAV(pPlayer, 30, -1, 0);
                }
                return;
            }
            break;
        case kWeaponProxyTNT:
            switch (pPlayer->weaponState)
            {
            case 7:
                pPlayer->weaponState = 8;
                StartQAV(pPlayer, 28, nClientDropProx, 0);
                return;
            }
            break;
        case kWeaponRemoteTNT:
            switch (pPlayer->weaponState)
            {
            case 10:
                pPlayer->weaponState = 11;
                StartQAV(pPlayer, 38, nClientDropRemote, 0);
                return;
            case 11:
                if (pPlayer->ammoCount[11] > 0)
                {
                    pPlayer->weaponState = 10;
                    StartQAV(pPlayer, 30, -1, 0);
                }
                return;
            }
            break;
        case kWeaponShotgun:
            switch (pPlayer->weaponState)
            {
            case 7:
                pPlayer->weaponState = 6;
                StartQAV(pPlayer, 62, nClientFireShotgun, 0);
                return;
            case 3:
                pPlayer->weaponState = 1;
                StartQAV(pPlayer, 56, nClientFireShotgun, 0);
                return;
            case 2:
                pPlayer->weaponState = 1;
                StartQAV(pPlayer, 55, nClientFireShotgun, 0);
                return;
            }
            break;
        case kWeaponTommy:
            if (powerupCheck(pPlayer, kPwUpTwoGuns) && checkAmmo2(pPlayer, 3, 2))
                StartQAV(pPlayer, 73, nClientAltFireSpread2, 0);
            else
                StartQAV(pPlayer, 67, nClientAltFireSpread2, 0);
            return;
        case kWeaponVoodoo:
            playWeaponSound(pPlayer, kVoodooAltSound);
            StartQAV(pPlayer, 110, nClientAltFireVoodoo, 0);
            return;
#if 0
        case kWeaponFlare:
            if (powerupCheck(pPlayer, kPwUpTwoGuns) && checkAmmo2(pPlayer, 1, 2))
                StartQAV(pPlayer, 48, nClientFireFlare, 0);
            else
                StartQAV(pPlayer, 43, nClientFireFlare, 0);
            return;
#endif
        case kWeaponTesla:
            if (checkAmmo2(pPlayer, 7, 35))
            {
                if (checkAmmo2(pPlayer, 7, 70) && powerupCheck(pPlayer, kPwUpTwoGuns))
                    StartQAV(pPlayer, 85, nClientFireTesla, 0);
                else
                    StartQAV(pPlayer, 78, nClientFireTesla, 0);
            }
            else
            {
                if (checkAmmo2(pPlayer, 7, 10) && powerupCheck(pPlayer, kPwUpTwoGuns))
                    StartQAV(pPlayer, 84, nClientFireTesla, 0);
                else
                    StartQAV(pPlayer, 77, nClientFireTesla, 0);
            }
            return;
        case kWeaponNapalm:
            if (powerupCheck(pPlayer, kPwUpTwoGuns))
                // by NoOne: allow napalm launcher alt fire act like in v1.0x versions
                if (gGameOptions.weaponsV10x && !VanillaMode()) StartQAV(pPlayer, 123, nClientFireNapalm2, 0);
                else StartQAV(pPlayer, 122, nClientAltFireNapalm, 0);
            else
                StartQAV(pPlayer, 91, (gGameOptions.weaponsV10x && !VanillaMode()) ? nClientFireNapalm : nClientAltFireNapalm, 0);
            return;
        case kWeaponFlare:
            if (CheckAmmo(pPlayer, 1, 8))
            {
                if (powerupCheck(pPlayer, kPwUpTwoGuns) && checkAmmo2(pPlayer, 1, 16))
                    StartQAV(pPlayer, 48, nClientAltFireFlare, 0);
                else
                    StartQAV(pPlayer, 43, nClientAltFireFlare, 0);
            }
            else
            {
                if (powerupCheck(pPlayer, kPwUpTwoGuns) && checkAmmo2(pPlayer, 1, 2))
                    StartQAV(pPlayer, 48, nClientFireFlare, 0);
                else
                    StartQAV(pPlayer, 43, nClientFireFlare, 0);
            }
            return;
        case kWeaponLifeLeech:
            if (gGameOptions.nGameType <= kGameTypeCoop && !checkAmmo2(pPlayer, 8, 1) && pPlayer->pXSprite->health < (25 << 4))
            {
                playWeaponSound(pPlayer, kLeechBlast);
                StartQAV(pPlayer, 116, nClientFireLifeLeech, 0);
            }
            else
            {
                StartQAV(pPlayer, 119, -1, 0);
                AltFireLifeLeech(1, pPlayer);
                pPlayer->weaponState = -1;
            }
            return;
        }
    }
    WeaponUpdateState(pPlayer);
}

void teslaHit(spritetype *pMissile, int a2)
{
    char sectmap[bitmap_size(kMaxSectors)];
    int x = pMissile->x;
    int y = pMissile->y;
    int z = pMissile->z;
    int nDist = 300;
    int nSector = pMissile->sectnum;
    int nOwner = actSpriteOwnerToSpriteId(pMissile);
    gAffectedSectors[0] = -1;
    gAffectedXWalls[0] = -1;
    const bool bAccurateCheck = spriRangeIsFine(nOwner) && !VanillaMode() && IsDudeSprite(&sprite[nOwner]); // use new sector checking logic
    GetClosestSpriteSectors(nSector, x, y, nDist, gAffectedSectors, sectmap, gAffectedXWalls, bAccurateCheck);
    char v4 = 1;
    int v24 = -1;
    actHitcodeToData(a2, &gHitInfo, &v24, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL);
    if (a2 == 3 && v24 >= 0 && sprite[v24].statnum == kStatDude)
        v4 = 0;
    for (int nSprite = headspritestat[kStatDude]; nSprite >= 0; nSprite = nextspritestat[nSprite])
    {
        if (nSprite != nOwner || v4)
        {
            spritetype *pSprite = &sprite[nSprite];
            if (pSprite->flags&32)
                continue;
            if (TestBitString(sectmap, pSprite->sectnum) && CheckProximity(pSprite, x, y, z, nSector, nDist))
            {
                int dx = pMissile->x-pSprite->x;
                int dy = pMissile->y-pSprite->y;
                int nDamage = (nDist-(ksqrt(dx*dx+dy*dy)>>4)+20)>>1;
                if (nDamage < 0)
                    nDamage = 10;
                if (nSprite == nOwner)
                    nDamage /= 2;
                actDamageSprite(nOwner, pSprite, kDamageTesla, nDamage<<4);
            }
        }
    }
    for (int nSprite = headspritestat[kStatThing]; nSprite >= 0; nSprite = nextspritestat[nSprite])
    {
        spritetype *pSprite = &sprite[nSprite];
        if (pSprite->flags&32)
            continue;
        if (TestBitString(sectmap, pSprite->sectnum) && CheckProximity(pSprite, x, y, z, nSector, nDist))
        {
            XSPRITE *pXSprite = &xsprite[pSprite->extra];
            if (!pXSprite->locked)
            {
                int dx = pMissile->x-pSprite->x;
                int dy = pMissile->y-pSprite->y;
                int nDamage = nDist-(ksqrt(dx*dx+dy*dy)>>4)+20;
                if (nDamage < 0)
                    nDamage = 20;
                actDamageSprite(nOwner, pSprite, kDamageTesla, nDamage<<4);
            }
        }
    }
}

class WeaponLoadSave : public LoadSave
{
public:
    virtual void Load();
    virtual void Save();
};

void WeaponLoadSave::Load()
{
}

void WeaponLoadSave::Save()
{
}

static WeaponLoadSave *myLoadSave;

void WeaponLoadSaveConstruct(void)
{
    myLoadSave = new WeaponLoadSave();
}

