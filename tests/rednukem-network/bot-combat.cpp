// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the real planner with synthetic encounters and rooms.
#include "../../source/rr/src/rnet_bot.cpp"
#include <cassert>
#include <cstdio>

int32_t g_gameType = GAMEFLAG_DUKE, g_freezerSelfDamage;
int32_t APLAYER = APLAYER__STATIC, FIRELASER = FIRELASER__STATIC, RPG = RPG__STATIC;
int32_t FREEZEBLAST = FREEZEBLAST__STATIC, SHRINKSPARK = SHRINKSPARK__STATIC;
int32_t SHOTSPARK1 = SHOTSPARK1__STATIC, PISTOL_WEAPON = PISTOL_WEAPON__STATIC;
int32_t SHOTGUN_WEAPON = SHOTGUN_WEAPON__STATIC, CHAINGUN_WEAPON = CHAINGUN_WEAPON__STATIC;
int16_t numsectors = 1, sintable[2048], headspritestat[MAXSTATUS+1], nextspritestat[MAXSPRITES];
spritetype sprite[MAXSPRITES];
actor_t actor[MAXSPRITES];
static playerdata_t players[MAXPLAYERS];
playerdata_t *const g_player = players;
#ifdef USE_STRUCT_TRACKERS
uint32_t spritechanged[MAXSPRITES];
#endif

static bool cooperative;
namespace rnet { namespace rules {
bool coop() { return cooperative; }
bool damageAllowed(int, int attacker) { return attacker != 1; }
} }

// A wall hides the +Y probe from the shooter to the east. The bot at
// the origin still sees incoming projectiles along the Y axis.
int32_t cansee(int32_t x, int32_t, int32_t, int16_t, int32_t, int32_t y, int32_t, int16_t, int32_t)
{
    return x == 0 || y < rnet::bots::ProbeDistance;
}

static rnet::bots::Snapshot soloWorld(int rooms)
{
    using namespace rnet::bots;
    Snapshot world{};
    world.duke = world.coop = true;
    world.rooms.resize(rooms);
    auto& bot = world.players[0];
    bot.sector = 0;
    bot.health = bot.maxHealth;
    bot.grounded = bot.unsupported = true;
    return world;
}

static void checkRecessedDoorAndLift()
{
    using namespace rnet::bots;
    auto world = soloWorld(4);
    auto& bot = world.players[0];
    auto decide = [&]() { return decideBot(world, 0, {}); };

    // The jamb is too shallow to enter while the door is shut.
    vec3_t const jamb{ 256, 0, 0 }, door{ 352, 0, 0 };
    world.rooms[0].portals.push_back({ jamb, jamb, 1, 0, 10, -1, Passage::Walk, false, false });
    world.rooms[1].portals.push_back({ door, door, 2, 0, 11, 2, Passage::Door, false, false });
    world.objectives.push_back({ { 2048, 0, 0 }, {}, 2, -1, 0, 0, Task::Exit });
    bot.pos.x = -2048;
    assert(!decide().open);
    bot.pos.x = 0;
    auto plan = decide();
    assert(plan.open && plan.doorSector == 2 && plan.panelWall == 11);
    assert(!plan.waitingForTransport);
    auto& entry = world.rooms[1].portals.front();
    entry.moving = true;
    assert(!decide().open);
    entry.moving = false;

    // The same recess now leads to a lift. Call it from the landing,
    // then wait clear of the shaft until the car arrives.
    auto& car = world.rooms[2];
    car.warpLift = true;
    car.center = { 1024, 0, 0 };
    vec3_t const upper{ 8192, 0, 0 };
    car.portals.push_back({ car.center, upper, 3, 0, MAXWALLS, -1, Passage::WarpLift, false, false });
    world.objectives.front() = { upper, {}, 3, -1, 0, 0, Task::Exit };
    plan = decide();
    assert(plan.open && plan.doorSector == 2 && plan.waitingForTransport);
    assert(plan.precise && plan.approach.x == bot.pos.x);
    car.moving = true;
    assert(!decide().open);

    // Move inside before operating the car. Avoid reversing it in transit.
    car.moving = false;
    bot.sector = 2;
    bot.pos = door;
    plan = decide();
    assert(!plan.open && plan.precise && plan.approach.x == car.center.x);
    bot.pos = car.center;
    plan = decide();
    assert(plan.open && plan.doorSector == bot.sector);
    car.moving = true;
    plan = decide();
    assert(plan.waitingForTransport && !plan.open);
}

