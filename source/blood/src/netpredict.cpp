// Authoritative-network presentation and local movement prediction.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "compat.h"
#include "build.h"
#include "common_game.h"
#include "actor.h"
#include "cosmeticrandom.h"
#include "db.h"
#include "gameutil.h"
#include "globals.h"
#include "netdemo.h"
#include "netlag.h"
#include "netpredict.h"
#include "netsnapshot.h"
#include "mmulti.h"
#include "network.h"
#include "player.h"
#include "seq.h"
#include "timer.h"
#include "view.h"
#include "weapon.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <limits>
#include <vector>

extern bool gPrediction;

namespace
{
struct Command { uint32_t sequence; GINPUT input; uint32_t cosmeticSeed; };
struct Entity
{
    int32_t x, y, z;
    int16_t angle, sector, status, type, owner, extra;
    uint32_t generation;
    uint32_t motionStartTick = 0;
};
struct SectorPosition
{
    int32_t ceiling, floor;
    int16_t ceilingSlope, floorSlope;
    uint32_t motionStartTick = 0;
};
struct WallPosition
{
    int32_t x, y;
    uint32_t motionStartTick = 0;
};
struct PlayerView { int spriteIndex = -1; uint32_t motionStartTick = 0; NetPlayerView view{}; };
struct PresentationSnapshot
{
    uint32_t tick;
    double timelineTick;
    std::array<Entity, kMaxSprites> entities;
    std::array<PlayerView, kMaxPlayers> players;
    std::vector<SectorPosition> sectors;
    std::vector<WallPosition> walls;
};
struct RenderFrames { PresentationSnapshot const *from, *to; };
// Cover the normal one- and two-tick snapshot gaps, with a tick for jitter.
constexpr double PresentationDelay = 3;
constexpr double TicksPerMillisecond = kTicsPerSec / 1000.0;
constexpr size_t PresentationHistory = 8;
std::deque<Command> commands;
struct PredictedSound { uint32_t sequence, time, spriteGeneration; int sprite, sound, variants, channel; };
std::deque<PredictedSound> sounds;
uint32_t predictingSequence = 0;
bool predictingLiveCommand = false;
struct PredictedProjectile
{
    uspritetype sprite;
    vec3_t previousPosition, velocity;
    int previousSector, sequenceId, age;
};
constexpr unsigned MaxPredictedProjectiles = 64;
std::vector<PredictedProjectile> projectiles;
bool predictingProjectiles = false;
CosmeticRandomGenerator commandCosmetics;
std::deque<PresentationSnapshot> presentationSnapshots;
PresentationSnapshot const *renderFrom = nullptr, *renderTo = nullptr;
std::vector<SectorPosition> savedSectors;
std::vector<WallPosition> savedWalls;
std::vector<int> renderedSectors, renderedWalls;
NetPredictionStats stats;
bool initialized = false, beforeSnapshot = false, rendering = false, overflowed = false;
uint32_t snapshotTick = 0, snapshotTime = 0, commandTime = 0, lastCommand = 0;
uint32_t snapshotInterval = 34;
double presentationClock = -PresentationDelay, presentationRate = 1, presentedTick = 0, snapshotSpacing = 1;
NetLagCompensationTime renderedTime;
bool haveRenderedTime = false;
bool haveCommand = false;
int remoteFraction = 65536;

bool newer(uint32_t a, uint32_t b) { return int32_t(a - b) > 0; }
int lerp(int32_t a, int32_t b, int fraction)
{
    return int32_t(int64_t(a) + ((int64_t(b) - a) * fraction) / 65536);
}
Entity entity(spritetype const &s)
{
    return {s.x, s.y, s.z, s.ang, s.sectnum, s.statnum, s.type, s.owner, s.extra, netSnapshotSpriteGeneration(s.index)};
}
bool sameSpriteIdentity(Entity const &a, Entity const &b)
{
    return a.generation == b.generation && a.status == b.status && a.type == b.type && a.owner == b.owner &&
        a.extra == b.extra;
}
bool continuousXY(Entity const &a, Entity const &b)
{
    return klabs(int64_t(a.x) - b.x) < 8192 && klabs(int64_t(a.y) - b.y) < 8192;
}
bool continuousMotion(Entity const &a, Entity const &b)
{
    return sameSpriteIdentity(a, b) && continuousXY(a, b) && klabs(int64_t(a.z) - b.z) < 32768;
}
bool sameEntity(Entity const &a, Entity const &b)
{
    // The sprite sector lists describe the newest snapshot.
    return a.sector == b.sector && continuousMotion(a, b);
}
bool continuousCameraMotion(Entity const &a, Entity const &b)
{
    // The camera is free to cross ordinary wall portals. Warps between
    // disconnected sectors and changes of sprite identity start a new pose history.
    return continuousMotion(a, b) && (a.sector == b.sector ||
        (unsigned(a.sector) < unsigned(numsectors) && unsigned(b.sector) < unsigned(numsectors) &&
         sector[a.sector].type != kSectorTeleport && AreSectorsNeighbors(a.sector, b.sector)));
}
bool continuousSpriteMotion(PresentationSnapshot const &from, PresentationSnapshot const &to, int index)
{
    auto const &a = from.entities[index];
    auto const &b = to.entities[index];
    if (a.sector != b.sector || !sameSpriteIdentity(a, b) || !continuousXY(a, b))
        return false;

    int64_t const dz = int64_t(b.z) - a.z;
    if (klabs(dz) < 32768) return true;
    if (unsigned(b.sector) >= to.sectors.size()) return false;

    // A rider can move farther than the sprite teleport threshold in one
    // snapshot interval and still keep the same offset from its platform.
    auto const &prior = from.sectors[b.sector];
    auto const &current = to.sectors[b.sector];
    return prior.motionStartTick == current.motionStartTick &&
        (dz == int64_t(current.floor) - prior.floor || dz == int64_t(current.ceiling) - prior.ceiling);
}
bool localPlayerValid()
{
    return gMe && gMe->pSprite && gMe->pXSprite &&
        gMe->pSprite->sectnum >= 0 && gMe->pSprite->sectnum < numsectors;
}
void captureWorld(uint32_t tick, double timelineTick)
{
    if (presentationSnapshots.size() == PresentationHistory) presentationSnapshots.pop_front();
    presentationSnapshots.emplace_back();
    auto &frame = presentationSnapshots.back();
    frame.tick = tick;
    frame.timelineTick = timelineTick;
    auto const *previous = presentationSnapshots.size() > 1 ? &presentationSnapshots[presentationSnapshots.size() - 2] : nullptr;
    frame.sectors.resize(numsectors);
    frame.walls.resize(numwalls);
    // Detect jumps between consecutive snapshots. The distance from the
    // buffered render pose to the newest snapshot can span several steps.
    for (int i = 0; i < numsectors; ++i)
    {
        auto &pose = frame.sectors[i];
        pose = {sector[i].ceilingz, sector[i].floorz, sector[i].ceilingheinum, sector[i].floorheinum, tick};
        if (previous)
        {
            auto const &prior = previous->sectors[i];
            if (klabs(int64_t(pose.ceiling) - prior.ceiling) < 65536 && klabs(int64_t(pose.floor) - prior.floor) < 65536)
                pose.motionStartTick = prior.motionStartTick;
        }
    }
    for (int i = 0; i < numwalls; ++i)
    {
        auto &pose = frame.walls[i];
        pose = {wall[i].x, wall[i].y, tick};
        if (previous)
        {
            auto const &prior = previous->walls[i];
            if (klabs(int64_t(pose.x) - prior.x) < 8192 && klabs(int64_t(pose.y) - prior.y) < 8192)
                pose.motionStartTick = prior.motionStartTick;
        }
    }
    for (int i = 0; i < kMaxSprites; ++i)
    {
        auto &pose = frame.entities[i];
        pose = entity(sprite[i]);
        pose.motionStartTick = previous && continuousSpriteMotion(*previous, frame, i)
            ? previous->entities[i].motionStartTick : tick;
    }
    for (int i = connecthead; i >= 0; i = connectpoint2[i])
    {
        auto const &p = gPlayer[i];
        if (!p.pSprite || !p.pXSprite || unsigned(p.nSprite) >= kMaxSprites) continue;
        uint32_t motionStartTick = tick;
        if (previous && previous->players[i].spriteIndex == p.nSprite &&
            continuousCameraMotion(previous->entities[p.nSprite], frame.entities[p.nSprite]))
            motionStartTick = previous->players[i].motionStartTick;
        frame.players[i] = {p.nSprite, motionStartTick, {{p.pSprite->x, p.pSprite->y, p.zView},
            p.pSprite->z, p.zWeapon - p.zView - (12 << 8), p.q16ang, p.q16horiz, p.q16slopehoriz,
            {p.bobWidth, p.bobHeight}, {p.swayWidth, p.swayHeight}, p.pSprite->sectnum}};
    }
}
template<typename ReadPose>
RenderFrames motionRenderFrames(ReadPose pose)
{
    uint32_t const motionStart = pose(presentationSnapshots.back()).motionStartTick;
    auto const sameMotion = [&](PresentationSnapshot const &frame) {
        return pose(frame).motionStartTick == motionStart;
    };
    if (sameMotion(*renderTo)) return {sameMotion(*renderFrom) ? renderFrom : renderTo, renderTo};

    // Let geometry and riders snap to the start of the new motion together,
    // then hold there until the buffered clock reaches it.
    auto first = presentationSnapshots.rbegin();
    while (first + 1 != presentationSnapshots.rend() && sameMotion(*(first + 1))) ++first;
    return {&*first, &*first};
}
RenderFrames entityRenderFrames(int index)
{
    if (!netPredictActive() || !gViewInterpolate || !renderFrom || unsigned(index) >= kMaxSprites) return {};
    auto const &newest = presentationSnapshots.back().entities[index];
    if (!sameEntity(newest, entity(sprite[index]))) return {};

    // Compare motion segments rather than the distance to the newest pose.
    // Several continuous steps can span more than a single teleport threshold.
    return motionRenderFrames([index](PresentationSnapshot const &frame) -> Entity const & { return frame.entities[index]; });
}

bool advanceProjectile(PredictedProjectile &projectile)
{
    // The alternate flare bursts into authoritative child missiles. Limit all
    // other previews to one second if the server stops acknowledging input.
    if (projectile.age >= (projectile.sprite.type == kMissileFlareAlt ? 30 : kTicRate)) return false;
    projectile.previousPosition = projectile.sprite.xyz;
    projectile.previousSector = projectile.sprite.sectnum;
    if (projectile.sequenceId >= 0)
        seqApplyProjectileFrame(projectile.sprite, projectile.sequenceId, projectile.age);
    projectile.age += kTicsPerFrame;
    return actAdvancePredictedProjectile(projectile.sprite, projectile.velocity);
}

void predict(Command const &command, bool replay)
{
    for (auto it = projectiles.begin(); it != projectiles.end();)
    {
        if (advanceProjectile(*it)) ++it;
        else it = projectiles.erase(it);
    }
    if (gPrediction && localPlayerValid() && gMe->pXSprite->health > 0)
    {
        GINPUT input = command.input;
        viewUpdatePrediction(&input);
    }
    predictingSequence = command.sequence;
    // Recreate the same visual choices on every replay, independently of
    // one-shot sounds (which are deliberately not emitted during replay).
    commandCosmetics.seed(command.cosmeticSeed);
    predictingLiveCommand = !replay;
    predictingProjectiles = netIsClient() && !netDemoIsPlaying() && localPlayerValid() && gMe->pXSprite->health > 0;
    WeaponPredictCommand(gMe, command.input, replay, command.sequence);
    predictingProjectiles = false;
    predictingLiveCommand = false;
}
}

