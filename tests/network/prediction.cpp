// Tests the production ACK/replay and render interpolation implementation with
// a deterministic movement primitive. No game assets, simulation, or renderer.
// SPDX-License-Identifier: GPL-2.0-or-later
#include "compat.h"
#include "build.h"
#include "common_game.h"
#include "cosmeticrandom.h"
#include "fx.h"
#include "mmulti.h"
#include "netpredict.h"
#include "player.h"
#include "qav.h"
#include "view.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <array>
#include <climits>
#include <vector>

int32_t randomseed = 0x12345678;
uint32_t wrandomseed = 0x23456789;
unsigned int randSeed = 0x34567890;

sectortype sector[MAXSECTORS + M32_FIXME_SECTORS];
walltype wall[MAXWALLS + M32_FIXME_WALLS];
spritetype sprite[MAXSPRITES];
uint32_t sectorchanged[MAXSECTORS + M32_FIXME_SECTORS];
uint32_t wallchanged[MAXWALLS + M32_FIXME_WALLS];
picanm_t picanm[MAXTILES];
int16_t numsectors = 1, numwalls = 1;
PLAYER gPlayer[kMaxPlayers];
PLAYER *gMe = &gPlayer[0], *gView = &gPlayer[0];
XSPRITE localXSprite, remoteXSprite;
int connecthead = 0, connectpoint2[MAXMULTIPLAYERS];
int32_t gViewInterpolate = 1;
bool gPrediction = true;
static bool client = true, playback = false, intermission = false;
static uint32_t clockMs = 0, generations[MAXSPRITES];
static vec3_t predicted, predictedOld;
static unsigned liveWeaponCalls = 0, replayWeaponCalls = 0;
static std::vector<std::array<int, 3>> liveWeaponChoices, replayWeaponChoices;
static std::vector<int> liveWeaponSounds;
static bool predictProjectiles = false, rejectReplayedShots = false, blockProjectiles = false;
struct ProjectileKind { int16_t status, type; };
constexpr ProjectileKind flare{kStatProjectile, kMissileFlareRegular};
static ProjectileKind predictedProjectileKind = flare;

bool netIsClient() { return client; }
bool netDemoIsPlaying() { return playback; }
bool netIntermissionActive() { return intermission; }
uint32_t timerGetTicks() { return clockMs; }
// Test camera movement through three linked strips and into a disconnected sector.
bool AreSectorsNeighbors(int a, int b) { return a < 3 && b < 3 && std::abs(a - b) == 1; }
int32_t inside(int32_t x, int32_t, int16_t sectorIndex)
{
    int const containingSector = x < 250 ? 0 : x < 450 ? 1 : x < 650 ? 2 : 3;
    return sectorIndex == containingSector;
}
uint32_t netSnapshotSpriteGeneration(int n) { return generations[n]; }
void netLagFrame(int) {}
void viewBackupView(int) {}
void viewInitializePrediction(bool resetInterpolation)
{
    predicted = { gMe->pSprite->x, gMe->pSprite->y, gMe->pSprite->z };
    if (resetInterpolation) predictedOld = predicted;
}
void viewUpdatePrediction(GINPUT *input)
{
    predictedOld = predicted;
    predicted.x += input->forward;
    predicted.y += input->strafe;
}
vec3_t viewPredictionPosition() { return predicted; }
vec2_t viewPredictionPendingLook() { return {0, 0}; }
void viewPredictionApplyPendingLook(vec2_t) {}
void viewPredictionSnap() { predictedOld = predicted; }
bool actAdvancePredictedProjectile(uspritetype &appearance, vec3_t &velocity)
{
    if (blockProjectiles) return false;
    appearance.x += velocity.x;
    return true;
}
void seqApplyProjectileFrame(uspritetype &appearance, int, int elapsed) { appearance.picnum = 100 + elapsed; }
void WeaponPredictReset(PLAYER const *, uint32_t) {}
void WeaponPredictCommand(PLAYER *, GINPUT const &input, bool replay, uint32_t)
{
    // Animation choices need to survive reconciliation; audio must only play
    // for live commands. Exercise the production helpers for both paths.
    std::array<int, 3> choices = {{netPredictCosmeticRandom(4), netPredictCosmeticRandom(17), netPredictCosmeticRandom(4)}};
    if (replay) { ++replayWeaponCalls; replayWeaponChoices.push_back(choices); }
    else
    {
        ++liveWeaponCalls;
        liveWeaponChoices.push_back(choices);
        liveWeaponSounds.push_back(netPredictLocalSound(123));
    }
    if (input.buttonFlags.shoot2)
        netPredictRememberSound(replay ? 412 : 411, 2);
    if (predictProjectiles && input.buttonFlags.shoot && !(replay && rejectReplayedShots))
    {
        uspritetype appearance{};
        appearance.x = predicted.x;
        appearance.sectnum = 0;
        appearance.type = predictedProjectileKind.type;
        appearance.statnum = predictedProjectileKind.status;
        appearance.picnum = 100;
        appearance.xrepeat = appearance.yrepeat = 32;
        netPredictSpawnProjectile(appearance, {40, 0, 0}, 61);
        if (input.buttonFlags.shoot2)
        {
            appearance.y = 64;
            netPredictSpawnProjectile(appearance, {40, 0, 0});
        }
    }
}