static void checkWallSwitchAndTrain()
{
    using namespace rnet::bots;
    auto world = soloWorld(2);
    auto& bot = world.players[0];
    auto decide = [&]() { return decideBot(world, 0, {}); };

    // A painted switch is addressed by wall number, even when a sprite
    // with the same number exists.
    vec3_t const panel{ 256, 0, 0 };
    world.objectives.push_back({ bot.pos, panel, 0, MAXSPRITES + 5, 7, 0, Task::Switch, 30000, GateUse::WallSwitch });
    auto plan = decide();
    assert(plan.open && plan.panelWall == 5 && plan.controlSprite == -1 && plan.controlTag == 7);
    bot.avoidObjectives.push_back(5);
    assert(decide().open);
    bot.avoidObjectives.push_back(MAXSPRITES + 5);
    assert(!decide().open);
    bot.avoidObjectives.clear();

    // Call the train, then wait at the landing without pressing again.
    world.objectives.front() = { bot.pos, panel, 0, 5, 7, 0, Task::Switch, 18000, GateUse::CallTrain };
    plan = decide();
    assert(plan.open && plan.controlSprite == 5 && plan.panelWall == -1);
    world.objectives.front().gate = GateUse::AwaitTrain;
    plan = decide();
    assert(plan.waitingForTransport && !plan.open && plan.approach.x == bot.pos.x);

    // Board before using the interior switch, even when it can be
    // reached from the platform. On arrival, leave without reversing.
    auto& car = world.rooms[1];
    car.train = 3;
    world.rooms[0].portals.push_back({ panel, panel, 1, 0, 10, -1, Passage::Walk, false, false });
    car.portals.push_back({ panel, panel, 0, 0, 11, -1, Passage::Walk, false, false });
    world.objectives.front().gate = GateUse::Disembark;
    world.objectives.push_back({ panel, { 512, 0, 0 }, 1, 6, 7, 0, Task::Switch, 18000, GateUse::RideTrain });
    plan = decide();
    assert(plan.portal == 10 && !plan.open);
    bot.sector = 1;
    bot.pos = panel;
    plan = decide();
    assert(plan.open && plan.controlSprite == 6);
    car.moving = true;
    bot.lastTrain = 7;
    plan = decide();
    assert(plan.waitingForTransport && !plan.open);
    car.moving = false;
    plan = decide();
    assert(plan.portal == 11 && !plan.open && plan.objective == 5);
}

static void checkJetpackPit()
{
    using namespace rnet::bots;
    auto world = soloWorld(3);
    auto& bot = world.players[0];
    auto& pit = world.rooms[1];
    pit.deepPit = pit.severeHazard = pit.damaging = true;
    vec3_t const rim{ 512, 0, 0 }, pack{ 1024, 0, 200 << 8 }, landing{ 3072, 0, 0 };
    world.rooms[0].portals.push_back({ rim, pack, 1, -pack.z, 10, -1, Passage::Walk, false, false });
    pit.portals.push_back({ pack, pack, 2, 0, 11, -1, Passage::Walk, false, false });
    auto canEnter = [&]() { return routes(world, bot, false)[1].cost != Unreachable; };
    assert(!canEnter());
    pit.jetpackPit = true;
    assert(canEnter());
    // Don't take a shortcut through a dangerous pit to reach another room.
    assert(routes(world, bot, false)[2].cost == Unreachable);
    bot.health = 20;
    assert(!canEnter());
    bot.health = bot.maxHealth;
    bot.shrunk = true;
    assert(!canEnter());
    bot.shrunk = false;
    world.rooms[0].portals.front().rise = -JetpackDrop - 1;
    assert(!canEnter());
    world.rooms[0].portals.front().rise = -pack.z;

    // The upper landing is not reachable until the pack is collected.
    pit.portals.front() = { landing, landing, 2, pack.z, 11, -1, Passage::Walk, false, false };
    world.objectives.push_back({ pack, pack, 1, 3, 0, 0, Task::Jetpack, 58000 });
    world.objectives.push_back({ landing, landing, 2, 4, 0, 0, Task::Trigger });
    assert(decideBot(world, 0, {}).objective == 3);
    bot.sector = 1;
    bot.pos = pack;
    pit.jetpackPit = false;
    bot.inventory[GET_JETPACK] = 100;
    auto plan = decideBot(world, 0, {});
    assert(plan.objective == 4 && plan.portal == 11 && plan.toggleJetpack && plan.climb && plan.jump);
    bot.jetpack = true;
    plan = decideBot(world, 0, {});
    assert(!plan.toggleJetpack && plan.climb && plan.jump);

    // Rounding a wall on the way out still requires thrust.
    bot.jetpack = false;
    bot.outline.push_back({ { 2048, -512, 0 }, { 2048, 128, 0 }, 12, true });
    bot.outline.push_back({ { 3072, -512, 0 }, { 3072, 512, 0 }, 11, false });
    bot.bends.push_back({ 2048, 512, pack.z });
    plan = decideBot(world, 0, {});
    assert(plan.followBend && plan.toggleJetpack && plan.climb && plan.jump);
}

