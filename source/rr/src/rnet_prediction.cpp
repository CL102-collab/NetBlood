// SPDX-License-Identifier: GPL-2.0-or-later
#include "duke3d.h"
#include "gameexec.h"
#include "rnet.h"
#include "rnet_prediction.h"
#include "rnet_projectile_motion.h"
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
    vec3_t correction{};
    bool stopping = false;
    bool stopped = false;
};

std::vector<PredictedProjectile> projectiles;

struct PreviewSample
{
    uint32_t sequence;
    uspritetype shot;
    bool matched = false;
};

struct SnapshotProjectile
{
    int16_t index, tile, owner, status, sector;
    uint8_t lastTransport;
    ProjectileFlight flight;
    vec3_t displayed;
};

std::vector<PreviewSample> previousPreviews;
std::vector<SnapshotProjectile> flights, nextFlights;
int16_t flightIndex[MAXSPRITES];
double projectileSnapshotTime = 0;
double projectileFrameTime = -1;
double projectileHorizonTicks = ProjectileExtrapolationTicks;
constexpr double ProjectileTickMs = 1000.0 / TickRate;

bool dukeProjectilePresentation()
{
    return DUKE && !RR && !NAM_WW2GI && !REALITY && !DEER && client();
}

uspritetype projectilePose(PredictedProjectile const& prediction, int ratio, double now)
{
    auto shot = prediction.shot;
    double const elapsed = (now - projectileSnapshotTime) / ProjectileTickMs;
    int const remaining = int(65536 * clamp(1.0 - elapsed / 3.0, 0.0, 1.0));
    shot.x = prediction.previous.x + mulscale16(shot.x - prediction.previous.x, ratio);
    shot.y = prediction.previous.y + mulscale16(shot.y - prediction.previous.y, ratio);
    shot.z = prediction.previous.z + mulscale16(shot.z - prediction.previous.z, ratio);
    shot.x += mulscale16(prediction.correction.x, remaining);
    shot.y += mulscale16(prediction.correction.y, remaining);
    shot.z += mulscale16(prediction.correction.z, remaining);
    if (ratio < 65536)
        shot.sectnum = prediction.previousSector;
    return shot;
}

bool travelingProjectile(spritetype const& s)
{
    if (s.statnum == STAT_PROJECTILE)
        return s.picnum != KNEE && s.picnum != RADIUSEXPLOSION && s.picnum != TONGUE;
    return s.statnum == STAT_ACTOR && (s.picnum == HEAVYHBOMB || s.picnum == MORTER || s.picnum == BOUNCEMINE);
}

bool nearbyProjectilePos(vec3_t a, vec3_t b, int xyLimit, int zLimit)
{
    return klabs(int64_t(a.x) - b.x) <= xyLimit && klabs(int64_t(a.y) - b.y) <= xyLimit &&
        klabs(int64_t(a.z) - b.z) <= zLimit;
}

bool projectileSector(vec3_t origin, int16_t sector, vec3_t pos, int16_t& result, int status)
{
    result = sector;
    updatesectorz(pos.x, pos.y, pos.z, &result);
    int const wallMask = CSTAT_WALL_1WAY | (status == STAT_PROJECTILE ? CSTAT_WALL_BLOCK_HITSCAN : CSTAT_WALL_BLOCK);
    return unsigned(result) < unsigned(numsectors) &&
        cansee(origin.x, origin.y, origin.z, sector, pos.x, pos.y, pos.z, result, wallMask);
}

vec3_t sampleProjectile(SnapshotProjectile const& shot, double now, int16_t& sector)
{
    vec3_t const origin = shot.flight.position;
    vec3_t const pos = shot.flight.sample((now - projectileSnapshotTime) / ProjectileTickMs, projectileHorizonTicks);
    sector = shot.sector;
    if (pos.x == origin.x && pos.y == origin.y && pos.z == origin.z)
        return origin;
    if (projectileSector(origin, shot.sector, pos, sector, shot.status))
        return pos;

    // Clamp a presentation-only continuation at the last visible point when
    // the server trajectory ends at a wall, plane or moving door.
    vec3_t visible = origin, blocked = pos;
    sector = shot.sector;
    for (int step = 0; step < 6; ++step)
    {
        vec3_t const middle{ visible.x + (blocked.x - visible.x) / 2,
                             visible.y + (blocked.y - visible.y) / 2,
                             visible.z + (blocked.z - visible.z) / 2 };
        int16_t nextSector;
        if (projectileSector(origin, shot.sector, middle, nextSector, shot.status))
        {
            visible = middle;
            sector = nextSector;
        }
        else
            blocked = middle;
    }
    return visible;
}