static void check(bool value, const char *message)
{
    if (!value) { std::fprintf(stderr, "prediction test failed: %s\n", message); std::exit(1); }
}
static GINPUT input(int forward)
{
    GINPUT result = {};
    result.forward = int16_t(forward);
    result.buttonFlags.shoot = 1;
    return result;
}
static void reset(uint32_t ack = 0, int16_t sectors = 1)
{
    netPredictReset();
    numsectors = sectors;
    client = true; playback = false; intermission = false; clockMs = 0;
    gViewInterpolate = 1;
    predictProjectiles = rejectReplayedShots = blockProjectiles = false;
    predictedProjectileKind = flare;
    for (auto &player : gPlayer) player = {};
    std::memset(sprite, 0, sizeof(sprite));
    std::memset(generations, 0, sizeof(generations));
    std::memset(&localXSprite, 0, sizeof(localXSprite));
    wall[0].x = 0;
    sector[0].floorz = 0;
    for (int &next : connectpoint2) next = -1;
    connectpoint2[0] = 1;
    sprite[0].index = 0; sprite[0].sectnum = 0; sprite[0].statnum = 6;
    sprite[1].index = 1; sprite[1].sectnum = 0; sprite[1].statnum = 6;
    sprite[2].index = 2; sprite[2].sectnum = 0; sprite[2].statnum = kStatItem;
    sprite[2].x = 128; sprite[2].z = -256;
    gMe = &gPlayer[0]; gMe->pSprite = &sprite[0]; gMe->pXSprite = &localXSprite;
    gPlayer[1].nSprite = 1;
    gPlayer[1].pSprite = &sprite[1];
    gPlayer[1].pXSprite = &remoteXSprite;
    localXSprite.health = 100;
    predicted = predictedOld = {};
    liveWeaponCalls = replayWeaponCalls = 0;
    liveWeaponChoices.clear(); replayWeaponChoices.clear(); liveWeaponSounds.clear();
    netPredictSnapshot(ack, 1, true);
}
static void snapshot(uint32_t ack, uint32_t tick, int x)
{
    netPredictBeforeSnapshot();
    sprite[0].x = x;
    clockMs += 34;
    netPredictSnapshot(ack, tick, false);
}

static void checkCosmeticRandom()
{
    CosmeticRandomGenerator a(0x89abcdef), b(0x89abcdef);
    for (unsigned i = 0; i < 128; ++i)
        check(a.next() == b.next(), "private generators reproduce a seeded sequence independently");
    uint32_t saved = a.state();
    check(a.bounded(0) == 0 && a.bounded(1) == 0 && a.state() == saved,
          "empty and singleton ranges do not advance the cosmetic generator");
    uint32_t next = a.next();
    a.seed(saved);
    check(a.next() == next, "restoring cosmetic state reproduces the next draw for save-preview isolation");
    a.seed(0); b.seed(0);
    next = a.next();
    check(next != 0 && next == b.next(), "zero is a valid reproducible seed and does not lock the generator");
    unsigned seen = 0;
    a.seed(0x13579bdf);
    for (unsigned i = 0; i < 256; ++i)
    {
        uint32_t value = a.bounded(4);
        check(value < 4, "private variant selection stays within the sound range");
        seen |= 1u << value;
    }
    check(seen == 15, "private variant selection reaches all four alternatives");
    for (uint32_t bound : {2u, 3u, 17u, 32769u, 0x80000001u, 0xffffffffu})
        for (unsigned i = 0; i < 1024; ++i)
            check(a.bounded(bound) < bound, "private unsigned bounds include large and non-power-of-two ranges safely");

    auto &cosmetic = cosmeticRandomGenerator();
    saved = cosmetic.state();
    check(CosmeticRandom(INT_MIN) == 0 && CosmeticRandom(-1) == 0 && CosmeticRandom(0) == 0 && CosmeticRandom(1) == 0 &&
          CosmeticRandom2(INT_MIN) == 0 && CosmeticRandom2(-1) == 0 && CosmeticRandom2(0) == 0 && cosmetic.state() == saved,
          "empty signed cosmetic ranges do not advance state or overflow");
    cosmetic.seed(0x2468ace0);
    bool positive = false, negative = false;
    for (unsigned i = 0; i < 4096; ++i)
    {
        int value = CosmeticRandom(INT_MAX);
        check(value >= 0 && value < INT_MAX, "largest signed cosmetic range stays bounded");
        value = CosmeticRandom2(INT_MAX);
        check(int64_t(value) >= -int64_t(INT_MAX) && value < INT_MAX,
              "largest centered cosmetic range stays bounded without signed overflow");
        positive |= value > 0; negative |= value < 0;
        value = CosmeticRandom2(1);
        check(value == -1 || value == 0, "centered unit range preserves its exclusive upper bound");
    }
    check(positive && negative, "centered cosmetic choices vary on both sides of zero");
    check(randomseed == 0x12345678 && wrandomseed == 0x23456789 && randSeed == 0x34567890,
          "cosmetic draws leave all legacy gameplay and presentation RNG states untouched");
    cosmetic.seed(saved);
}

static void checkPredictedCosmetics()
{
    reset();
    auto &cosmetic = cosmeticRandomGenerator();
    cosmetic.seed(0x12345678);
    CosmeticRandomGenerator expected(0x12345678);
    for (uint32_t sequence = 1; sequence <= 32; ++sequence)
    {
        netPredictCommand(sequence, input(1));
        expected.next();
    }
    check(cosmetic.state() == expected.state(), "each accepted input command draws exactly one cosmetic seed");
    unsigned choices = 0;
    for (auto const &choice : liveWeaponChoices)
    {
        check(choice[0] >= 0 && choice[0] < 4 && choice[1] >= 0 && choice[1] < 17 && choice[2] >= 0 && choice[2] < 4,
              "command-specific animation choices stay within their ranges");
        choices |= 1u << choice[0];
    }
    check(choices == 15, "predicted animations use all four cosmetic alternatives");
    check(liveWeaponSounds.size() == 32 && liveWeaponSounds.front() == 123 && liveWeaponSounds.back() == 123,
          "single-variant prediction preserves the original sample ID");
    uint32_t saved = cosmetic.state();
    netPredictCommand(32, input(100)); netPredictCommand(31, input(100));
    check(cosmetic.state() == saved && liveWeaponChoices.size() == 32,
          "duplicate and stale commands neither reroll cosmetic choices nor emit audio");

    unsigned variants = 0;
    for (unsigned i = 0; i < 128; ++i)
    {
        int sound = netPredictLocalSound(200, 4, 18);
        check(sound >= 200 && sound < 204, "predicted sample uses a cosmetic variant inside the QAV range");
        variants |= 1u << (sound - 200);
        check(!netPredictSuppressSound(0, 200, 31, 18) && !netPredictSuppressSound(0, 200, 32, 17) &&
              !netPredictSuppressSound(0, 204, 32, 18), "random prediction does not suppress another command, channel, or range");
        int authoritative = 200 + (sound - 200 + 1) % 4;
        check(netPredictSuppressSound(0, authoritative, 32, 18) && !netPredictSuppressSound(0, sound, 32, 18),
              "a different authoritative variant consumes exactly one prediction using the original sound range");
    }
    check(variants == 15, "predicted weapon audio varies across all QAV alternatives");
    saved = cosmetic.state();
    check(netPredictLocalSound(321, 1) == 321 && netPredictLocalSound(322, 0) == 322 &&
          netPredictLocalSound(323, INT_MIN) == 323 && netPredictLocalSound(INT_MAX, 1000) == INT_MAX && cosmetic.state() == saved,
          "single-variant and absent-range sounds do not consume cosmetic randomness");
    for (unsigned i = 0; i < 16; ++i)
    {
        int sound = netPredictLocalSound(INT_MAX - 1, 1000, 19);
        check(sound == INT_MAX - 1 || sound == INT_MAX, "QAV variant count cannot overflow the returned sample ID");
        check(netPredictSuppressSound(0, INT_MAX, 32, 19), "bounded sound range still suppresses the final representable variant");
    }
    saved = cosmetic.state();
    snapshot(16, 2, 16);
    check(cosmetic.state() == saved && liveWeaponChoices.size() == 32 && liveWeaponSounds.size() == 32,
          "reconciliation does not consume the global cosmetic generator or replay sound feedback");
    check(replayWeaponChoices.size() == 16, "only pending commands replay their cosmetic animation choices");
    for (size_t i = 0; i < replayWeaponChoices.size(); ++i)
        check(replayWeaponChoices[i] == liveWeaponChoices[i + 16],
              "ACK replay reproduces every command-specific choice despite unrelated cosmetic sound draws");
    replayWeaponChoices.clear();
    snapshot(16, 3, 16);
    check(cosmetic.state() == saved && replayWeaponChoices.size() == 16,
          "repeated reconciliation reuses the same per-command streams without global draws");
    for (size_t i = 0; i < replayWeaponChoices.size(); ++i)
        check(replayWeaponChoices[i] == liveWeaponChoices[i + 16], "repeated replay keeps animation alternatives stable");

    intermission = true;
    netPredictCommand(33, input(100));
    check(netPredictLocalSound(200, 4, 18) == 200 && cosmetic.state() == saved,
          "intermission rejects new cosmetic predictions without consuming the stream");
    intermission = false; client = false;
    netPredictCommand(33, input(100));
    check(netPredictLocalSound(200, 4, 18) == 200 && cosmetic.state() == saved,
          "offline prediction does not consume cosmetic randomness");
    check(randomseed == 0x12345678 && wrandomseed == 0x23456789 && randSeed == 0x34567890,
          "live prediction and replay leave every legacy RNG state untouched");
}

