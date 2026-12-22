// SPDX-License-Identifier: GPL-2.0-or-later
// Tests use the production codec and graph validator directly. The game-only
// capture/apply integration is discarded by linker section GC.
#include "../../source/rr/src/rnet_snapshot.cpp"
#include "rnet_projectile_motion.h"
#include <cstdio>
#include <cstdlib>

int32_t APLAYER = 1405;
int32_t BOLT1 = BOLT1__STATIC;
int32_t BOUNCEMINE = BOUNCEMINE__STATIC;
int32_t GREENSLIME = GREENSLIME__STATIC;
int32_t HEAVYHBOMB = HEAVYHBOMB__STATIC;
int32_t MORTER = MORTER__STATIC;
int32_t SIDEBOLT1 = SIDEBOLT1__STATIC;
int32_t TRIPBOMB = TRIPBOMB__STATIC;
int32_t g_gameType = GAMEFLAG_DUKE;
int32_t g_scriptSize;
tiledata_t g_tile[MAXTILES];
int32_t PISTOL_WEAPON = PISTOL_WEAPON__STATIC;
int32_t SHOTGUN_WEAPON = SHOTGUN_WEAPON__STATIC;
int16_t numsectors, numwalls;
sectortype sector[MAXSECTORS + M32_FIXME_SECTORS];
walltype wall[MAXWALLS + M32_FIXME_WALLS];
spritetype sprite[MAXSPRITES];
actor_t actor[MAXSPRITES];
#ifdef USE_STRUCT_TRACKERS
uint32_t sectorchanged[MAXSECTORS + M32_FIXME_SECTORS];
uint32_t wallchanged[MAXWALLS + M32_FIXME_WALLS];
uint32_t spritechanged[MAXSPRITES];
#endif