bool netPredictActive()
{
    return initialized && !netIntermissionActive() && (netIsClient() || netDemoIsPlaying());
}

void netPredictReset()
{
    netPredictEndRender();
    commands.clear();
    sounds.clear();
    projectiles.clear();
    presentationSnapshots.clear();
    renderFrom = renderTo = nullptr;
    stats = {};
    initialized = beforeSnapshot = overflowed = haveCommand = false;
    lastCommand = snapshotTick = snapshotTime = commandTime = 0;
    snapshotInterval = 34;
    presentationClock = -PresentationDelay;
    presentedTick = 0;
    presentationRate = snapshotSpacing = 1;
    renderedTime = {};
    haveRenderedTime = false;
    WeaponPredictReset(nullptr);
}

NetPredictionStats netPredictGetStats() { return stats; }
NetLagCompensationTime netPredictViewTime()
{ return haveRenderedTime ? renderedTime : NetLagCompensationTime{snapshotTick, 0}; }

void netPredictCommand(uint32_t sequence, GINPUT const &input)
{
    if (!netPredictActive() || !localPlayerValid() || (haveCommand && !newer(sequence, lastCommand))) return;
    haveCommand = true;
    lastCommand = sequence;
    commandTime = timerGetTicks();
    ++stats.commands;
    if (commands.size() == 256)
    {
        // Never replay an incomplete suffix as if it followed the ACK. Stop
        // speculative movement until the server catches up with this history.
        commands.pop_front();
        projectiles.clear();
        overflowed = true;
        ++stats.historyOverflows;
    }
    commands.push_back({sequence, input, cosmeticRandomGenerator().next()});
    stats.pendingCommands = uint32_t(commands.size());
    if (!overflowed) predict(commands.back(), false);
}