static int renderedLocalX()
{
    return predictedOld.x + int(int64_t(predicted.x - predictedOld.x) * netPredictLocalFraction() / 65536);
}

static void checkNativeWeaponFeedback()
{
    QAV shotgun{};
    shotgun.ticksPerFrame = 5;
    check(shotgun.FirstFrameAfter(-kTicsPerFrame) == 0 && shotgun.FirstFrameAfter(0) == 1,
          "an attack starts with QAV frame zero and does not play it again next tick");

    reset();
    auto shot = input(0);
    shot.buttonFlags.shoot2 = 1;
    netPredictCommand(1, shot);
    snapshot(0, 2, 0);
    check(replayWeaponCalls == 1 && netPredictGetStats().predictedSounds == 2,
          "a native weapon sound can be recorded only on the fresh local command");
    check(!netPredictSuppressSound(0, 412, 1, 2) && !netPredictSuppressSound(1, 411, 1, 2) &&
          !netPredictSuppressSound(0, 411, 2, 2) && !netPredictSuppressSound(0, 411, 1, -1),
          "replay, other emitters, other commands and other channels leave native echoes audible");
    check(netPredictSuppressSound(0, 411, 1, 2) && !netPredictSuppressSound(0, 411, 1, 2),
          "a native weapon sound consumes exactly one matching authoritative echo");

    netPredictCommand(2, shot);
    ++generations[0];
    check(!netPredictSuppressSound(0, 411, 2, 2), "a reused sprite slot does not consume an old native sound prediction");
}

static void checkLocalCameraReconciliation()
{
    reset();
    clockMs = 33;
    netPredictCommand(1, input(100));
    clockMs = 43;
    int const before = renderedLocalX();
    netPredictBeforeSnapshot(); sprite[0].x = 100; netPredictSnapshot(1, 2, false);
    check(netPredictGetStats().pendingCommands == 0 && netPredictGetStats().lastCorrection == 0,
          "localhost ACK can retire every command without a prediction error");
    check(before > 0 && before < 100 && renderedLocalX() == before,
          "zero-error ACK preserves the in-progress camera blend instead of jumping to its endpoint");
    clockMs = 48;
    netPredictBeforeSnapshot(); netPredictSnapshot(1, 3, false);
    check(predictedOld.x == 0 && renderedLocalX() > before && renderedLocalX() < 100,
          "repeated ACKs preserve camera progress within the local command interval");

    clockMs = 67; netPredictCommand(2, input(100)); clockMs = 77;
    int const pendingBefore = renderedLocalX();
    netPredictBeforeSnapshot(); netPredictSnapshot(1, 4, false);
    check(netPredictGetStats().pendingCommands == 1 && renderedLocalX() == pendingBefore && predictedOld.x == 100,
          "one pending command reconstructs the same camera endpoints during replay");
    clockMs = 100; netPredictCommand(3, input(100));
    clockMs = 133; netPredictCommand(4, input(100)); clockMs = 143;
    int const multipleBefore = renderedLocalX();
    netPredictBeforeSnapshot(); sprite[0].x = 200; netPredictSnapshot(2, 5, false);
    check(netPredictGetStats().pendingCommands == 2 && predictedOld.x == 300 && renderedLocalX() == multipleBefore,
          "multiple replayed commands preserve the final command's camera interpolation pair");

    netPredictBeforeSnapshot(); sprite[0].x = 390; netPredictSnapshot(4, 6, false);
    check(predicted.x == 390 && predictedOld.x == 300 && netPredictGetStats().lastCorrection == 10,
          "preserving the earlier endpoint still installs a real authoritative position correction");
    netPredictBeforeSnapshot(); sprite[0].x = 20000; netPredictSnapshot(4, 7, false);
    check(predictedOld.x == 20000 && predicted.x == 20000 && renderedLocalX() == 20000,
          "teleports snap both camera endpoints instead of blending across the map");
}

