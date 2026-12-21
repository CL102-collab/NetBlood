// SPDX-License-Identifier: GPL-2.0-or-later
#include "duke3d.h"
#include "gameexec.h"
#include "rnet.h"
#include "rnet_prediction.h"
#include "rnet_rules.h"
#include "../../blood/src/netprotocol.h"

namespace rnet
{
namespace
{
double localCommandTime = -1;
constexpr double AutomapCorrectionMs = 3 * 1000.0 / TickRate;
AutomapView automapCorrection{};
double automapCorrectionTime = 0;

int predictionFraction(double now)
{
    if (localCommandTime < 0) return 65536;
    double const elapsed = (now - localCommandTime) * TickRate / 1000.0;
    return int(clamp(elapsed, 0.0, 1.0) * 65536);
}

fix16_t angleDelta(fix16_t from, fix16_t to)
{
    return ((to + F16(1024) - from) & 0x7ffffff) - F16(1024);
}

AutomapView rawAutomapView(double now)
{
    int const ratio = predictionFraction(now);
    return { { omypos.x + mulscale16(mypos.x - omypos.x, ratio),
               omypos.y + mulscale16(mypos.y - omypos.y, ratio) },
             omyang + mulscale16(angleDelta(omyang, myang), ratio) };
}

struct WeaponPrediction
{
    DukePlayer_t state{};
    uint32_t replayAfter = 0;
    bool skipOldReplay = false;
    bool hasSnapshot = false;
    bool awaitingSelection = false;
    bool projected = false;
} weaponPrediction;

struct PredictedProjectile
{
    uspritetype shot;
    vec3_t previous;
    uint32_t sequence;
    int16_t previousSector;
    bool stopping = false;
    bool stopped = false;
};

std::vector<PredictedProjectile> projectiles;
std::vector<int16_t> observedProjectiles;

struct ProjectileCorrection
{
    int16_t index;
    int16_t tile;
    vec3_t offset;
    vec3_t lastPosition;
    double start;
};

std::vector<ProjectileCorrection> projectileCorrections;
constexpr double ProjectileCorrectionMs = 3 * 1000.0 / TickRate;

uspritetype projectilePose(PredictedProjectile const& prediction, int ratio)
{
    auto shot = prediction.shot;
    shot.x = prediction.previous.x + mulscale16(shot.x - prediction.previous.x, ratio);
    shot.y = prediction.previous.y + mulscale16(shot.y - prediction.previous.y, ratio);
    shot.z = prediction.previous.z + mulscale16(shot.z - prediction.previous.z, ratio);
    if (ratio < 65536)
        shot.sectnum = prediction.previousSector;
    return shot;
}

bool wasLocalProjectile(int i, int playerSprite)
{
    auto const& s = sprite[i];
    if (s.owner != playerSprite)
        return false;
    if (s.statnum == STAT_ACTOR)
        return s.picnum == HEAVYHBOMB;
    return s.statnum == STAT_PROJECTILE && (s.picnum == RPG || s.picnum == FREEZEBLAST || s.picnum == SHRINKSPARK);
}

void reconcileProjectiles(int playerSprite, uint32_t acknowledgedInput)
{
    double const now = timerGetFractionalTicks();
    projectileCorrections.erase(std::remove_if(projectileCorrections.begin(), projectileCorrections.end(),
        [playerSprite, now](auto& correction) {
            auto const& s = sprite[correction.index];
            if (now - correction.start >= ProjectileCorrectionMs || s.picnum != correction.tile ||
                !wasLocalProjectile(correction.index, playerSprite) || ldist(&s, &correction.lastPosition) > 4096 ||
                klabs(s.z - correction.lastPosition.z) > (64 << 8))
                return true;
            correction.lastPosition = s.xyz;
            return false;
        }), projectileCorrections.end());

    std::vector<int16_t> current;
    for (int stat : { STAT_PROJECTILE, STAT_ACTOR })
        for (int i = headspritestat[stat]; i >= 0; i = nextspritestat[i])
            if (wasLocalProjectile(i, playerSprite))
                current.push_back(i);

    auto const acknowledged = [acknowledgedInput](auto const& shot) {
        return !netwire::newer(shot.sequence, acknowledgedInput);
    };
    int const ratio = predictionFraction(now);
    for (auto const& prediction : projectiles)
    {
        if (!acknowledged(prediction) || prediction.stopped || prediction.stopping)
            continue;
        auto const pose = projectilePose(prediction, ratio);
        // Acknowledge every speculative shot. Smooth only if there is exactly
        // one acknowledged shot and one new server sprite of this type nearby.
        if (std::count_if(projectiles.begin(), projectiles.end(), [&](auto const& other) {
            return other.shot.picnum == pose.picnum && acknowledged(other);
        }) != 1)
            continue;

        int16_t match = -1;
        for (int16_t i : current)
        {
            auto const& s = sprite[i];
            if (s.picnum != pose.picnum || s.xrepeat != pose.xrepeat || s.sectnum != pose.sectnum ||
                std::find(observedProjectiles.begin(), observedProjectiles.end(), i) != observedProjectiles.end())
                continue;
            if (match >= 0)
            {
                match = -1;
                break;
            }
            match = i;
        }
        if (match < 0)
            continue;
        auto const origin = sprite[match].xyz;
        if (ldist(&origin, &pose) > 2048 || klabs(origin.z - pose.z) > (16 << 8) ||
            !cansee(origin.x, origin.y, origin.z, pose.sectnum, pose.x, pose.y, pose.z, pose.sectnum))
            continue;

        projectileCorrections.push_back({ match, pose.picnum,
            { pose.x - origin.x, pose.y - origin.y, pose.z - origin.z }, origin, now });
    }
    observedProjectiles = std::move(current);
    projectiles.clear();
}

void advanceProjectile(PredictedProjectile& prediction)
{
    if (prediction.stopping)
        prediction.stopped = true;
    if (prediction.stopped)
        return;

    auto& shot = prediction.shot;
    prediction.previous = shot.xyz;
    prediction.previousSector = shot.sectnum;
    bool const bomb = shot.picnum == HEAVYHBOMB;
    bool const underwater = sector[shot.sectnum].lotag == ST_2_UNDERWATER;
    int32_t ceiling, floor;
    getzsofslope(shot.sectnum, shot.x, shot.y, &ceiling, &floor);
    if (bomb)
    {
        int gravity = underwater || G_CheckForSpaceCeiling(shot.sectnum) ? g_spriteGravity / 6 : g_spriteGravity;
        if (G_CheckForSpaceFloor(shot.sectnum))
            gravity = 0;
        if (shot.z < floor - ZOFFSET)
        {
            shot.zvel = underwater && shot.zvel > 3122 ? 3144 : min(6144, int(shot.zvel) + gravity);
            shot.z += shot.zvel;
        }
        if (shot.z >= floor - ZOFFSET)
        {
            shot.z = floor - ZOFFSET;
            shot.zvel = 0;
        }
        if (shot.z >= floor - ZOFFSET && shot.yvel < 3 && sector[shot.sectnum].lotag != ST_1_ABOVE_WATER)
        {
            shot.zvel = -((4 - shot.yvel) << 8);
            if (underwater)
                shot.zvel >>= 2;
            ++shot.yvel;
        }
        if (shot.z < ceiling && !underwater)
        {
            shot.z = ceiling + (3 << 8);
            shot.zvel = 0;
        }
    }

    int const speed = shot.picnum == RPG && underwater ? shot.xvel >> 1 : shot.xvel;
    int const zvel = shot.picnum == RPG && underwater ? shot.zvel >> 1 : shot.zvel;
    int const dx = (speed * sintable[(shot.ang + 512) & 2047]) >> 14;
    int const dy = (speed * sintable[shot.ang & 2047]) >> 14;
    vec3_t pos{ shot.x, shot.y, shot.z - 2 * shot.yrepeat * tilesiz[shot.picnum].y };
    auto& owner = sprite[shot.owner];
    uint16_t const ownerFlags = owner.cstat;
    owner.cstat &= ~(CSTAT_SPRITE_BLOCK | CSTAT_SPRITE_BLOCK_HITSCAN);
    int16_t sec = shot.sectnum;
    int const hit = clipmove(&pos, &sec, dx * 8192, dy * 8192, bomb ? shot.clipdist << 2 : 8,
                             ZOFFSET6, ZOFFSET6, bomb ? CLIPMASK0 : CLIPMASK1);
    owner.cstat = ownerFlags;
    if (unsigned(sec) >= unsigned(numsectors))
    {
        prediction.stopping = true;
        return;
    }

    shot.x = pos.x;
    shot.y = pos.y;
    shot.sectnum = sec;
    getzsofslope(sec, pos.x, pos.y, &ceiling, &floor);
    int32_t const nextZ = shot.z + (zvel >> 1);
    shot.z = clamp(nextZ, ceiling + 1, floor);
    if (bomb)
    {
        shot.xvel = max(0, shot.xvel - (underwater ? 15 : 5));
        if (shot.xvel & 8)
            shot.cstat ^= 4;
        if ((hit & 49152) == 32768)
        {
            int const wallNum = hit & (MAXWALLS - 1);
            auto const& from = wall[wallNum];
            auto const& to = wall[from.point2];
            shot.ang = (2 * getangle(to.x - from.x, to.y - from.y) - shot.ang) & 2047;
            shot.xvel >>= 1;
        }
    }
    else
    {
        prediction.stopping = hit != 0 || shot.z != nextZ;
    }
}

bool canPredictWeapon(int player)
{
    if (!DUKE || RR || NAM_WW2GI || REALITY || DEER || !canPredictMovement(player) ||
        !playing(player) || rules::cinematicPlaying() || ud.pause_on ||
        VM_HaveEvent(EVENT_FIRE) || VM_HaveEvent(EVENT_CHANGEWEAPON) || VM_HaveEvent(EVENT_QUICKKICK))
        return false;

    auto const& p = *g_player[player].ps;
    return (p.gm & MODE_GAME) && !(p.gm & (MODE_MENU | MODE_TYPE | MODE_SENDTOWHOM)) &&
        !p.dead_flag && sprite[p.i].extra > 0;
}
}

bool canPredictMovement(int player)
{
    if (!client() || !inGame() || rules::frozen() || player != myconnectindex ||
        unsigned(player) >= MAXPLAYERS || !g_player[player].ps || rules::downed(player) || rules::spectating(player))
        return false;

    auto const& p = *g_player[player].ps;
    return unsigned(p.i) < MAXSPRITES && sprite[p.i].statnum < MAXSTATUS &&
        unsigned(p.cursectnum) < unsigned(numsectors) && p.newowner < 0;
}

int predictionInterpolationFraction()
{
    return predictionFraction(timerGetFractionalTicks());
}

AutomapView predictedAutomapView(double now)
{
    auto view = rawAutomapView(now);
    int const remaining = int(65536 * clamp(1.0 - (now - automapCorrectionTime) / AutomapCorrectionMs, 0.0, 1.0));
    view.position.x += mulscale16(automapCorrection.position.x, remaining);
    view.position.y += mulscale16(automapCorrection.position.y, remaining);
    view.angle += mulscale16(automapCorrection.angle, remaining);
    return view;
}

void reconcileAutomapView(AutomapView const& previous, double now)
{
    // A noncontinuous prediction reset clears the correction and the input clock.
    if (localCommandTime < 0) return;
    auto const current = rawAutomapView(now);
    automapCorrection = { { previous.position.x - current.position.x, previous.position.y - current.position.y },
                          angleDelta(current.angle, previous.angle) };
    automapCorrectionTime = now;
}

void resetPrediction(bool preserveInterpolation)
{
    if (unsigned(myconnectindex) >= MAXPLAYERS || !g_player[myconnectindex].ps) return;
    auto const& p = *g_player[myconnectindex].ps;
    mypos = p.pos; myvel = p.vel;
    myang = p.q16ang; myhoriz = p.q16horiz; myhorizoff = p.q16horizoff; mycursectnum = p.cursectnum;
    myjumpingcounter = p.jumping_counter; myjumpingtoggle = p.jumping_toggle;
    myonground = p.on_ground; myhardlanding = p.hard_landing; myreturntocenter = p.return_to_center;
    my_moto_speed = p.moto_speed; my_not_on_water = p.not_on_water; my_moto_on_ground = p.moto_on_ground;
    my_moto_do_bump = p.moto_do_bump; my_moto_bump_fast = p.moto_bump_fast;
    my_moto_on_oil = p.moto_on_oil; my_moto_on_mud = p.moto_on_mud;
    my_moto_bump = p.moto_bump; my_moto_bump_target = p.moto_bump_target; my_moto_turb = p.moto_turb;
    my_stairs = p.stairs;

    // A snapshot can acknowledge all pending commands partway through the
    // current interval. Keep its old endpoint until the next movement step.
    if (!preserveInterpolation)
    {
        omypos = mypos; omyang = myang; omyhoriz = myhoriz; omyhorizoff = myhorizoff;
        localCommandTime = -1;
        automapCorrection = {};
    }
}

void predict(const input_t& input, bool replay)
{
    if (!canPredictMovement(myconnectindex)) return;

    // The legacy predictor reads its sector before testing it, so repair an
    // unsuccessful preceding collision query before entering it again.
    if (mycursectnum < 0 || mycursectnum >= numsectors) resetPrediction();
    if (mycursectnum < 0 || mycursectnum >= numsectors) return;

    int const oldIndex = predictfifoplc;
    int const ring = oldIndex & (MOVEFIFOSIZ-1);
    input_t const saved = inputfifo[ring][myconnectindex];
    inputfifo[ring][myconnectindex] = input;
    // Net_DoPrediction changes only my* movement/view fields and its history;
    // its temporary sprite collision-mask change is restored before return.
    // In particular this does not execute P_ProcessInput, CON, or G_MoveWorld.
    Net_DoPrediction();
    inputfifo[ring][myconnectindex] = saved;
    predictfifoplc = oldIndex;
    if (!replay)
    {
        localCommandTime = timerGetFractionalTicks();
        ototalclock = totalclock;
    }
}

void clearWeaponPrediction()
{
    weaponPrediction = {};
    projectiles.clear();
    observedProjectiles.clear();
    projectileCorrections.clear();
}

void suspendWeaponProjection()
{
    weaponPrediction.projected = false;
    projectiles.clear();
}

void resetWeaponPrediction(uint32_t lastInput, uint32_t acknowledgedInput)
{
    if (!canPredictWeapon(myconnectindex))
    {
        clearWeaponPrediction();
        return;
    }

    auto const& player = *g_player[myconnectindex].ps;
    // The snapshot includes the results of acknowledged input. Rebuild only
    // flights launched during replay of the commands still in flight.
    reconcileProjectiles(player.i, acknowledgedInput);
    // Inputs already in flight at a new life or after a passive view belong
    // to the old presentation. Resume from the authoritative weapon state.
    if (!weaponPrediction.hasSnapshot || weaponPrediction.state.i != player.i)
    {
        weaponPrediction.replayAfter = lastInput;
        weaponPrediction.skipOldReplay = true;
    }
    if (weaponPrediction.skipOldReplay && !netwire::newer(weaponPrediction.replayAfter, acknowledgedInput))
        weaponPrediction.skipOldReplay = false;

    weaponPrediction.state = player;
    weaponPrediction.hasSnapshot = true;
    weaponPrediction.awaitingSelection = false;
    weaponPrediction.projected = false;
}

void predictWeapon(const input_t& input, uint32_t sequence, bool replay)
{
    if (!canPredictWeapon(myconnectindex))
    {
        clearWeaponPrediction();
        return;
    }
    for (auto& projectile : projectiles)
        advanceProjectile(projectile);
    if (input.bits & ((15u << SK_WEAPON_BITS) | BIT(SK_HOLSTER)))
    {
        weaponPrediction.awaitingSelection = true;
        weaponPrediction.projected = false;
    }
    if (!weaponPrediction.hasSnapshot || weaponPrediction.awaitingSelection ||
        (replay && weaponPrediction.skipOldReplay && !netwire::newer(sequence, weaponPrediction.replayAfter)))
        return;

    auto& state = weaponPrediction.state;
    if (unsigned(mycursectnum) < unsigned(numsectors))
    {
        state.opos.z = state.pos.z;
        state.pos = mypos;
        state.q16ang = myang;
        state.q16horiz = myhoriz;
        state.q16horizoff = myhorizoff;
        state.cursectnum = mycursectnum;
        state.on_ground = myonground;
    }
    P_PredictWeapon(myconnectindex, state, input.bits, sequence, replay);
    weaponPrediction.projected = true;
}

const DukePlayer_t* predictedWeaponPlayer(int player)
{
    if (!weaponPrediction.projected || !canPredictWeapon(player))
        return nullptr;

    auto const& predicted = weaponPrediction.state;
    auto const& authoritative = *g_player[player].ps;
    // Let snapshot interpolation finish ordinary switches. A predicted idle
    // frame can also be newer than an authoritative frame still firing.
    bool const animated = predicted.kickback_pic || authoritative.kickback_pic ||
                          predicted.quick_kick != authoritative.quick_kick ||
                          predicted.last_quick_kick != authoritative.last_quick_kick;
    bool const changedWeapon = predicted.curr_weapon != authoritative.curr_weapon ||
                               predicted.holster_weapon != authoritative.holster_weapon;
    return animated || changedWeapon ? &predicted : nullptr;
}

void predictProjectile(uspritetype const& shot, uint32_t sequence)
{
    if (unsigned(shot.sectnum) >= unsigned(numsectors))
        return;

    projectiles.push_back({ shot, shot.xyz, sequence, shot.sectnum });
    advanceProjectile(projectiles.back());
}

void correctProjectileSprite(tspritetype& shot)
{
    for (auto const& correction : projectileCorrections)
    {
        if (correction.index != shot.owner || unsigned(shot.sectnum) >= unsigned(numsectors))
            continue;
        double const elapsed = timerGetFractionalTicks() - correction.start;
        int const ratio = int(65536 * clamp(1.0 - elapsed / ProjectileCorrectionMs, 0.0, 1.0));
        if (ratio == 0)
            break;
        vec3_t const origin = shot.xyz;
        vec3_t const pos{ origin.x + mulscale16(correction.offset.x, ratio),
                          origin.y + mulscale16(correction.offset.y, ratio),
                          origin.z + mulscale16(correction.offset.z, ratio) };
        if (inside(pos.x, pos.y, shot.sectnum) == 1 &&
            pos.z > getceilzofslope(shot.sectnum, pos.x, pos.y) && pos.z <= getflorzofslope(shot.sectnum, pos.x, pos.y))
            shot.xyz = pos;
        break;
    }
}

ProjectileRenderScope::ProjectileRenderScope(int player)
{
    if (projectiles.empty() || !canPredictWeapon(player))
        return;

    int const ratio = predictionInterpolationFraction();
    int16_t freeSprite = headspritestat[MAXSTATUS];
    for (auto const& prediction : projectiles)
    {
        if (freeSprite < 0)
            break;
        if (prediction.stopped || (prediction.stopping && ratio == 65536))
            continue;

        auto shot = projectilePose(prediction, ratio);
        updatesectorz(shot.x, shot.y, shot.z, &shot.sectnum);
        if (unsigned(shot.sectnum) >= unsigned(numsectors))
            continue;

        int16_t const index = freeSprite;
        freeSprite = nextspritestat[index];
        auto const& original = reinterpret_cast<uspritetype const&>(sprite[index]);
        temporary.push_back({ index, prevspritesect[index], nextspritesect[index], original,
                              actor[index], spriteext[index], spritesmooth[index] });

        // The renderer discovers sprites through sector lists. Borrow a free
        // slot for this draw without touching the allocator or status lists.
        Bmemcpy(&sprite[index], &shot, sizeof(shot));
#ifdef USE_STRUCT_TRACKERS
        ++spritechanged[index];
#endif
        actor[index] = {};
        actor[index].bpos = shot.xyz;
        actor[index].picnum = APLAYER;
        actor[index].owner = shot.owner;
#ifdef POLYMER
        actor[index].lightId = -1;
#endif
        spriteext[index] = {};
        spritesmooth[index] = {};
        int16_t& head = headspritesect[shot.sectnum];
        prevspritesect[index] = -1;
        nextspritesect[index] = head;
        if (head >= 0)
            prevspritesect[head] = index;
        head = index;
    }
}

ProjectileRenderScope::~ProjectileRenderScope()
{
    restore();
}

void ProjectileRenderScope::restore()
{
    for (auto it = temporary.rbegin(); it != temporary.rend(); ++it)
    {
        int const index = it->index;
        int16_t& head = headspritesect[sprite[index].sectnum];
        head = nextspritesect[index];
        if (head >= 0)
            prevspritesect[head] = -1;
        prevspritesect[index] = it->previousSectorLink;
        nextspritesect[index] = it->nextSectorLink;
        Bmemcpy(&sprite[index], &it->sprite, sizeof(it->sprite));
#ifdef USE_STRUCT_TRACKERS
        ++spritechanged[index];
#endif
        actor[index] = it->actor;
        spriteext[index] = it->extension;
        spritesmooth[index] = it->smoothing;
    }
    temporary.clear();
}
} // namespace rnet