void netPredictBeforeSnapshot()
{
    netPredictEndRender();
    renderFrom = renderTo = nullptr;
    beforeSnapshot = initialized;
}

void netPredictSnapshot(uint32_t acknowledgedCommand, uint32_t serverTick, bool discontinuity)
{
    // The installed world already contains the result of every acknowledged
    // shot. Rebuild only launches still ahead of the ACK, including their
    // movement, so rejected or corrected shots cannot leave a second sprite.
    projectiles.clear();
    if (netIntermissionActive())
    {
        // Inputs sent before the match ended can remain ahead of the final
        // server ACK. Discard them instead of moving/firing past that state.
        commands.clear();
        sounds.clear();
        overflowed = haveCommand = false;
        stats.pendingCommands = 0;
        discontinuity = true;
    }
    if (!localPlayerValid()) return;
    const bool first = !initialized;
    const uint32_t tickDelta = serverTick - snapshotTick;
    bool const resetWorld = first || discontinuity || !beforeSnapshot || tickDelta == 0 || tickDelta > kTicsPerSec
        || presentationSnapshots.back().sectors.size() != size_t(numsectors) || presentationSnapshots.back().walls.size() != size_t(numwalls);
    // A correction of the local player cannot invalidate other players' history.
    Entity const local = entity(*gMe->pSprite);
    Entity const &previousLocal = resetWorld ? local : presentationSnapshots.back().entities[gMe->pSprite->index];
    bool const resetLocal = resetWorld || !sameEntity(previousLocal, local);
    bool const resetWeapon = resetWorld || !sameSpriteIdentity(previousLocal, local);
    uint32_t const now = timerGetTicks();
    double timelineTick = 0;
    if (resetWorld)
    {
        presentationSnapshots.clear();
        presentationClock = -PresentationDelay;
        presentedTick = 0;
        presentationRate = snapshotSpacing = 1;
        haveRenderedTime = false;
    }
    else
    {
        timelineTick = presentationSnapshots.back().timelineTick + tickDelta;
        snapshotSpacing = presentationSnapshots.size() == 1 ? tickDelta : (7 * snapshotSpacing + tickDelta) / 8;
        // Correct small phase errors gradually. Changing the clock itself on
        // each arrival would briefly stall or jump the displayed motion.
        double const estimate = presentationClock + (now - snapshotTime) * TicksPerMillisecond * presentationRate;
        double const delay = clamp(snapshotSpacing + 1, PresentationDelay, double(kTicsPerSec));
        double const desiredTick = timelineTick - delay;
        double const error = desiredTick - estimate;
        bool const resync = std::abs(error) > 4;
        presentationClock = resync ? desiredTick : estimate;
        presentationRate = resync ? 1 : clamp(1 + error / 8, 0.95, 1.05);
    }
    captureWorld(serverTick, timelineTick);
    snapshotInterval = (!first && tickDelta > 0 && tickDelta <= kTicsPerSec) ? (tickDelta * 1000 + kTicsPerSec - 1) / kTicsPerSec : 34;
    snapshotTick = serverTick;
    snapshotTime = now;
    initialized = true;
    if (first) commandTime = snapshotTime;
    renderFrom = renderTo = nullptr;
    beforeSnapshot = false;
    while (!commands.empty() && !newer(commands.front().sequence, acknowledgedCommand)) commands.pop_front();
    if (overflowed && (commands.empty() || commands.front().sequence == acknowledgedCommand + 1)) overflowed = false;
    // An explicit map/session reset clears history through netPredictReset().
    // A teleport still replays inputs newer than the authoritative ACK.
    const vec3_t oldPosition = viewPredictionPosition();
    const vec2_t pendingLook = viewPredictionPendingLook();
    // A normal ACK may consume every pending command midway through the
    // current local interpolation interval. Keep its previous endpoint until
    // a fresh command (or a replay below) naturally replaces it.
    viewInitializePrediction(resetLocal);
    if (resetWeapon) WeaponPredictReset(nullptr);
    WeaponPredictReset(gMe, acknowledgedCommand);
    if (!overflowed)
        for (auto const &command : commands) { predict(command, true); ++stats.replayedCommands; }
    if (!resetLocal)
        viewPredictionApplyPendingLook(pendingLook);
    else
        viewPredictionSnap();
    const vec3_t corrected = viewPredictionPosition();
    const int64_t correction = klabs(int64_t(corrected.x) - oldPosition.x) +
        klabs(int64_t(corrected.y) - oldPosition.y) + klabs(int64_t(corrected.z) - oldPosition.z) / 16;
    stats.lastCorrection = first ? 0 : int32_t(std::min<int64_t>(correction, std::numeric_limits<int32_t>::max()));
    stats.maxCorrection = std::max(stats.maxCorrection, stats.lastCorrection);
    ++stats.reconciliations;
    if (discontinuity || (!first && resetLocal)) ++stats.discontinuities;
    stats.acknowledgedCommand = acknowledgedCommand;
    stats.pendingCommands = uint32_t(commands.size());
}