namespace
{
unsigned assertions = 0;
void require(bool good, const char* why)
{
    ++assertions;
    if (!good) { fprintf(stderr,"snapshot test failed: %s\n",why); std::exit(1); }
}
std::unique_ptr<rnet::World> world()
{
    auto w = std::unique_ptr<rnet::World>(new rnet::World);
    w->sectorCount = 1; w->wallCount = 4; w->multimode = 1; w->scriptSize = 32;
    w->g_curViewscreen = -1;
    w->sectors.resize(1); w->sectors[0].wallnum = 4;
    w->sectors[0].floorz = 16384;
    w->walls.resize(4);
    for (int i = 0; i < 4; ++i)
    {
        auto& v = w->walls[i]; v.point2 = (i+1)%4;
        v.nextwall = v.nextsector = -1;
        v.x = (i == 1 || i == 2) ? 4096 : 0; v.y = i >= 2 ? 4096 : 0;
    }
    w->sprites.resize(MAXSPRITES);
    for (auto& s : w->sprites) { s.sectnum = MAXSECTORS; s.statnum = MAXSTATUS; }
    auto& s = w->sprites[0]; s.sectnum = 0; s.statnum = STAT_PLAYER; s.picnum = APLAYER;
    s.owner = 0; s.x = s.y = 2048; s.z = 8192;
    w->actors.resize(MAXSPRITES); w->extensions.resize(MAXSPRITES);
    w->wallBlend.resize(4); w->wallLink.assign(8,-1); w->sectorBunch.assign(2,-1);
    auto& p = w->players[0]; p.playing = 1; p.state.i = 0; p.state.cursectnum = 0;
    p.state.curr_weapon = 1; p.state.last_weapon = -1; p.state.ammo_amount[1] = 42;
    p.state.pos.x = s.x; p.state.pos.y = s.y; p.state.pos.z = s.z;
    p.state.drug_aspect = -32768; p.state.noise_x = INT32_MIN; p.state.noise_y = INT32_MAX;
    p.state.gotweapon = 0x12345678u;
    Bstrcpy(p.name,"Duke01");
    rnet::GameVar v; v.id = 3; v.values = {-13};
    w->vars.push_back(v); w->varCount = 1;
    rnet::Quote q; q.id = 4; Bstrcpy(q.text,"Authoritative quote");
    w->quotes.push_back(q); w->quoteCount = 1;
    return w;
}
std::vector<uint8_t> encode(rnet::World& w)
{
    std::vector<uint8_t> bytes;
    rnet::Writer writer{bytes};
    require(rnet::archive(writer,w),"fixture encoding");
    return bytes;
}
void rejected(rnet::World& w,const char* why)
{
    std::string error;
    require(!rnet::validate(encode(w),error),why);
    require(!error.empty(),"rejections have diagnostics");
}

void testCompactSnapshots()
{
    auto w = world();
    constexpr int highSlot = MAXSPRITES - 1;
    constexpr int deletedSlot = 15;
    w->sprites[highSlot].sectnum = 0;
    w->sprites[highSlot].statnum = STAT_NETALLOC;
    w->sprites[deletedSlot].x = -42;
    w->actors[deletedSlot].t_data[1] = -55;
    w->extensions[deletedSlot].alpha = 0.5f;

    rnet::GameVar sparse;
    sparse.id = 4;
    sparse.kind = 2;
    sparse.values.assign(MAXSPRITES, 9);
    sparse.values[deletedSlot] = -77;
    sparse.values[highSlot - 1] = 123;
    w->vars.push_back(sparse);
    auto dense = std::move(sparse);
    dense.id = 5;
    for (int i = 0; i < MAXSPRITES; ++i) dense.values[i] = i;
    w->vars.push_back(std::move(dense));
    w->varCount = w->vars.size();

    auto const compact = encode(*w);
    std::string error;
    auto decoded = std::make_unique<rnet::World>();
    require(rnet::decode(compact, *decoded, error), "decode compact sprite and actor variables");
    require(decoded->sprites[highSlot].statnum == STAT_NETALLOC, "compact snapshot keeps high sprite indices");
    require(decoded->sprites[highSlot - 1].statnum == MAXSTATUS && decoded->sprites[highSlot - 1].sectnum == MAXSECTORS,
            "omitted sprite slots stay free");
    require(decoded->sprites[deletedSlot].statnum == MAXSTATUS && decoded->actors[deletedSlot].t_data[1] == -55,
            "compact snapshot retains deleted-slot state");
    w->version = decoded->version = rnet::DenseVersion;
    auto const legacy = encode(*w);
    require(compact.size() < legacy.size() / 10, "compact snapshot omits unused sprite records");
    require(encode(*decoded) == legacy, "compact snapshot preserves the dense canonical fields");
    require(rnet::decode(legacy, *decoded, error), "decode snapshots from older packet demos");

    std::vector<uint8_t> records;
    rnet::Writer writer{records};
    uint16_t count = 2, slot = highSlot;
    writer(count);
    writer(slot);
    rnet::spriteRecord(writer, *w, slot);
    writer(slot);
    require(writer.finish(), "encode malformed sprite records");
    rnet::Reader reader{records};
    rnet::compactSprites(reader, *decoded);
    require(!reader.ok, "reject duplicate sprite indices");
}

void testHorizontalPortals()
{
    auto w = world();
    w->sectorCount = 2;
    w->wallCount = 8;
    w->sectors.resize(w->sectorCount, w->sectors[0]);
    w->sectors[1].wallptr = 4;
    w->walls.resize(w->wallCount);
    w->wallBlend.resize(w->wallCount);
    w->wallLink.resize(2 * w->wallCount, -1);
    w->sectorBunch.resize(2 * w->sectorCount, -1);
    for (int i = 0; i < 4; ++i)
    {
        w->walls[4 + i] = w->walls[i];
        w->walls[4 + i].x += 4096;
        w->walls[4 + i].point2 += 4;
    }

    w->walls[1].nextwall = 7; w->walls[1].nextsector = 1;
    w->walls[7].nextwall = 2; w->walls[7].nextsector = 0;
    w->walls[2].nextwall = 7; w->walls[2].nextsector = 1;
    std::string error;
    require(rnet::validate(encode(*w), error), "bounded directed horizontal portal");

    w->walls[1].nextsector = 0;
    auto decoded = std::make_unique<rnet::World>();
    require(rnet::decode(encode(*w), *decoded, error) && decoded->walls[1].nextwall == 7 &&
            decoded->walls[1].nextsector == 0, "portal preserves independently authored links");

    w->walls[1].nextwall = w->wallCount;
    rejected(*w, "portal nextwall beyond loaded walls");
    w->walls[1].nextwall = -1;
    rejected(*w, "portal with destination sector only");
    w->walls[1].nextwall = 7;
    w->walls[1].nextsector = w->sectorCount;
    rejected(*w, "portal nextsector beyond loaded sectors");
    w->walls[1].nextsector = -1;
    rejected(*w, "portal with destination wall only");
    w->walls[1].nextsector = 0;

    w->walls[7].nextwall = w->walls[7].nextsector = -1;
    rejected(*w, "portal must not target a solid wall");
}

void testTwoWallSector()
{
    auto w = world();
    w->sectorCount = 3;
    w->wallCount = 10;
    w->sectors.resize(w->sectorCount, w->sectors[0]);
    w->walls.resize(w->wallCount);
    w->wallBlend.resize(w->wallCount);
    w->wallLink.resize(2 * w->wallCount, -1);
    w->sectorBunch.resize(2 * w->sectorCount, -1);

    w->sectors[1].wallptr = 4;
    for (int i = 0; i < 4; ++i)
    {
        auto& next = w->walls[4 + i];
        next = w->walls[i];
        next.x += 4096;
        next.point2 += 4;
    }
    w->walls[1].nextwall = 7; w->walls[1].nextsector = 1;
    w->walls[7].nextwall = 1; w->walls[7].nextsector = 0;

    // The collapsed sector shares the edge between two ordinary sectors.
    auto& collapsed = w->sectors[2];
    collapsed.wallptr = 8;
    collapsed.wallnum = 2;
    collapsed.ceilingz = collapsed.floorz = 8192;
    w->walls[8] = w->walls[7]; w->walls[8].point2 = 9;
    w->walls[9] = w->walls[1]; w->walls[9].point2 = 8;

    std::string error;
    require(rnet::validate(encode(*w), error), "two-wall sector alongside a reciprocal portal");

    w->walls[8].point2 = 8;
    w->walls[9].point2 = 9;
    rejected(*w, "two-wall sector must form one cycle");
    w->walls[8].point2 = 9;
    w->walls[9].point2 = 8;

    w->walls[2].nextwall = 6; w->walls[2].nextsector = 1;
    w->walls[6].nextwall = 2; w->walls[6].nextsector = 0;
    w->walls[9].nextwall = 6;
    require(rnet::validate(encode(*w), error), "two-wall sector with independent directed links");

    w->walls[9].nextwall = 7;
    w->walls[1].nextwall = 8; w->walls[1].nextsector = 2;
    w->walls[7].nextwall = 9; w->walls[7].nextsector = 2;
    require(rnet::validate(encode(*w), error), "two-wall sector with reciprocal portals");

    w->walls[7].nextwall = w->walls[7].nextsector = -1;
    w->walls[9].nextwall = w->walls[9].nextsector = -1;
    require(rnet::validate(encode(*w), error), "two-wall sector with a reciprocal portal and a solid wall");

    w->walls[1].nextwall = w->walls[1].nextsector = -1;
    w->walls[8].nextwall = w->walls[8].nextsector = -1;
    require(rnet::validate(encode(*w), error), "two-wall sector with solid walls");
}

void stagePresentationWorld(const rnet::World& w)
{
    numsectors = int16_t(w.sectorCount);
    numwalls = int16_t(w.wallCount);
    Bmemcpy(sector, w.sectors.data(), sizeof(usectortype)*numsectors);
    Bmemcpy(wall, w.walls.data(), sizeof(uwalltype)*numwalls);
    Bmemcpy(sprite, w.sprites.data(), sizeof(uspritetype)*MAXSPRITES);
    std::copy(w.actors.begin(), w.actors.end(), actor);
}

void testGeometryInterpolation(rnet::World& w)
{
    auto requireLatestGeometry = [&w](const char* description)
    {
        require(sector[0].ceilingz == w.sectors[0].ceilingz && sector[0].floorz == w.sectors[0].floorz &&
                wall[0].x == w.walls[0].x && wall[0].y == w.walls[0].y, description);
    };

    stagePresentationWorld(w);
    w.sectors[0].ceilingz = 1024;
    w.sectors[0].floorz = 20480;
    w.walls[0].x = 800;
    w.walls[0].y = -400;
    w.walls[0].cstat = 1;
    rnet::captureWorldMotion(w, true);
    stagePresentationWorld(w);
    requireLatestGeometry("snapshot geometry unchanged outside rendering");
#ifdef USE_STRUCT_TRACKERS
    auto const oldSectorRevision = sectorchanged[0];
    auto const oldWallRevision = wallchanged[0];
#endif
    {
        rnet::WorldInterpolation geometry(32768, true);
        require(sector[0].ceilingz == 512 && sector[0].floorz == 18432, "interpolate ceiling and floor heights");
        require(wall[0].x == 400 && wall[0].y == -200 && wall[0].cstat == 1, "interpolate wall positions only");
#ifdef USE_STRUCT_TRACKERS
        require(sectorchanged[0] > oldSectorRevision && wallchanged[0] > oldWallRevision, "invalidate cached render geometry");
#endif
    }
    requireLatestGeometry("restore snapshot geometry after rendering");

    w.walls[0].x = INT32_MIN;
    stagePresentationWorld(w);
    w.walls[0].x = INT32_MAX - 1;
    rnet::captureWorldMotion(w, true);
    stagePresentationWorld(w);
    {
        rnet::WorldInterpolation geometry(32768, true);
        require(wall[0].x == -1, "interpolate extreme coordinates without overflow");
        geometry.restore();
        requireLatestGeometry("restore snapshot geometry explicitly");
    }

    w.sectors[0].floorz += 1024;
    rnet::captureWorldMotion(w, false);
    stagePresentationWorld(w);
    {
        rnet::WorldInterpolation geometry(32768, true);
        requireLatestGeometry("display first snapshot directly");
    }

    w.sectors[0].floorz += 1024;
    w.walls[0].x = 0;
    for (int i = 0; i < w.wallCount; ++i)
        w.walls[i].point2 = (i+w.wallCount-1)%w.wallCount;
    rnet::captureWorldMotion(w, true);
    stagePresentationWorld(w);
    {
        rnet::WorldInterpolation geometry(32768, true);
        requireLatestGeometry("display changed topology directly");
    }
}

void testSectorRiderInterpolation()
{
    auto storage = world();
    auto& w = *storage;
    auto& pickup = w.sprites[1];
    pickup.sectnum = 0;
    pickup.statnum = STAT_DEFAULT;
    pickup.picnum = 25;
    pickup.xyz = { 1024, 2048, 15360 };
    pickup.ang = 1900;
    auto& monster = w.sprites[2];
    monster = pickup;
    monster.statnum = STAT_ZOMBIEACTOR;
    monster.picnum = GREENSLIME;
    w.sprites[3] = pickup;
    w.actors[1].bpos = pickup.xyz;
    w.actors[1].floorz = w.sectors[0].floorz;
    stagePresentationWorld(w);

    w.sectors[0].floorz += 4096;
    pickup.z += 4096;
    w.actors[1].bpos.z += 3072;
    w.actors[1].floorz = w.sectors[0].floorz;
    monster.z += 4096;
    monster.x += 64;
    ++monster.picnum;
    w.actors[2].bpos.x = monster.x - 16;
    w.sprites[0].z += 4096;
    w.sprites[3].picnum = 26;
    w.sprites[3].z = 1024;
    w.sprites[4] = pickup;
    w.sprites[4].z = 2048;
    rnet::captureWorldMotion(w, true);
    stagePresentationWorld(w);
    {
        rnet::WorldInterpolation drawing(32768, true);
        require(sector[0].floorz - sprite[1].z == 1024 && sprite[1].z == 17408,
                "elevator pickup keeps its floor offset halfway through a snapshot");
        require(actor[1].bpos.z == sprite[1].z && actor[1].floorz == sector[0].floorz,
                "rider uses the snapshot pose for sprite and shadow drawing");
        require(sprite[2].z == 17408 && sprite[2].x == monster.x && actor[2].bpos.x == monster.x - 16,
                "an animated monster rides the elevator and keeps its horizontal movement history");
        require(sprite[0].z == w.sprites[0].z && sprite[3].z == 1024 && sprite[4].z == 2048,
                "player bodies, replaced sprites, and newly spawned sprites use their current poses");
    }
    require(sprite[1].z == pickup.z && actor[1].bpos.z == w.actors[1].bpos.z &&
            actor[1].floorz == w.actors[1].floorz, "restores the authoritative rider and its tick history");
    {
        rnet::WorldInterpolation drawing(65536, true);
        require(sprite[1].z == pickup.z && actor[1].bpos.z == pickup.z,
                "the end of the snapshot interval does not replay the rider's last tick");
    }
    {
        rnet::WorldInterpolation drawing(0, false);
        require(sprite[1].z == pickup.z && actor[1].bpos.z == w.actors[1].bpos.z,
                "disabled snapshot interpolation preserves sprite pose and tick history");
    }

    rnet::captureWorldMotion(w, true);
    {
        rnet::WorldInterpolation drawing(0, true);
        require(sprite[1].z == pickup.z && actor[1].bpos.z == pickup.z,
                "a stopped elevator's pickup stays settled with a stale tick position");
    }
    w.actors[1].bpos.z = pickup.z;

    for (auto& vertex : w.walls)
    {
        auto const oldX = vertex.x;
        vertex.x = 4096 - vertex.y + 1024;
        vertex.y = oldX - 512;
    }
    pickup.x = 4096 - pickup.y + 1024;
    pickup.y = 1024 - 512;
    pickup.ang = 364;
    w.actors[1].bpos.x = pickup.x;
    w.actors[1].bpos.y = pickup.y;
    ++w.actors[2].lasttransport;
    monster.x = 3900;
    rnet::captureWorldMotion(w, true);
    stagePresentationWorld(w);
    {
        rnet::WorldInterpolation drawing(32768, true);
        require(wall[0].x == 2560 && wall[0].y == -256 && sprite[1].x == 2048 && sprite[1].y == 1280,
                "rider shares the translating and rotating sector's snapshot phase");
        require(sprite[1].ang == 108 && actor[1].bpos.x == sprite[1].x && actor[1].bpos.y == sprite[1].y,
                "interpolate rider angle across the angle wrap and suppress tick interpolation");
        require(sprite[2].x == monster.x, "transported sprite skips interpolation across its jump");
        drawing.restore();
        require(sprite[1].x == pickup.x && sprite[1].y == pickup.y && sprite[1].ang == pickup.ang,
                "restores rider position and angle after drawing");
    }

    w.sectors[0].floorz += 4096;
    pickup.z += 4096;
    rnet::captureWorldMotion(w, false);
    stagePresentationWorld(w);
    {
        rnet::WorldInterpolation drawing(0, true);
        require(sprite[1].z == pickup.z && actor[1].bpos.z == w.actors[1].bpos.z,
                "first or discontinuous snapshots discard rider history");
    }
}

void testMovingSpriteInterpolation()
{
    auto storage = world();
    auto& w = *storage;
    auto& gib = w.sprites[1];
    gib.sectnum = 0;
    gib.statnum = STAT_MISC;
    gib.picnum = JIBS2__STATIC;
    gib.xyz = { 512, 1024, 8192 };
    w.sprites[2] = gib;
    w.sprites[2].statnum = STAT_ACTOR;
    w.sprites[2].picnum = LIZTROOP__STATIC;
    w.sprites[3] = gib;
    w.sprites[3].statnum = STAT_ACTOR;
    w.sprites[3].picnum = HEAVYHBOMB;
    w.sprites[4] = gib;
    w.sprites[5] = gib;
    w.sprites[5].z = INT32_MIN;
    stagePresentationWorld(w);

    gib.xyz = { 1024, 1280, 12288 };
    w.actors[1].bpos = { 896, 1216, 11264 };
    w.sprites[2].x = 1024;
    w.sprites[3].x = 1024;
    w.sprites[4].x = 1024;
    ++w.actors[4].lasttransport;
    w.sprites[5].z = INT32_MAX;
    rnet::captureWorldMotion(w, true);
    stagePresentationWorld(w);
    {
        rnet::WorldInterpolation drawing(32768, true);
        require(sprite[1].x == 768 && sprite[1].y == 1152 && sprite[1].z == 10240,
                "gib interpolates across the whole snapshot interval in a static room");
        require(actor[1].bpos.x == sprite[1].x && actor[1].bpos.y == sprite[1].y && actor[1].bpos.z == sprite[1].z,
                "snapshot pose suppresses a second interpolation over the last simulation tick");
        require(sprite[2].x == 768 && sprite[3].x == 1024,
                "moving actors interpolate regardless of geometry and bombs retain projectile presentation");
        require(sprite[4].x == 1024 && sprite[5].z == INT32_MAX,
                "transport and large jumps do not interpolate");
    }
    require(sprite[1].x == gib.x && sprite[1].y == gib.y && sprite[1].z == gib.z && actor[1].bpos.z == 11264,
            "gib position and last simulation tick pose are restored after drawing");
    {
        rnet::WorldInterpolation drawing(65536, true);
        require(sprite[1].z == gib.z && actor[1].bpos.z == gib.z,
                "waiting for the next snapshot does not replay gib travel");
    }
}

void testMovingSpriteRebase()
{
    auto storage = world();
    auto& w = *storage;
    auto& gib = w.sprites[1];
    gib.sectnum = 0;
    gib.statnum = STAT_MISC;
    gib.picnum = JIBS2__STATIC;
    gib.x = 512;
    rnet::captureWorldMotion(w, false);
    stagePresentationWorld(w);

    // Two ticks of travel followed by an update just one tick later.
    gib.x = 1024;
    rnet::captureWorldMotion(w, true, 65536, true);
    stagePresentationWorld(w);
    {
        rnet::WorldInterpolation drawing(65536, true, 32768);
        require(sprite[1].x == 768, "free sprite continues blending after the world clock has settled");
    }
    gib.x = 1280;
    rnet::captureWorldMotion(w, true, 32768, true);
    stagePresentationWorld(w);
    {
        rnet::WorldInterpolation drawing(32768, true, 0);
        require(sprite[1].x == 768, "one-tick snapshot resumes from the visible pose");
    }
    {
        rnet::WorldInterpolation drawing(32768, true, 32768);
        require(sprite[1].x == 1024, "sprite keeps its travel speed after a one-tick update");
    }

    gib.x = 1792;
    rnet::captureWorldMotion(w, true, 65536, true);
    stagePresentationWorld(w);
    {
        rnet::WorldInterpolation drawing(0, true, 32768);
        require(sprite[1].x == 1536, "sprite keeps its travel speed after a two-tick update");
    }
    w.actors[1].bpos.x = gib.x;
    rnet::captureWorldMotion(w, true, 32768, true);
    stagePresentationWorld(w);
    {
        rnet::WorldInterpolation drawing(0, true, 0);
        require(sprite[1].x == 1536, "stopped sprite finishes its interrupted travel without jumping");
    }
    require(sprite[1].x == gib.x, "rebased transition restores the authoritative pose");
}

void testWeaponInterpolation()
{
    initdivtables();
    DukePlayer_t lowering{};
    lowering.last_weapon = PISTOL_WEAPON;
    lowering.curr_weapon = SHOTGUN_WEAPON;
    lowering.weapon_pos = -6;
    rnet::WeaponMotion const initial{rnet::weaponPose(lowering), 0};

    auto bottom = lowering;
    bottom.weapon_pos = WEAPON_POS_LOWER;
    auto const drop = rnet::captureWeaponMotion(initial, lowering, bottom, true, 65536);
    auto const midDrop = rnet::interpolateWeapon(drop, rnet::weaponPose(bottom), 32768);
    require(midDrop.weapon == PISTOL_WEAPON && midDrop.drop == 58, "smooth skipped lowering poses with the old weapon");

    auto raising = bottom;
    raising.last_weapon = -1;
    raising.weapon_pos = WEAPON_POS_RAISE - 1;
    auto const handoff = rnet::captureWeaponMotion(drop, bottom, raising, true, 32768);
    auto const raisePose = rnet::weaponPose(raising);
    auto const handoffStart = rnet::interpolateWeapon(handoff, raisePose, 0);
    require(handoffStart.weapon == midDrop.weapon && handoffStart.drop == midDrop.drop, "keep displayed offset on packet arrival");
    auto const lastOld = rnet::interpolateWeapon(handoff, raisePose, 32767);
    auto const firstNew = rnet::interpolateWeapon(handoff, raisePose, 32768);
    require(lastOld.weapon == PISTOL_WEAPON && lastOld.drop == 99, "lower old weapon out of view before swapping");
    require(firstNew.weapon == SHOTGUN_WEAPON && firstNew.drop == 100, "start raising new weapon from the bottom");
    auto const midRaise = rnet::interpolateWeapon(handoff, raisePose, 49152);
    require(midRaise.weapon == SHOTGUN_WEAPON && midRaise.drop == 91, "smooth raising after the handoff");

    auto ready = raising;
    ready.weapon_pos = 0;
    auto const interrupted = rnet::captureWeaponMotion(handoff, raising, ready, true, 32767);
    auto const continued = rnet::interpolateWeapon(interrupted, rnet::weaponPose(ready), 0);
    require(continued.weapon == lastOld.weapon && continued.drop == lastOld.drop, "carry an unfinished handoff across another snapshot");

    ready.kickback_pic = 1;
    auto const firing = rnet::captureWeaponMotion(handoff, raising, ready, true, 32767);
    auto const shot = rnet::interpolateWeapon(firing, rnet::weaponPose(ready), 0);
    require(shot.weapon == SHOTGUN_WEAPON && shot.drop == 0, "show authoritative weapon immediately when firing");

    bottom.last_weapon = -1;
    rnet::WeaponMotion const holstered{rnet::weaponPose(bottom), 0};
    raising.weapon_pos = WEAPON_POS_RAISE;
    auto const unholster = rnet::captureWeaponMotion(holstered, bottom, raising, true, 65536);
    auto const hidden = rnet::interpolateWeapon(unholster, rnet::weaponPose(raising), 32768);
    require(hidden.weapon == SHOTGUN_WEAPON && hidden.drop == 90, "unholstering does not interpolate through a raised pose");
}

void testProjectileFlight()
{
    constexpr vec3_t origin{1000, 300, 2048}, velocity{120, -40, 32};
    const auto straight = rnet::projectileFlight(origin, velocity, origin);
    const auto halfway = straight.sample(0.5);
    require(halfway.x == 1060 && halfway.y == 280 && halfway.z == 2064,
            "confirmed projectiles advance continuously in all three axes");
    require(straight.sample(12).x == straight.sample(4).x, "projectile continuation stops after a bounded packet gap");
    require(straight.sample(6, 8).x == origin.x + 6 * velocity.x && straight.sample(12, 8).x == straight.sample(8, 8).x,
            "lower snapshot rates extend continuous flight to a longer bounded interval");

    // Alternate server snapshot spans and vary their arrival time without
    // changing the projectile speed on the server.
    struct Arrival { int tick; double time; };
    constexpr Arrival arrivals[] = {{1, 1.10}, {3, 3.00}, {4, 4.12}, {6, 6.04}, {7, 7.18}, {9, 9.02}};
    auto flight = straight;
    double previousArrival = 0;
    for (auto const &arrival : arrivals)
    {
        const auto displayed = flight.sample(arrival.time - previousArrival);
        const vec3_t authoritative{origin.x + arrival.tick * velocity.x, origin.y + arrival.tick * velocity.y,
                                   origin.z + arrival.tick * velocity.z};
        flight = rnet::projectileFlight(authoritative, velocity, displayed);
        const auto next = flight.sample(0);
        require(next.x == displayed.x && next.y == displayed.y && next.z == displayed.z,
                "new snapshots preserve the currently presented projectile position");
        const int advance = flight.sample(0.25).x - next.x;
        require(advance >= 24 && advance <= 36, "alternating snapshot spans do not stall or lurch the projectiles");
        previousArrival = arrival.time;
    }

    const vec3_t preview{origin.x + 200, origin.y - 65, origin.z + 50};
    const auto handoff = rnet::projectileFlight(origin, velocity, preview);
    require(handoff.sample(0).x == preview.x && handoff.sample(0).y == preview.y,
            "server confirmation starts at the predicted projectile pose");
    require(handoff.sample(1).x > preview.x, "an ahead-of-server preview continues forward through handoff");
}

void testTripbombActionValidation()
{
    auto w = world();
    auto& mine = w->sprites[1];
    auto& mineActor = w->actors[1];
    mine.picnum = TRIPBOMB;
    mine.statnum = STAT_STANDABLE;
    mine.sectnum = 0;
    mine.y = 30729;
    AC_ACTION_ID(mineActor.t_data) = mine.y;

    intptr_t script[32]{};
    g_scriptSize = ARRAY_SIZE(script);
    g_tile[TRIPBOMB].execPtr = script;
    g_tile[BOLT1].execPtr = script;

    std::string error;
    require(rnet::validate(encode(*w), error), "serialize an armed Duke tripbomb with its saved position");
    require(rnet::checkProgram(*w, error), "accept a Duke tripbomb's stored coordinate as native state");

    mine.statnum = STAT_ACTOR;
    require(!rnet::checkProgram(*w, error), "validate action offsets outside the native tripbomb status");
    mine.statnum = STAT_STANDABLE;
    g_gameType = GAMEFLAG_RR;
    require(!rnet::checkProgram(*w, error), "validate the same tile as a CON actor in Redneck Rampage");

    g_gameType = GAMEFLAG_DUKE;
    mine.picnum = BOLT1;
    require(!rnet::checkProgram(*w, error), "reject an invalid CON action on another standable tile");
    AC_ACTION_ID(mineActor.t_data) = 1;
    require(rnet::checkProgram(*w, error), "accept a valid CON action on another standable tile");

    g_tile[TRIPBOMB].execPtr = nullptr;
    g_tile[BOLT1].execPtr = nullptr;
    g_scriptSize = 0;
}
}