static void checkProjectilePrediction()
{
    reset();
    predictProjectiles = true;
    gViewInterpolate = 0;
    tspritetype missiles[3]{};
    auto projectileCount = [&]() {
        netPredictBeginRender();
        unsigned const count = netPredictProjectileSprites(missiles, 3);
        netPredictEndRender();
        return count;
    };
    auto twoShots = input(0);
    twoShots.buttonFlags.shoot2 = 1;

    netPredictCommand(1, twoShots);
    check(projectileCount() == 2 && missiles[0].y != missiles[1].y && sprite[0].x == 0,
          "shots from one command produce distinct render sprites without mutating the world");
    int const initialX = missiles[0].x;
    netPredictCommand(1, twoShots);
    check(projectileCount() == 2 && missiles[0].x == initialX,
          "a duplicate command neither spawns nor advances speculative shots");
    clockMs = 34;
    netPredictCommand(2, GINPUT{});
    check(projectileCount() == 2 && missiles[0].x > initialX && missiles[0].picnum > 100 && missiles[1].picnum == 100,
          "pending shots advance and step their visual sequences before the server ACK");
    int const advancedX = missiles[0].x;
    snapshot(0, 2, 0);
    check(projectileCount() == 2 && missiles[0].x == advancedX,
          "replaying still-pending commands preserves flight and does not duplicate shots");
    snapshot(1, 3, 0);
    check(projectileCount() == 0, "an ACK retires all speculative shots from that command");

    netPredictCommand(3, twoShots);
    check(projectileCount() == 2, "further unacknowledged shots still predict");
    rejectReplayedShots = true;
    snapshot(2, 4, 0);
    check(projectileCount() == 0, "a corrected weapon state can cancel a pending shot");
    netPredictCommand(4, twoShots);
    blockProjectiles = true;
    netPredictCommand(5, GINPUT{});
    check(projectileCount() == 0, "a collision ends the speculative flight");

    blockProjectiles = false;
    netPredictCommand(6, twoShots);
    intermission = true;
    snapshot(5, 5, 0);
    intermission = false;
    check(projectileCount() == 0, "intermission discards speculative projectiles");
    netPredictReset();
    snapshot(6, 6, 0);
    client = false;
    playback = true;
    netPredictCommand(7, twoShots);
    check(projectileCount() == 0, "packet playback emits no speculative projectiles");
}

static void setAuthoritativeProjectile(int index, int owner, int x, ProjectileKind kind = flare)
{
    sprite[index].index = index;
    sprite[index].statnum = kind.status;
    sprite[index].type = kind.type;
    sprite[index].owner = kMaxSprites | owner;
    sprite[index].x = x;
}

static tspritetype renderSprite(int index, bool latest = false)
{
    tspritetype rendered{};
    rendered.xyz = sprite[index].xyz;
    rendered.sectnum = sprite[index].sectnum;
    netPredictBeginRender(latest);
    netPredictInterpolateSprite(index, &rendered);
    netPredictEndRender();
    return rendered;
}

static void checkProjectileSnapshotCadence(ProjectileKind kind)
{
    reset();
    uint32_t nextTick = 2;
    int lastLocalX = 0, lastRemoteX = 0;
    for (uint32_t time = 0; time <= 600; ++time)
    {
        clockMs = time;
        if (time == (nextTick - 1) * 1000 / 30)
        {
            const int before = renderSprite(3).x;
            netPredictBeforeSnapshot();
            setAuthoritativeProjectile(3, 0, (nextTick - 1) * 100, kind);
            setAuthoritativeProjectile(4, 1, (nextTick - 1) * 100, kind);
            netPredictSnapshot(0, nextTick, false);
            if (nextTick == 2)
                check(renderSprite(3).x == 100, "a new authoritative projectile starts at its first available pose");
            if (time >= 200)
                check(std::abs(renderSprite(3).x - before) <= 1, "a packet arrival does not jump the confirmed local projectile");
            nextTick += nextTick % 3 == 2 ? 2 : 1;
        }
        if (time % 10 == 0)
        {
            const int localX = renderSprite(3).x, remoteX = renderSprite(4).x;
            if (time >= 200)
            {
                check(localX - lastLocalX >= 27 && localX - lastLocalX <= 33,
                      "confirmed local shots advance at a steady rate through alternating snapshot gaps");
                check(remoteX - lastRemoteX >= 27 && remoteX - lastRemoteX <= 33,
                      "observers also see steady flight through alternating snapshot gaps");
                check(localX > remoteX, "the shooter draws from the same clock one tick ahead of observers");
            }
            lastLocalX = localX;
            lastRemoteX = remoteX;
        }
    }
    check(renderSprite(3, true).x == sprite[3].x, "stepping to a snapshot uses its authoritative shot position");
}

static void checkProjectileHandoff(ProjectileKind kind)
{
    reset();
    predictProjectiles = true;
    predictedProjectileKind = kind;
    clockMs = 34;
    netPredictCommand(1, input(0));
    clockMs = 67;
    netPredictCommand(2, GINPUT{});
    clockMs = 84;
    tspritetype preview{};
    check(netPredictProjectileSprites(&preview, 1) == 1 && preview.x > 40, "an unacknowledged shot leads the server spawn");

    netPredictBeforeSnapshot();
    setAuthoritativeProjectile(3, 0, 40, kind);
    generations[3] = 1;
    netPredictSnapshot(1, 3, false);
    check(netPredictProjectileSprites(&preview, 1) == 0 && renderSprite(3).x == preview.x,
          "the first authoritative pose starts at the displayed preview without a second sprite");

    clockMs = 101;
    netPredictBeforeSnapshot();
    setAuthoritativeProjectile(3, 0, 80, kind);
    netPredictSnapshot(2, 4, false);
    clockMs = 118;
    check(renderSprite(3).x > preview.x, "the projectile continues moving while the first flight segment buffers");

    clockMs = 135;
    netPredictBeforeSnapshot();
    setAuthoritativeProjectile(3, 0, 8, kind);
    ++generations[3];
    netPredictSnapshot(2, 5, false);
    check(renderSprite(3).x == 8, "a reused projectile slot never inherits the previous launch's render correction");
}