void netPredictSpawnProjectile(uspritetype const &appearance, vec3_t velocity, int sequenceId)
{
    if (!predictingProjectiles || projectiles.size() >= MaxPredictedProjectiles) return;
    PredictedProjectile projectile = {appearance, appearance.xyz, velocity, appearance.sectnum, sequenceId, 0};
    if (advanceProjectile(projectile)) projectiles.push_back(projectile);
}

bool netPredictProjectileActive() { return predictingProjectiles; }

unsigned netPredictProjectileSprites(tspritetype *output, unsigned capacity)
{
    if (!netPredictActive() || !localPlayerValid() || gMe->pXSprite->health <= 0) return 0;
    int const fraction = gViewInterpolate ? netPredictLocalFraction() : 65536;
    unsigned count = 0;
    for (auto const &projectile : projectiles)
    {
        if (count == capacity) break;
        if (projectile.sprite.cstat & CSTAT_SPRITE_INVISIBLE) continue;
        auto &render = output[count++];
        static_assert(sizeof(render) == sizeof(projectile.sprite), "Projectile sprite layout changed");
        Bmemcpy(&render, &projectile.sprite, sizeof(render));
        // The renderer expects an owner index, even for effect-only sprites.
        render.owner = gMe->pSprite->index;
        render.clipdist = 0;
        if (projectile.previousSector == render.sectnum)
        {
            render.x = lerp(projectile.previousPosition.x, render.x, fraction);
            render.y = lerp(projectile.previousPosition.y, render.y, fraction);
            render.z = lerp(projectile.previousPosition.z, render.z, fraction);
        }
    }
    return count;
}

