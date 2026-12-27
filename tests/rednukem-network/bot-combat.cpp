// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the real planner with two opponents and a single incoming shot.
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
    std::puts("Duke bot target selection, cover, projectile dodging and explosive safety passed.");
}