static void checkPairedProjectileHandoff(bool ambiguous)
{
    reset();
    predictProjectiles = true;
    constexpr ProjectileKind napalm{kStatProjectile, kMissileFireballNapalm};
    predictedProjectileKind = napalm;
    clockMs = 34;
    auto akimbo = input(0);
    akimbo.buttonFlags.shoot2 = 1;
    netPredictCommand(1, akimbo);
    clockMs = 67;
    netPredictCommand(2, GINPUT{});
    clockMs = 84;
    tspritetype previews[2]{};
    check(netPredictProjectileSprites(previews, 2) == 2, "both launch lanes have a preview before acknowledgment");

    netPredictBeforeSnapshot();
    setAuthoritativeProjectile(3, 0, 40, napalm);
    setAuthoritativeProjectile(4, 0, 40, napalm);
    sprite[3].y = ambiguous ? 32 : 64;
    sprite[4].y = ambiguous ? 32 : 0;
    generations[3] = generations[4] = 1;
    netPredictSnapshot(1, 3, false);
    check(netPredictProjectileSprites(previews, 2) == 0, "confirmed paired shots replace their previews");
    auto const first = renderSprite(3), second = renderSprite(4);
    if (ambiguous)
        check(first.x == 40 && second.x == 40, "ambiguous generations use their authoritative poses");
    else
        check(first.x == previews[1].x && first.y == previews[1].y && second.x == previews[0].x && second.y == previews[0].y,
              "paired launches hand off by their flight lanes even when server sprite indices are reversed");
}

static void checkProjectilePortal(ProjectileKind kind)
{
    reset(0, 4);
    // Install a shot that crosses an ordinary portal, followed by a warp.
    auto place = [kind](uint32_t tick, int x, int sect) {
        netPredictBeforeSnapshot();
        setAuthoritativeProjectile(3, 0, x, kind);
        sprite[3].sectnum = sect;
        clockMs = (tick - 1) * 1000 / 30;
        netPredictSnapshot(0, tick, false);
    };
    place(2, 100, 0);
    place(3, 200, 0);
    place(4, 300, 1);
    place(5, 400, 1);
    clockMs += 8;
    const auto before = renderSprite(3);
    check(before.x > 200 && before.x < 250 && before.sectnum == 0,
          "missiles cross visible wall portals without skipping the earlier sector");
    clockMs += 17;
    const auto after = renderSprite(3);
    check(after.x > 250 && after.x < 300 && after.sectnum == 1,
          "the interpolated projectile sector changes as the missile crosses the wall");
    place(6, 750, 3);
    const auto warped = renderSprite(3);
    check(warped.x == 750 && warped.sectnum == 3, "projectile warps start a new authoritative motion");
}

static void checkDebrisPortal(int status, int type)
{
    reset(0, 4);
    sprite[3].index = 3;
    sprite[3].statnum = status;
    sprite[3].type = type;
    sprite[3].owner = -1;

    auto place = [](uint32_t tick, int x, int sect) {
        netPredictBeforeSnapshot();
        sprite[3].x = x;
        sprite[3].sectnum = sect;
        clockMs = (tick - 1) * 1000 / 30;
        netPredictSnapshot(0, tick, false);
    };
    place(2, 100, 0);
    place(3, 200, 0);
    place(4, 300, 1);
    place(5, 400, 1);
    place(6, 425, 1);

    clockMs = 178;
    const auto before = renderSprite(3);
    check(before.x > 200 && before.x < 250 && before.sectnum == 0,
          "debris remains in the earlier sector as it approaches a portal on the buffered clock");
    clockMs = 190;
    const auto after = renderSprite(3);
    check(after.x > 250 && after.x < 300 && after.sectnum == 1,
          "debris changes render sector when its interpolated position crosses the portal");
    check(sprite[3].x == 425 && sprite[3].sectnum == 1,
          "drawing interpolated debris leaves the newest authoritative sprite intact");

    place(7, 750, 3);
    const auto warped = renderSprite(3);
    check(warped.x == 750 && warped.sectnum == 3, "debris crossing disconnected sectors snaps to the new pose");
    ++generations[3];
    place(8, 780, 3);
    const auto replaced = renderSprite(3);
    check(replaced.x == 780 && replaced.sectnum == 3, "reused debris does not inherit the previous sprite's motion");
}

// Positions follow one constant velocity in server time. Snapshot arrivals
// alternate between two-tick and one-tick intervals, as at the default rate.
static void installRemoteSnapshot(uint32_t tick, uint32_t arrival, int wallX, int floorZ, bool discontinuity = false)
{
    netPredictBeforeSnapshot();
    int const elapsed = int(tick - 1);
    sprite[1].x = elapsed * 100;
    wall[0].x = wallX;
    sprite[1].ang = (-elapsed * 80) & 2047;
    gPlayer[1].zView = elapsed * 300;
    gPlayer[1].q16ang = fix16_from_int(sprite[1].ang);
    sector[0].floorz = floorZ;
    sprite[2].x = wallX + 128;
    sprite[2].z = floorZ - 256;
    sprite[2].ang = sprite[1].ang;
    clockMs = arrival;
    netPredictSnapshot(0, tick, discontinuity);
}

static void remoteSnapshot(uint32_t tick, uint32_t arrival, bool discontinuity = false)
{
    int const elapsed = int(tick - 1);
    installRemoteSnapshot(tick, arrival, elapsed * 100, elapsed * 1000, discontinuity);
}

struct RenderedWorld
{
    NetLagCompensationTime time;
    int spriteX, spriteAngle, wallX, floorZ;
    int riderX, riderZ, riderAngle;
    NetPlayerView observerView;
    bool hasObserverView;
};

static RenderedWorld renderWorld(bool useLatestSnapshot = false)
{
    netPredictBeginRender(useLatestSnapshot);
    tspritetype render = {};
    render.x = sprite[1].x;
    render.ang = sprite[1].ang;
    render.sectnum = sprite[1].sectnum;
    netPredictInterpolateSprite(1, &render);
    tspritetype rider = {};
    rider.x = sprite[2].x;
    rider.z = sprite[2].z;
    rider.ang = sprite[2].ang;
    netPredictInterpolateSprite(2, &rider);
    NetPlayerView observerView{};
    bool const hasObserverView = netPredictPlayerView(1, observerView);
    RenderedWorld const result = {netPredictViewTime(), render.x, render.ang, wall[0].x, sector[0].floorz,
        rider.x, rider.z, rider.ang, observerView, hasObserverView};
    netPredictEndRender();
    return result;
}

static bool sameViewTime(NetLagCompensationTime a, NetLagCompensationTime b)
{
    return a.tick == b.tick && a.fraction == b.fraction;
}