static void rememberSound(int soundId, int variants, int channel)
{
    int const spriteIndex = gMe->pSprite->index;
    if (sounds.size() == 256) sounds.pop_front();
    sounds.push_back({predictingSequence, timerGetTicks(), netSnapshotSpriteGeneration(spriteIndex),
                      spriteIndex, soundId, variants, channel});
    ++stats.predictedSounds;
}

int netPredictLocalSound(int soundId, int variantCount, int channel)
{
    if (!netPredictActive() || !localPlayerValid()) return soundId;
    // Track the entire original range even when the local cosmetic choice is
    // different from the authoritative variant received a moment later.
    int const variants = int(std::min<int64_t>(std::max(1, variantCount),
        int64_t(std::numeric_limits<int>::max()) - soundId + 1));
    rememberSound(soundId, variants, channel);
    return soundId + CosmeticRandom(variants);
}

bool netPredictWeaponSoundActive(spritetype const *player)
{
    return predictingLiveCommand && predictingSequence && netIsClient() && !netDemoIsPlaying() &&
        netPredictActive() && localPlayerValid() && player == gMe->pSprite && unsigned(player->index) < kMaxSprites;
}

void netPredictRememberSound(int soundId, int channel)
{
    if (gMe && netPredictWeaponSoundActive(gMe->pSprite))
        rememberSound(soundId, 1, channel);
}