int main()
{
    auto w = world(); auto bytes = encode(*w);
    std::string error;
    require(rnet::validate(bytes,error),error.c_str());
    auto decoded = std::unique_ptr<rnet::World>(new rnet::World);
    require(rnet::decode(bytes,*decoded,error),"decode valid world");
    require(encode(*decoded) == bytes,"byte-exact portable roundtrip");
    require(decoded->players[0].state.ammo_amount[1] == 42,"authoritative HUD ammo");
    require(decoded->players[0].state.noise_x == INT32_MIN && decoded->players[0].state.noise_y == INT32_MAX,
            "signed 32-bit packed fields");
    require(decoded->players[0].state.drug_aspect == -32768,"unaligned RR state roundtrip");
    require(decoded->vars[0].values[0] == -13 && Bstrcmp(decoded->quotes[0].text,"Authoritative quote") == 0,
            "mutable CON render state");
    require(rnet::checkViewpoint(*decoded,0,error),"active local viewpoint");
    require(!rnet::checkViewpoint(*decoded,-1,error),"reject negative local viewpoint");
    require(!rnet::checkViewpoint(*decoded,MAXPLAYERS,error),"reject oversized local viewpoint");
    require(bytes[0] == 'R' && bytes[1] == 'N' && bytes[2] == 'S' && bytes[3] == '1',"LE magic");
    testCompactSnapshots();

    auto original = bytes;
    bytes.push_back(0); require(!rnet::validate(bytes,error),"reject trailing data");
    bytes = original; bytes[0] ^= 1; require(!rnet::validate(bytes,error),"reject incompatible magic");
    for (size_t n : {size_t(0),size_t(1),size_t(38),size_t(39),size_t(1200),original.size()-1})
    {
        bytes.assign(original.begin(),original.begin()+n);
        require(!rnet::validate(bytes,error),"reject truncated wire state");
    }
    w=world(); w->walls[0].point2=4; rejected(*w,"wall point outside array");
    w=world(); w->walls[0].point2=2; rejected(*w,"wall cycle with duplicate predecessor");
    testTwoWallSector();
    testHorizontalPortals();
    w=world(); w->sectors[0].wallptr=2; rejected(*w,"sector range outside wall array");
    w=world(); w->sprites[0].sectnum=1; rejected(*w,"sprite sector outside loaded world");
    w=world(); w->sprites[4].sectnum=0; rejected(*w,"inconsistent free-list membership");
    w=world(); w->sprites[0].owner=MAXSPRITES; rejected(*w,"sprite owner outside array");
    w=world(); w->sprites[0].owner=-1; w->sprites[0].yvel=MAXPLAYERS;
    rejected(*w,"ownerless APLAYER still requires a valid player slot");
    w=world(); w->sprites[0].picnum=0; w->sprites[0].yvel=MAXPLAYERS;
    rejected(*w,"player status still requires a valid player slot");
    w=world(); w->actors[0].t_data[4]=31; rejected(*w,"CON action extends beyond program");
    w=world(); w->players[0].state.i=MAXSPRITES; rejected(*w,"invalid player sprite reference");
    w=world(); w->players[0].state.curr_weapon=MAX_WEAPONS; rejected(*w,"invalid HUD weapon index");
    w=world(); w->players[0].state.kickback_pic=-1; rejected(*w,"negative HUD animation frame");
    w=world(); w->players[0].state.numloogs=65; rejected(*w,"invalid HUD loogie array count");
    w=world(); w->players[0].state.ftq=MAXQUOTES; rejected(*w,"invalid quote index");
    w=world(); w->players[0].name[31]='x'; rejected(*w,"unterminated player name");
    w=world(); w->g_cloudCnt=257; rejected(*w,"unbounded cloud count");
    w=world(); w->g_mirrorCount=1; w->g_mirrorWall[0]=4; rejected(*w,"invalid mirror reference");
    w=world(); w->wallLink[0]=4; rejected(*w,"invalid TROR wall reference");
    w=world(); w->sectorBunch[0]=0; rejected(*w,"invalid TROR bunch reference");
    w=world(); w->vars.push_back(w->vars[0]); w->varCount=2; rejected(*w,"duplicate gamevar id");
    w=world(); w->quotes[0].text[MAXQUOTELEN-1]='x'; rejected(*w,"unterminated CON quote");
    w=world(); w->extensions[0].alpha=std::numeric_limits<float>::quiet_NaN(); rejected(*w,"NaN sprite alpha");
    w=world(); w->players[0].playing=0;
    require(rnet::validate(encode(*w),error),"empty dedicated-server roster");
    require(!rnet::checkViewpoint(*w,0,error),"inactive slot cannot become the local camera");
    w->players[0].state.cursectnum=INT16_MAX;
    rejected(*w,"inactive APLAYER cannot reference an invalid sector");
    w=world(); w->players[0].playing=0; w->players[0].state.i=-1;
    rejected(*w,"inactive APLAYER cannot reference an invalid body");
    w=world(); w->players[0].playing=0; w->players[0].state.curr_weapon=-1;
    rejected(*w,"inactive APLAYER cannot reference an invalid HUD weapon");
    w=world(); w->players[1].state.cursectnum=INT16_MAX; w->players[1].state.i=-1;
    require(rnet::validate(encode(*w),error),"unreferenced inactive slots need no world references");
    w=world(); w->players[7]=w->players[0]; w->players[0].playing=0;
    w->players[7].state.frag_ps=7; w->sprites[0].yvel=7;
    require(rnet::validate(encode(*w),error),"sparse roster with a lone higher-numbered slot");
    require(rnet::checkViewpoint(*w,7,error),"sparse active local viewpoint");
    w=world(); w->players[1]=w->players[0]; w->players[1].playing=0; w->players[1].state.i=1;
    w->sprites[1]=w->sprites[0]; w->sprites[1].yvel=1; w->sprites[1].owner=1;
    w->sprites[1].statnum=STAT_NETALLOC; w->sprites[1].cstat=32768;
    require(rnet::validate(encode(*w),error),"provisioned dormant player remains valid");
    w=world(); w->sprites[1].sectnum=0; w->sprites[1].statnum=STAT_STANDABLE;
    w->sprites[1].owner=-2;
    require(rnet::validate(encode(*w),error),"legal crane owner sentinel");
    w=world(); w->g_geoSectorCnt=1; w->g_geoSectorWarp[0]=w->g_geoSectorWarp2[0]=-1;
    require(rnet::validate(encode(*w),error),"optional RR geometry warps");
    w=world(); w->sprites[1].sectnum=0; w->sprites[1].statnum=STAT_EFFECTOR;
    w->sprites[1].owner=int16_t(0xf0f1);
    require(rnet::validate(encode(*w),error),"sector effector packed palette owner");
    w = world();
    testGeometryInterpolation(*w);
    testSectorRiderInterpolation();
    testMovingSpriteInterpolation();
    testMovingSpriteRebase();
    testWeaponInterpolation();
    testProjectileFlight();
    testTripbombActionValidation();
    printf("Rednukem canonical snapshots: %u assertions passed (%zu-byte fixture)\n",assertions,original.size());
}