static void checkPausedPacketDemoPresentation()
{
    reset();
    client = false;
    playback = true;
    remoteSnapshot(3, 67);
    remoteSnapshot(4, 100);
    check(renderWorld().spriteX < 300, "playing demo can present a buffered snapshot");
    for (uint32_t elapsed : { 0u, 1000u })
    {
        clockMs = 100 + elapsed;
        auto const frame = renderWorld(true);
        check(sameViewTime(frame.time, { 4, 0 }) && frame.spriteX == 300 && frame.wallX == 300
              && frame.floorZ == 3000 && frame.hasObserverView && frame.observerView.position.x == 300,
              "paused demo presents the selected snapshot independently of render time");
    }
}

static void checkBufferedRemotePresentation()
{
    reset();
    check(sameViewTime(netPredictViewTime(), {1, 0}), "first snapshot provides a command time before the first render");
    remoteSnapshot(3, 67);
    clockMs = 80;
    auto const initial = renderWorld();
    check(initial.spriteX == 0 && sameViewTime(initial.time, {1, 0}), "startup holds the first pose while the buffer fills");
    remoteSnapshot(4, 100);
    remoteSnapshot(6, 167);
    check(sameViewTime(netPredictViewTime(), initial.time), "received snapshots do not change the last displayed time");

    // At 173 ms the displayed position is near tick 3.2, earlier than either
    // of the two newest snapshots. Resetting the local command clock must not
    // move the remote timeline.
    clockMs = 173;
    auto previous = renderWorld();
    check(previous.spriteX >= 208 && previous.spriteX <= 230 && previous.time.tick == 3,
          "remote pose draws from buffered history about three server ticks behind");
    netPredictCommand(1, input(100));
    auto const afterInput = renderWorld();
    check(afterInput.spriteX == previous.spriteX && sameViewTime(afterInput.time, previous.time),
          "local input does not restart the remote blend");

    constexpr std::array<uint32_t, 6> snapshotTicks = {{7, 9, 10, 12, 13, 15}};
    size_t nextSnapshot = 0;
    for (uint32_t frameTime = 183; frameTime <= 493; frameTime += 10)
    {
        if (nextSnapshot < snapshotTicks.size())
        {
            uint32_t const tick = snapshotTicks[nextSnapshot];
            uint32_t const arrival = ((tick - 1) * 1000 + 15) / 30;
            if (arrival <= frameTime)
            {
                remoteSnapshot(tick, arrival);
                ++nextSnapshot;
                check(sameViewTime(netPredictViewTime(), previous.time), "input retains the last rendered time between frames");
            }
        }
        clockMs = frameTime;
        int const newestSpriteX = sprite[1].x, newestWallX = wall[0].x, newestFloorZ = sector[0].floorz;
        auto const frame = renderWorld();
        int const step = frame.spriteX - previous.spriteX;
        check(step >= 28 && step <= 32, "remote motion advances evenly across alternating snapshot intervals");
        int const wholeTicks = int(frame.time.tick - 1);
        int const expectedX = wholeTicks * 100 + frame.time.fraction * 100 / 65536;
        int const expectedZ = wholeTicks * 1000 + frame.time.fraction * 1000 / 65536;
        int const expectedAngle = (-(wholeTicks * 80 + frame.time.fraction * 80 / 65536)) & 2047;
        check(std::abs(frame.spriteX - expectedX) <= 1 && std::abs(frame.wallX - expectedX) <= 1 &&
              std::abs(frame.floorZ - expectedZ) <= 1 &&
              std::abs(((frame.spriteAngle - expectedAngle + 1024) & 2047) - 1024) <= 1,
              "remote sprite, facing and world geometry match the command's rendered time");
        int const expectedViewZ = wholeTicks * 300 + frame.time.fraction * 300 / 65536;
        check(frame.hasObserverView && frame.observerView.position.x == frame.spriteX &&
              std::abs(frame.observerView.position.z - expectedViewZ) <= 1,
              "observed-player camera uses the same server pose as the remote sprite");
        check(sprite[1].x == newestSpriteX && wall[0].x == newestWallX && sector[0].floorz == newestFloorZ,
              "rendering leaves sprites and restores world geometry at their authoritative positions");
        previous = frame;
    }

    clockMs = 1500;
    auto const stopped = renderWorld();
    check(stopped.spriteX == sprite[1].x && stopped.wallX == wall[0].x && stopped.floorZ == sector[0].floorz &&
          sameViewTime(stopped.time, {15, 0}), "presentation stops at the newest snapshot instead of extrapolating");

    remoteSnapshot(16, 1501);
    gViewInterpolate = 0;
    auto const unbuffered = renderWorld();
    check(unbuffered.spriteX == sprite[1].x && !unbuffered.hasObserverView && sameViewTime(unbuffered.time, {16, 0}),
          "disabling interpolation reports and displays the newest snapshot");
    netPredictReset();
    check(sameViewTime(netPredictViewTime(), {0, 0}), "session reset discards the previous rendered command time");
}