int netPredictCosmeticRandom(int upperExclusive)
{
    if (!netPredictActive() || !localPlayerValid() || !haveCommand || upperExclusive <= 1) return 0;
    return int(commandCosmetics.bounded(uint32_t(upperExclusive)));
}

bool netPredictSuppressSound(int spriteIndex, int soundId, uint32_t commandSequence, int channel)
{
    if (!netPredictActive() || !localPlayerValid()) return false;
    const uint32_t now = timerGetTicks();
    while (!sounds.empty() && now - sounds.front().time > 10000) sounds.pop_front();
    for (auto it = sounds.begin(); it != sounds.end(); ++it)
        if ((spriteIndex == it->sprite || spriteIndex == -1) && commandSequence == it->sequence && channel == it->channel &&
            netSnapshotSpriteGeneration(it->sprite) == it->spriteGeneration &&
            soundId >= it->sound && int64_t(soundId) - it->sound < it->variants)
        {
            sounds.erase(it);
            ++stats.suppressedSounds;
            return true;
        }
    return false;
}

int netPredictLocalFraction()
{
    if (netIntermissionActive()) return 65536;
    return int(std::min<uint64_t>(65536, uint64_t(timerGetTicks() - commandTime) * 30 * 65536 / 1000));
}

void netPredictBeginRender(bool useLatestSnapshot)
{
    if (!netPredictActive() || rendering) return;
    const uint32_t elapsed = timerGetTicks() - snapshotTime;
    haveRenderedTime = true;
    netLagFrame(int(std::min<uint32_t>(elapsed, 10000)) - int(snapshotInterval));
    auto const &newest = presentationSnapshots.back();
    if (!gViewInterpolate)
    {
        renderFrom = renderTo = nullptr;
        presentedTick = newest.timelineTick;
        renderedTime = {snapshotTick, 0};
        return;
    }

    if (useLatestSnapshot)
    {
        // Show the selected snapshot without advancing the view on wall time.
        renderFrom = renderTo = &newest;
        remoteFraction = 65536;
        presentedTick = newest.timelineTick;
        renderedTime = {snapshotTick, 0};
        return;
    }

    double const target = presentationClock + elapsed * TicksPerMillisecond * presentationRate;
    presentedTick = clamp(std::max(presentedTick, target), presentationSnapshots.front().timelineTick, newest.timelineTick);
    auto const nextFrame = std::lower_bound(presentationSnapshots.begin(), presentationSnapshots.end(), presentedTick,
        [](PresentationSnapshot const &frame, double tick) { return frame.timelineTick < tick; });
    renderTo = &*nextFrame;
    renderFrom = nextFrame == presentationSnapshots.begin() ? renderTo : &*(nextFrame - 1);
    double const span = renderTo->timelineTick - renderFrom->timelineTick;
    remoteFraction = span > 0 ? int((presentedTick - renderFrom->timelineTick) * 65536 / span) : 65536;
    renderedTime = netcommandtime::interpolate(renderFrom->tick, renderTo->tick, unsigned(remoteFraction));
    if (presentedTick == newest.timelineTick || newest.sectors.size() != size_t(numsectors) || newest.walls.size() != size_t(numwalls)) return;

    savedSectors.resize(numsectors); savedWalls.resize(numwalls);
    renderedSectors.clear(); renderedWalls.clear();
    for (int i = 0; i < numsectors; ++i)
    {
        auto &s = sector[i];
        auto const frames = motionRenderFrames([i](PresentationSnapshot const &frame) -> SectorPosition const & { return frame.sectors[i]; });
        auto const &from = frames.from->sectors[i];
        auto const &to = frames.to->sectors[i];
        SectorPosition const next = {lerp(from.ceiling, to.ceiling, remoteFraction), lerp(from.floor, to.floor, remoteFraction),
            int16_t(lerp(from.ceilingSlope, to.ceilingSlope, remoteFraction)), int16_t(lerp(from.floorSlope, to.floorSlope, remoteFraction))};
        if (next.ceiling == s.ceilingz && next.floor == s.floorz && next.ceilingSlope == s.ceilingheinum && next.floorSlope == s.floorheinum) continue;
        savedSectors[i] = {s.ceilingz, s.floorz, s.ceilingheinum, s.floorheinum};
        renderedSectors.push_back(i);
        if (next.ceiling != s.ceilingz) s.ceilingz = next.ceiling;
        if (next.floor != s.floorz) s.floorz = next.floor;
        if (next.ceilingSlope != s.ceilingheinum) s.ceilingheinum = next.ceilingSlope;
        if (next.floorSlope != s.floorheinum) s.floorheinum = next.floorSlope;
    }
    for (int i = 0; i < numwalls; ++i)
    {
        auto &w = wall[i];
        auto const frames = motionRenderFrames([i](PresentationSnapshot const &frame) -> WallPosition const & { return frame.walls[i]; });
        auto const &from = frames.from->walls[i];
        auto const &to = frames.to->walls[i];
        WallPosition const next = {lerp(from.x, to.x, remoteFraction), lerp(from.y, to.y, remoteFraction)};
        if (next.x == w.x && next.y == w.y) continue;
        savedWalls[i] = {w.x, w.y};
        renderedWalls.push_back(i);
        if (next.x != w.x) w.x = next.x;
        if (next.y != w.y) w.y = next.y;
    }
    rendering = !renderedSectors.empty() || !renderedWalls.empty();
}