SnapshotProjectile const* previousFlight(int index)
{
    int const slot = flightIndex[index];
    return unsigned(slot) < flights.size() && flights[slot].index == index ? &flights[slot] : nullptr;
}

bool sameProjectile(SnapshotProjectile const& previous, spritetype const& current, actor_t const& currentActor,
                    unsigned tickSpan)
{
    if (previous.tile != current.picnum || previous.owner != current.owner || previous.status != current.statnum ||
        previous.lastTransport != currentActor.lasttransport ||
        !nearbyProjectilePos(previous.flight.position, current.xyz, min(32768u, tickSpan * 1536), tickSpan * 8192))
        return false;
    if (current.picnum == RPG || current.picnum == SHRINKSPARK)
    {
        // Duke can recycle a spent missile's slot immediately. Straight
        // missiles cannot reappear a substantial distance behind themselves.
        auto const& last = previous.flight.position;
        auto const& step = previous.flight.step;
        int64_t const advance = (int64_t(current.x) - last.x) * step.x + (int64_t(current.y) - last.y) * step.y;
        if (advance < -128 * (klabs(step.x) + klabs(step.y)))
            return false;
    }
    return true;
}

vec3_t projectileStep(spritetype const& s, actor_t const& a)
{
    // bpos is the position from the server's last simulation tick. Ignore
    // discontinuous changes, non-moving hitscan markers, and scripted jumps.
    if ((!s.xvel && !s.zvel) || !nearbyProjectilePos(s.xyz, a.bpos, 1536, 8192))
        return {};
    return { s.x - a.bpos.x, s.y - a.bpos.y, s.z - a.bpos.z };
}