static void checkFastGeometryPresentation()
{
    reset();
    constexpr int wallStep = 2750, floorStep = 22000;
    constexpr int wallJump = 10000, floorJump = 100000;
    auto snapshot = [&](uint32_t tick, uint32_t arrival, bool afterJump = false)
    {
        int const elapsed = int(tick - 1);
        installRemoteSnapshot(tick, arrival, elapsed * wallStep + (afterJump ? wallJump : 0),
                              elapsed * floorStep + (afterJump ? floorJump : 0));
    };
    auto checkBufferedPosition = [&](RenderedWorld const &frame, bool afterJump = false)
    {
        auto expected = [&](int step, int jump)
        {
            return int(frame.time.tick - 1) * step + frame.time.fraction * step / 65536 + (afterJump ? jump : 0);
        };
        check(std::abs(frame.wallX - expected(wallStep, wallJump)) <= 1, "fast wall motion follows the buffered clock");
        check(std::abs(frame.floorZ - expected(floorStep, floorJump)) <= 1, "fast floor motion follows the buffered clock");
        check(frame.riderX - frame.wallX == 128, "fast riders stay aligned with moving walls in the buffered view");
        check(frame.riderZ - frame.floorZ == -256, "fast riders stay aligned with the moving floor in the buffered view");
        check(frame.riderAngle == frame.spriteAngle, "rider facing uses the same buffered time as its position");
    };

    // Each one- or two-tick displacement stays below the snap threshold,
    // while the total distance across the render buffer can exceed it.
    snapshot(3, 67);
    snapshot(4, 100);
    snapshot(6, 167);
    snapshot(7, 200);
    for (uint32_t frameTime : {200u, 220u, 240u})
    {
        clockMs = frameTime;
        checkBufferedPosition(renderWorld());
        check(wall[0].x == 6 * wallStep && sector[0].floorz == 6 * floorStep, "fast geometry restores the authoritative position");
        check(sprite[2].x == wall[0].x + 128 && sprite[2].z == sector[0].floorz - 256,
              "drawing a fast rider leaves its authoritative pose intact");
    }

    snapshot(9, 267, true);
    auto const snapped = renderWorld();
    check(snapped.time.tick < 9 && snapped.wallX == wall[0].x && snapped.floorZ == sector[0].floorz,
          "an abrupt geometry jump snaps before the buffered clock catches up");
    check(snapped.riderX == sprite[2].x && snapped.riderZ == sprite[2].z,
          "a discontinuous rider jump skips the old motion");

    snapshot(10, 300, true);
    auto const catchingUp = renderWorld();
    check(catchingUp.time.tick < 9 && catchingUp.wallX == snapped.wallX && catchingUp.floorZ == snapped.floorZ &&
          catchingUp.riderX == snapped.riderX && catchingUp.riderZ == snapped.riderZ,
          "geometry and rider hold the first post-jump pose while the clock catches up");
    snapshot(12, 367, true);
    clockMs = 390;
    auto const resumed = renderWorld();
    check(resumed.time.tick >= 9 && resumed.time.tick < 12, "render clock reaches the new geometry segment");
    checkBufferedPosition(resumed, true);
}

static void checkRemoteDiscontinuities()
{
    reset();
    remoteSnapshot(3, 67);
    remoteSnapshot(4, 100);
    remoteSnapshot(6, 167);
    clockMs = 183;
    auto const beforeLocalTeleport = renderWorld();
    netPredictBeforeSnapshot();
    sprite[0].x = 20000;
    sprite[1].x = 600;
    wall[0].x = 600;
    sector[0].floorz = 6000;
    clockMs = 200;
    netPredictSnapshot(0, 7, false);
    auto const afterLocalTeleport = renderWorld();
    check(predicted.x == 20000 && predictedOld.x == 20000, "local teleport snaps prediction");
    check(afterLocalTeleport.spriteX > beforeLocalTeleport.spriteX && afterLocalTeleport.spriteX < 400 &&
          afterLocalTeleport.wallX == afterLocalTeleport.spriteX,
          "local teleport preserves remote sprite and geometry history");

    intermission = true;
    auto const ended = renderWorld();
    check(ended.spriteX == 600 && ended.wallX == 600 && ended.floorZ == 6000,
          "intermission renders final authoritative world positions");
    intermission = false;

    ++generations[1];
    auto const reused = renderWorld();
    check(reused.spriteX == 600, "reused entity slot snaps across generation change");

    remoteSnapshot(9, 267, true);
    auto const resetFrame = renderWorld();
    check(resetFrame.spriteX == 800 && resetFrame.wallX == 800 && resetFrame.floorZ == 8000 &&
          sameViewTime(resetFrame.time, {9, 0}), "whole-world discontinuity snaps to the new snapshot and resets presentation time");

    netPredictBeforeSnapshot();
    sprite[1].x = 20000;
    clockMs = 367;
    netPredictSnapshot(0, 12, false);
    clockMs = 383;
    auto const warped = renderWorld();
    check(warped.spriteX == 20000 && warped.hasObserverView && warped.observerView.position.x == 20000,
          "remote teleport snaps both the sprite and watched camera");
}

static void checkObservedCameraCrossesSectors()
{
    reset(0, 4);
    remoteSnapshot(3, 67);
    sprite[1].sectnum = 1;
    remoteSnapshot(4, 100);
    sprite[1].sectnum = 2;
    remoteSnapshot(6, 167);

    clockMs = 178;
    auto frame = renderWorld();
    check(frame.hasObserverView && frame.observerView.position.x > 200 && frame.observerView.position.x < 250 &&
          frame.observerView.sector == 0 && frame.spriteX == 500,
          "watched camera approaches the doorway while sprite interpolation preserves the newest sector list");
    clockMs = 190;
    frame = renderWorld();
    check(frame.hasObserverView && frame.observerView.position.x > 250 && frame.observerView.position.x < 300 &&
          frame.observerView.sector == 1 && sprite[1].sectnum == 2,
          "watched camera crosses into its interpolated sector without changing authoritative sprite state");

    remoteSnapshot(7, 200);
    clockMs = 255;
    frame = renderWorld();
    check(frame.hasObserverView && frame.observerView.position.x > 450 && frame.observerView.position.x < 500 &&
          frame.observerView.sector == 2, "watched camera can traverse multiple portals within its buffered history");
    sprite[1].sectnum = 3;
    remoteSnapshot(9, 267);
    frame = renderWorld();
    check(frame.hasObserverView && frame.observerView.position.x == 800 && frame.observerView.sector == 3,
          "a short warp between disconnected sectors snaps the watched camera to the new pose");
}

static void checkArrivalJitterDoesNotShiftCamera()
{
    reset();
    remoteSnapshot(3, 67);
    remoteSnapshot(4, 100);
    remoteSnapshot(6, 167);
    clockMs = 260;
    auto const before = renderWorld();
    remoteSnapshot(7, 260); // 60 ms late, still within the existing buffer.
    auto const after = renderWorld();
    check(before.hasObserverView && after.hasObserverView && after.observerView.position.x == before.observerView.position.x,
          "a late snapshot does not shift the displayed camera immediately");
    clockMs = 270;
    auto const next = renderWorld();
    int const step = next.observerView.position.x - after.observerView.position.x;
    check(next.hasObserverView && step >= 28 && step <= 32, "camera keeps moving at an even pace after a late arrival");
}