void netPredictEndRender()
{
    if (!rendering) return;
    for (int i : renderedSectors)
    {
        auto &s = sector[i]; auto const &saved = savedSectors[i];
        if (s.ceilingz != saved.ceiling) s.ceilingz = saved.ceiling;
        if (s.floorz != saved.floor) s.floorz = saved.floor;
        if (s.ceilingheinum != saved.ceilingSlope) s.ceilingheinum = saved.ceilingSlope;
        if (s.floorheinum != saved.floorSlope) s.floorheinum = saved.floorSlope;
    }
    for (int i : renderedWalls)
    {
        if (wall[i].x != savedWalls[i].x) wall[i].x = savedWalls[i].x;
        if (wall[i].y != savedWalls[i].y) wall[i].y = savedWalls[i].y;
    }
    rendering = false;
}

void netPredictInterpolateSprite(int index, tspritetype *s)
{
    if (s->flags & 512) return;
    auto frames = entityRenderFrames(index);
    if (!frames.from) return;
    auto const &current = sprite[index];
    int fraction = remoteFraction;
    // At handoff the local shot is already ahead of the buffered remote
    // world. Show its latest confirmed pose, then interpolate new snapshots
    // with one interval of delay to limit the backward correction.
    if (netIsClient() && !netDemoIsPlaying() && localPlayerValid() && current.owner == (gMe->nPlayer | kMaxSprites) &&
        (current.statnum == kStatProjectile || (current.statnum == kStatThing &&
         (current.type == kThingNapalmBall || current.type == kThingArmedSpray || current.type == kThingArmedTNTBundle ||
          current.type == kThingArmedProxBomb || current.type == kThingArmedRemoteBomb || current.type == kThingDroppedLifeLeech))))
    {
        if (presentationSnapshots.size() < 2) return;
        auto const &previous = presentationSnapshots[presentationSnapshots.size() - 2];
        auto const &latest = presentationSnapshots.back();
        if (!continuousSpriteMotion(previous, latest, index)) return;
        frames = {&previous, &latest};
        fraction = int(std::min<uint64_t>(65536, uint64_t(timerGetTicks() - snapshotTime) * 65536 / snapshotInterval));
    }
    auto const &from = frames.from->entities[index];
    auto const &to = frames.to->entities[index];
    s->x += lerp(from.x, to.x, fraction) - current.x;
    s->y += lerp(from.y, to.y, fraction) - current.y;
    s->z += lerp(from.z, to.z, fraction) - current.z;
    int const angle = from.angle + (((to.angle - from.angle + 1024) & 2047) - 1024) * fraction / 65536;
    s->ang = (s->ang + angle - current.ang) & 2047;
}