PreviewSample* matchingPreview(spritetype const& current, int localSprite, vec3_t step,
                               uint32_t lastInput, uint32_t acknowledgedInput)
{
    if (current.owner != localSprite)
        return nullptr;
    auto const gap = min(lastInput - acknowledgedInput, 12u);
    PreviewSample* match = nullptr;
    int bestDistance = INT_MAX;
    for (auto& preview : previousPreviews)
    {
        auto const& s = preview.shot;
        if (preview.matched || netwire::newer(preview.sequence, acknowledgedInput) || s.picnum != current.picnum ||
            s.xrepeat != current.xrepeat || !nearbyProjectilePos(s.xyz, current.xyz, 4096, 16384))
            continue;
        vec3_t const expected{ s.x - step.x * int(gap), s.y - step.y * int(gap), s.z - step.z * int(gap) };
        int const cost = klabs(current.x - expected.x) + klabs(current.y - expected.y) +
            (klabs(current.z - expected.z) >> 4) + klabs(((s.ang - current.ang + 1024) & 2047) - 1024);
        if (cost < bestDistance)
        {
            match = &preview;
            bestDistance = cost;
        }
        else if (cost == bestDistance)
            match = nullptr;
    }
    if (!match || bestDistance > 2048)
        return nullptr;
    int16_t sector;
    if (!projectileSector(current.xyz, current.sectnum, match->shot.xyz, sector, current.statnum))
        return nullptr;
    return match;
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
    projectiles.clear();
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

void clearProjectilePresentation()
{
    flights.clear();
    nextFlights.clear();
    previousPreviews.clear();
    projectileHorizonTicks = ProjectileExtrapolationTicks;
}

void beginProjectileSnapshot(double now, bool continuous)
{
    if (!dukeProjectilePresentation())
        return;
    previousPreviews.clear();
    if (!continuous)
    {
        flights.clear();
        return;
    }

    for (auto& flight : flights)
    {
        int16_t sec;
        flight.displayed = sampleProjectile(flight, now, sec);
    }
    int const ratio = predictionFraction(now);
    for (auto const& preview : projectiles)
    {
        if (preview.stopped || (preview.stopping && ratio == 65536))
            continue;
        auto shot = projectilePose(preview, ratio, now);
        updatesectorz(shot.x, shot.y, shot.z, &shot.sectnum);
        if (unsigned(shot.sectnum) < unsigned(numsectors))
            previousPreviews.push_back({ preview.sequence, shot });
    }
}

void updateProjectileSnapshot(int localPlayer, uint32_t lastInput, uint32_t acknowledgedInput, unsigned tickSpan, double now)
{
    if (!dukeProjectilePresentation())
        return;
    nextFlights.clear();
    bool const moving = !ud.pause_on && !rules::frozen();
    int const localSprite = g_player[localPlayer].ps->i;
    for (int stat : { STAT_PROJECTILE, STAT_ACTOR })
    {
        for (int i = headspritestat[stat]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            if (!travelingProjectile(s) || unsigned(s.sectnum) >= unsigned(numsectors))
                continue;
            auto const& a = actor[i];
            // Once explosives settle, the existing moving-sector interpolation
            // keeps them attached to the floor that supports them.
            if (s.statnum == STAT_ACTOR && !s.xvel && !s.zvel && s.z >= a.floorz - ZOFFSET - 1)
                continue;
            auto const* previous = previousFlight(i);
            vec3_t const position = s.xyz;
            vec3_t displayed = position;
            vec3_t step{};
            if (moving)
            {
                step = projectileStep(s, a);
                bool const continuous = previous && sameProjectile(*previous, s, a, min(tickSpan, TickRate + 2));
                if (continuous)
                {
                    displayed = previous->displayed;
                    if (nearbyProjectilePos(previous->flight.position, position, 0, 0))
                        step = {};
                }
                else if (auto* preview = matchingPreview(s, localSprite, step, lastInput, acknowledgedInput))
                {
                    displayed = preview->shot.xyz;
                    preview->matched = true;
                }
                else if (previous)
                    step = {};
            }
            nextFlights.push_back({ int16_t(i), s.picnum, s.owner, s.statnum, s.sectnum, a.lasttransport,
                                   projectileFlight(position, step, displayed), displayed });
        }
    }
    for (auto const& old : flights)
        flightIndex[old.index] = -1;
    flights.swap(nextFlights);
    for (size_t i = 0; i < flights.size(); ++i)
        flightIndex[flights[i].index] = int16_t(i);
    projectileSnapshotTime = now;
    unsigned const interval = tickSpan <= TickRate + 2 ? tickSpan : 0;
    projectileHorizonTicks = max(ProjectileExtrapolationTicks, double(min(interval, TickRate) + 2));
}

void finishProjectileReplay(double now)
{
    int const ratio = predictionFraction(now);
    for (auto& preview : projectiles)
    {
        auto const previous = std::find_if(previousPreviews.begin(), previousPreviews.end(), [&](auto const& sample) {
            return !sample.matched && sample.sequence == preview.sequence && sample.shot.picnum == preview.shot.picnum;
        });
        if (previous == previousPreviews.end())
            continue;
        auto const current = projectilePose(preview, ratio, now);
        auto const& shown = previous->shot;
        if (current.sectnum == shown.sectnum && nearbyProjectilePos(current.xyz, shown.xyz, 1536, 8192))
            preview.correction = { shown.x - current.x, shown.y - current.y, shown.z - current.z };
    }
    previousPreviews.clear();
}

bool projectilePresentationPose(int index, vec3_t& pos, int16_t& sector)
{
    if (flights.empty())
        return false;
    auto const* flight = previousFlight(index);
    if (!flight)
        return false;
    if (ud.pause_on || rules::frozen())
    {
        pos = flight->flight.position;
        sector = flight->sector;
    }
    else
    {
        double const now = projectileFrameTime >= 0 ? projectileFrameTime : timerGetFractionalTicks();
        pos = sampleProjectile(*flight, now, sector);
    }
    return true;
}

ProjectileRenderScope::ProjectileRenderScope(int player)
    : previousFrameTime(projectileFrameTime)
{
    if (!flights.empty() || !projectiles.empty())
        projectileFrameTime = timerGetFractionalTicks();
    if (projectiles.empty() || !canPredictWeapon(player))
        return;

    double const now = projectileFrameTime;
    int const ratio = predictionFraction(now);
    int16_t freeSprite = headspritestat[MAXSTATUS];
    for (auto const& prediction : projectiles)
    {
        if (freeSprite < 0)
            break;
        if (prediction.stopped || (prediction.stopping && ratio == 65536))
            continue;

        auto shot = projectilePose(prediction, ratio, now);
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
    projectileFrameTime = previousFrameTime;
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