int main()
{
    checkCosmeticRandom();
    checkPredictedCosmetics();
    checkNativeWeaponFeedback();
    checkLocalCameraReconciliation();
    checkProjectilePrediction();
    static constexpr ProjectileKind flights[] = {
        flare, {kStatProjectile, kMissileFlareAlt}, {kStatProjectile, kMissileFireballNapalm},
        {kStatProjectile, kMissileTeslaRegular}, {kStatProjectile, kMissileTeslaAlt},
        {kStatProjectile, kMissileFlameSpray}, {kStatProjectile, kMissileLifeLeechRegular},
        {kStatThing, kThingNapalmBall}, {kStatThing, kThingArmedTNTBundle}, {kStatThing, kThingArmedSpray},
        {kStatThing, kThingArmedProxBomb}, {kStatThing, kThingArmedRemoteBomb}, {kStatThing, kThingDroppedLifeLeech},
    };
    for (auto const kind : flights)
    {
        checkProjectileSnapshotCadence(kind);
        checkProjectileHandoff(kind);
        checkProjectilePortal(kind);
    }
    checkPairedProjectileHandoff(false);
    checkPairedProjectileHandoff(true);
    checkDebrisPortal(kStatFX, FX_18); // Glass shard
    checkDebrisPortal(kStatThing, kThingBloodBits);
    checkBufferedRemotePresentation();
    checkFastGeometryPresentation();
    checkPausedPacketDemoPresentation();
    checkRemoteDiscontinuities();
    checkObservedCameraCrossesSectors();
    checkArrivalJitterDoesNotShiftCamera();
    picanm[100].num = 3; picanm[104].num = 2;
    check(viewAnimatedTile(100, 2) == 107, "ordinary chained sprite animation preserves artwork");
    check(viewAnimatedTile(kMaxTiles-1, 0) == kMaxTiles-1 && viewAnimatedTile(kMaxTiles-1, 1) == -1,
          "animation at final tile cannot walk beyond array");
    picanm[kMaxTiles-2].num = 255;
    check(viewAnimatedTile(kMaxTiles-2, 1) == -1 && viewAnimatedTile(0, 0x7fffffff) == -1 &&
          viewAnimatedTile(-1, 0) == -1, "untrusted animation counts/asset steps bounded before indexing");
    reset();
    netPredictCommand(1, input(10)); netPredictCommand(2, input(10)); netPredictCommand(3, input(10));
    check(predicted.x == 30 && sprite[0].x == 0, "movement is immediate and authoritative state untouched");
    netPredictCommand(3, input(500)); netPredictCommand(2, input(500));
    check(predicted.x == 30 && liveWeaponCalls == 3, "duplicate/out-of-order command has no movement or feedback");
    check(!netPredictSuppressSound(1, 123, 1), "another player's sound never suppressed");
    check(netPredictSuppressSound(0, 123, 1) && !netPredictSuppressSound(0, 123, 1), "one authoritative sound echo consumes exactly one prediction");
    check(!netPredictSuppressSound(0, 124, 2) && !netPredictSuppressSound(0, 123, 99), "unpredicted sound/command remains audible");
    netPredictLocalSound(200, 4, 18);
    check(!netPredictSuppressSound(0, 202, 3, -1) && !netPredictSuppressSound(0, 204, 3, 18),
          "predicted variants never suppress unrelated channels or sound IDs");
    check(netPredictSuppressSound(0, 203, 3, 18) && !netPredictSuppressSound(0, 200, 3, 18),
          "authoritative random QAV variant consumes one equivalent prediction");
    snapshot(1, 2, 10);
    check(predicted.x == 30 && netPredictGetStats().pendingCommands == 2, "ACK removes only executed commands then replays suffix");
    check(replayWeaponCalls == 2 && liveWeaponCalls == 3 && netPredictGetStats().predictedSounds == 4, "reconciliation feedback is marked replay");
    snapshot(1, 3, 4);
    check(predicted.x == 24 && netPredictGetStats().lastCorrection == 6, "authoritative correction plus pending movement");
    snapshot(3, 4, 18);
    check(predicted.x == 18 && netPredictGetStats().pendingCommands == 0, "fully acknowledged history retires");
    reset(0xfffffffdu);
    for (uint32_t seq : {0xfffffffeu, 0xffffffffu, 0u, 1u}) netPredictCommand(seq, input(10));
    snapshot(0xffffffffu, 2, 20);
    check(predicted.x == 40 && netPredictGetStats().pendingCommands == 2, "sequence wrap keeps newer inputs 0 and 1");
    reset();
    for (uint32_t seq = 1; seq <= 257; ++seq) netPredictCommand(seq, input(10));
    check(netPredictGetStats().historyOverflows == 1 && netPredictGetStats().pendingCommands == 256 && predicted.x == 2560,
          "bounded overflow stops speculative replay of incomplete history");
    snapshot(1, 2, 10);
    check(predicted.x == 2570 && netPredictGetStats().pendingCommands == 256, "prediction recovers once ACK closes history gap");
    reset();
    netPredictCommand(1, input(10)); netPredictCommand(2, input(10));
    intermission = true;
    check(!netPredictActive(), "intermission disables predicted movement and weapon presentation");
    netPredictCommand(3, input(100));
    netPredictLocalSound(124);
    check(predicted.x == 20 && liveWeaponCalls == 2 && netPredictGetStats().predictedSounds == 2,
          "held movement/fire and direct sound feedback cannot predict during intermission");
    snapshot(1, 2, 10);
    check(predicted.x == 10 && replayWeaponCalls == 0 && netPredictGetStats().pendingCommands == 0,
          "final snapshot discards unacknowledged commands instead of replaying past match end");
    netPredictCommand(4, input(100));
    snapshot(1, 3, 10);
    check(predicted.x == 10 && replayWeaponCalls == 0 && liveWeaponCalls == 2 && netPredictLocalFraction() == 65536,
          "repeated intermission snapshots remain at final authoritative position");
    intermission = false;
    check(!netPredictSuppressSound(0, 123, 2), "intermission discards predicted sound suppression history");
    reset();
    netPredictCommand(1, input(10));
    check(netPredictActive() && predicted.x == 10 && liveWeaponCalls == 1,
          "new map reset resumes prediction with fresh command sequence");
    client = false; playback = true;
    check(netPredictActive(), "packet demo uses snapshot presentation");
    playback = false;
    check(!netPredictActive(), "offline and legacy demo paths stay independent");
    netPredictReset(); check(!netPredictActive() && netPredictGetStats().commands == 0, "session reset clears prediction history");
    std::puts("prediction: cosmetic RNG isolation/variation, stable animation replay, ACK/replay, wrap, correction, overflow recovery, feedback dedup, speculative projectiles, intermission freeze, buffered interpolation, generation, teleport passed");
}