bool netPredictPlayerView(int player, NetPlayerView &view)
{
    if (!netPredictActive() || !gViewInterpolate || !renderFrom || unsigned(player) >= kMaxPlayers) return false;
    int const spriteIndex = gPlayer[player].nSprite;
    auto const &newest = presentationSnapshots.back();
    auto const &current = newest.players[player];
    if (unsigned(spriteIndex) >= kMaxSprites || current.spriteIndex != spriteIndex ||
        !sameEntity(newest.entities[spriteIndex], entity(sprite[spriteIndex]))) return false;

    auto const sameMotion = [&](PlayerView const &pose) {
        return pose.spriteIndex == spriteIndex && pose.motionStartTick == current.motionStartTick;
    };
    auto const &to = renderTo->players[player];
    if (!sameMotion(to))
    {
        // Start at the first pose after a discontinuity and hold it while the
        // buffered timeline catches up.
        auto first = presentationSnapshots.rbegin();
        while (first + 1 != presentationSnapshots.rend() && sameMotion((first + 1)->players[player])) ++first;
        view = first->players[player].view;
        return true;
    }

    auto const &from = renderFrom->players[player];
    auto const &a = sameMotion(from) ? from.view : to.view;
    auto const &b = to.view;
    view.position = {lerp(a.position.x, b.position.x, remoteFraction), lerp(a.position.y, b.position.y, remoteFraction),
        lerp(a.position.z, b.position.z, remoteFraction)};
    view.spriteZ = lerp(a.spriteZ, b.spriteZ, remoteFraction);
    view.weaponOffset = lerp(a.weaponOffset, b.weaponOffset, remoteFraction);
    view.angle = interpolateangfix16(a.angle, b.angle, remoteFraction);
    view.horizon = lerp(a.horizon, b.horizon, remoteFraction);
    view.slopeHorizon = lerp(a.slopeHorizon, b.slopeHorizon, remoteFraction);
    view.bob = {lerp(a.bob.x, b.bob.x, remoteFraction), lerp(a.bob.y, b.bob.y, remoteFraction)};
    view.sway = {lerp(a.sway.x, b.sway.x, remoteFraction), lerp(a.sway.y, b.sway.y, remoteFraction)};
    view.sector = a.sector;
    if (a.sector != b.sector && inside(view.position.x, view.position.y, a.sector) != 1)
    {
        if (inside(view.position.x, view.position.y, b.sector) == 1)
            view.sector = b.sector;
        else // The straight path can clip a corner of the portal.
            view = remoteFraction < 32768 ? a : b;
    }
    return true;
}