int main()
{
    using namespace rnet::bots;
    Snapshot world{};
    world.duke = true;
    world.rooms.resize(1);
    world.tick = 2 * rnet::TickRate;
    for (int w = 0; w < MAX_WEAPONS; ++w) world.weaponIds[w] = w;
    auto& bot = world.players[0];
    bot.sector = 0;
    bot.sprite = 1;
    bot.grounded = true;
    bot.weapon = SHOTGUN_WEAPON__STATIC;
    bot.ownedWeapons = BIT(bot.weapon);
    bot.ammo[bot.weapon] = 12;
    bot.threats.push_back({ { 3000, 0, 0 }, {}, 2, 0, 100, true, false });
    bot.threats.push_back({ { 3500, 0, 0 }, {}, 3, 0, 100, true, false });
    for (int i = 0; i < Directions; ++i)
    {
        double const angle = 2. * M_PI * i / Directions;
        bot.probes[i].pos = { int(ProbeDistance * std::cos(angle)), int(ProbeDistance * std::sin(angle)), 0 };
        bot.probes[i].sector = 0;
    }

    // Test both offensive and defensive target selection.
    auto target = [&]() { return decideBot(world, 0, {}).targetId; };
    auto& farther = bot.threats[1];
    for (int health : { 100, 60 })
    {
        bot.health = health;
        assert(target() == 2);
        farther.health = 12;
        assert(target() == 3);
        farther.protectedTarget = true;
        assert(target() == 2);
        farther.protectedTarget = false;
        farther.health = 100;
        bot.engagedTarget = 3;
        assert(target() == 3);
        bot.engagedTarget = -1;
        farther.attackUntil = world.tick + 1;
        assert(target() == 3);
        farther.attackUntil = world.tick;
        assert(target() == 2);
    }

    // Check the same choice when a lone co-op player needs to focus fire.
    world.coop = bot.unsupported = true;
    bot.firstLife = FirstLife::DiedWithoutArmor;
    farther.health = 12;
    assert(target() == 3);
    farther.health = 100;
    assert(target() == 2);
    world.coop = bot.unsupported = false;
    bot.firstLife = FirstLife::Active;

    // Environmental damage can leave an earlier shot on the victim.
    DukePlayer_t shooter{};
    shooter.i = farther.id;
    shooter.curr_weapon = CHAINGUN_WEAPON;
    sprite[shooter.i].picnum = APLAYER;
    sprite[shooter.i].yvel = 2;
    g_player[2].ps = &shooter;
    actor[bot.sprite].picnum = SHOTSPARK1;
    actor[bot.sprite].owner = shooter.i;
    assert(!tookGunfire(bot.sprite));
    shooter.kickback_pic = 1;
    assert(tookGunfire(bot.sprite));

    auto move = [&]() { return decideBot(world, 0, {}).move; };
    assert(move() != 512);
    observeCover(bot, farther.pos, 0);
    assert(move() == 512);
    // A rocket flying down the route to cover should force a sidestep.
    headspritestat[STAT_PROJECTILE] = 4;
    nextspritestat[4] = -1;
    auto& shot = sprite[4];
    shot.owner = shooter.i;
    shot.y = 2048;
    shot.ang = 1536;
    sintable[1536] = -16384;
    shot.xvel = 644;
    auto dodge = [&](int tile) {
        shot.picnum = tile;
        for (auto& probe : bot.probes) probe.inProjectilePath = false;
        observeProjectiles(bot, 0);
        return move() != 512;
    };
    for (int tile : { RPG, FIRELASER, FREEZEBLAST, SHRINKSPARK }) assert(dodge(tile));
    cooperative = true;
    assert(!dodge(SHRINKSPARK));
    cooperative = false;
    sprite[shot.owner].yvel = 1;
    assert(!dodge(RPG));
    sprite[shot.owner].yvel = 2;
    shot.y = -2048;
    assert(!dodge(RPG));
    shot.y = 2048;
    shot.zvel = 4096;
    assert(!dodge(RPG));

    DukePlayer_t player{};
    Plan plan;
    plan.targetId = shooter.i;
    assert(!delayExplosiveShot(player, plan, 1000));
    player.pos.z = 2 << 8;
    assert(delayExplosiveShot(player, plan, 1000));
    assert(!delayExplosiveShot(player, plan, 0));
    plan.targetId = bot.threats[0].id;
    assert(!delayExplosiveShot(player, plan, 1000));
    plan.directAim = true;
    assert(delayExplosiveShot(player, plan, 1000));
    checkRecessedDoorAndLift();
    checkWallSwitchAndTrain();
    checkJetpackPit();
    std::puts("Duke bot combat and navigation tests passed.");
}
