// SPDX-License-Identifier: GPL-2.0-or-later
#include "duke3d.h"
#include "rnet_bot.h"

#ifndef NETCODE_DISABLE
#include "netbotaim.h"
#include "netbotworker.h"
#include "rnet.h"
#include "rnet_rules.h"
#include "sector.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <queue>
#include <utility>
#include <vector>

namespace rnet { namespace bots {
namespace {
constexpr int Directions = 16;
constexpr int ProbeDistance = 384;
constexpr unsigned PlanningInterval = 3;
constexpr unsigned PlanLifetime = 15;
constexpr unsigned NavigationRetryDelay = 4 * TickRate;
constexpr int JumpRise = 40 << 8;
constexpr int DangerousDrop = 64 << 8;
constexpr double Unreachable = std::numeric_limits<double>::infinity();
// Rockets move at half their nominal xvel of 644 in A_MoveSprite.
constexpr int RocketSpeed = 322;

enum class PickupKind { Weapon, Ammo, Health, Armor, Inventory };
enum class Passage { Walk, Door, Transport, Dive, Surface };
struct Pickup
{
    vec3_t pos;
    int sector, kindIndex, tile, sprite;
    PickupKind kind;
    bool available, weaponStays;
    float value;
};
struct Portal
{
    vec3_t pos, arrival;
    int destination, rise, id, operatorSector;
    Passage passage;
    bool moving, narrow;
};
struct Room
{
    vec3_t center;
    std::vector<Portal> portals;
    bool damaging = false, mirror = false, externalOperator = false, moving = false;
};
struct MovementProbe
{
    vec3_t pos;
    int16_t sector;
    bool deepDrop;
};
struct Threat
{
    vec3_t pos, velocity;
    int id, sector, health;
    bool visible, protectedTarget;
};
struct Tripwire
{
    vec3_t origin, end;
    int owner;
};
struct BotState
{
    vec3_t pos;
    vec3_t trapPosition;
    std::array<MovementProbe, Directions> probes{};
    std::array<int, 3> avoidPortals{{ -1, -1, -1 }};
    std::array<int, MAX_WEAPONS> ammo{}, maxAmmo{};
    std::array<int, GET_MAX> inventory{};
    std::vector<Threat> threats;
    std::vector<vec3_t> alliesDown;
    std::vector<vec3_t> nearbyPlayers;
    std::vector<int16_t> collectedWeapons;
    uint32_t token = 0, ownedWeapons = 0;
    int sprite = -1, sector = -1, angle = 0, kickback = 0, weapon = -1;
    int health = 0, maxHealth = 100, maxArmor = 100, step = 0, stuck = 0;
    int trapMount = -1, armedMines = 0, avoidPickup = -1;
    bool hasTrapPosition = false;
    bool shrunk = false, jetpack = false, underwater = false, down = false, out = false, shielded = false;
};
struct Snapshot
{
    std::vector<Room> rooms;
    std::vector<Pickup> pickups;
    std::vector<Tripwire> mines;
    std::array<BotState, MAXPLAYERS> players{};
    std::array<int, MAX_WEAPONS> weaponIds{};
    uint32_t tick = 0, mask = 0;
    int splashRadius = 0, height = 0;
    bool duke = false, instantHitscan = false;
};
struct Plan
{
    uint32_t token = 0, tick = 0;
    int move = -1, speed = 80, weapon = -1, look = -1, climb = 0;
    int targetSector = -1, targetId = -1, projectileSpeed = 0, pickup = -1, pickupSprite = -1;
    int portal = -1, doorSector = -1;
    vec3_t aim{};
    bool respawn = false, open = false, jump = false, crouch = false, useMedkit = false;
    bool useSteroids = false, toggleJetpack = false, placeMine = false;
};
using Decisions = std::array<Plan, MAXPLAYERS>;

struct SlotState
{
    Plan plan;
    uint32_t token = 0, lastProgress = 0, retryAt = 0, usedDoorAt = 0;
    std::array<std::pair<int, uint32_t>, 3> failedPortals{{ { -1, 0 }, { -1, 0 }, { -1, 0 } }};
    vec3_t lastPos{}, progressPos{};
    int stuck = 0, health = 0, avoidPickup = -1;
};
std::array<SlotState, MAXPLAYERS> slotStates;
uint32_t currentTick = 0, currentMask = 0, nextSnapshot = 0;

bool validSector(int s) { return static_cast<unsigned>(s) < static_cast<unsigned>(numsectors); }

double distance(vec3_t const& a, vec3_t const& b)
{
    return std::hypot(double(a.x) - b.x, double(a.y) - b.y);
}

int normalizeAngle(int a) { return a & 2047; }
int angleDifference(int from, int to) { return ((to - from + 1024) & 2047) - 1024; }

int direction(vec3_t const& from, vec3_t const& to)
{
    constexpr double BuildAnglesPerRadian = 325.94932345220165;
    return normalizeAngle(int(std::lround(std::atan2(double(to.y) - from.y, double(to.x) - from.x) * BuildAnglesPerRadian)));
}

int explosiveSpeed(int staticWeapon)
{
    return staticWeapon == RPG_WEAPON__STATIC || staticWeapon == DEVISTATOR_WEAPON__STATIC ? RocketSpeed : 0;
}

bool armed(BotState const& bot, int weapon)
{
    return weapon >= 0 && weapon < MAX_WEAPONS && (bot.ownedWeapons & BIT(weapon)) && bot.ammo[weapon] > 0;
}

int combatWeapon(Snapshot const& world, BotState const& bot, double range)
{
    int const close[] = { SHOTGUN_WEAPON__STATIC, CHAINGUN_WEAPON__STATIC, FREEZE_WEAPON__STATIC, SHRINKER_WEAPON__STATIC };
    int const far[] = { RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC, CHAINGUN_WEAPON__STATIC, SHOTGUN_WEAPON__STATIC,
                       SHRINKER_WEAPON__STATIC, FREEZE_WEAPON__STATIC };
    if (range < std::max(world.splashRadius + 600, 3000))
    {
        for (int weapon : close)
            if (armed(bot, world.weaponIds[weapon])) return weapon;
    }
    else
    {
        for (int weapon : far)
            if (armed(bot, world.weaponIds[weapon])) return weapon;
    }
    return -1;
}

struct Route
{
    double cost = Unreachable;
    Portal const* first = nullptr;
    vec3_t arrival{};
};

// Find the first portal on the cheapest path to every reachable sector. Travel
// through closed doors, jumps and damaging floors has an added cost.
std::vector<Route> routes(Snapshot const& world, BotState const& bot)
{
    std::vector<Route> result(world.rooms.size());
    using Node = std::pair<double, int>;
    std::priority_queue<Node, std::vector<Node>, std::greater<Node>> open;
    result[bot.sector] = { 0, nullptr, bot.pos };
    open.emplace(0, bot.sector);
    bool const canFly = world.duke && (bot.jetpack || bot.inventory[GET_JETPACK] > 0);
    while (!open.empty())
    {
        auto const entry = open.top();
        open.pop();
        Route const from = result[entry.second];
        if (entry.first > from.cost) continue;
        for (Portal const& portal : world.rooms[entry.second].portals)
        {
            if (std::find(bot.avoidPortals.begin(), bot.avoidPortals.end(), portal.id) != bot.avoidPortals.end()) continue;
            auto const& destination = world.rooms[portal.destination];
            bool const door = portal.passage == Passage::Door;
            if (portal.rise > JumpRise && !canFly && !door) continue;
            // Avoid irreversible drops into hazardous pits, even with protective boots.
            if (destination.damaging && portal.rise < -DangerousDrop && !canFly) continue;
            double cost = from.cost + distance(from.arrival, portal.pos) + 128;
            if (door) cost += 1200;
            if (portal.passage == Passage::Dive || portal.passage == Passage::Surface) cost += 700;
            if (portal.rise > bot.step) cost += 500;
            if (portal.rise < -(72 << 8) && !canFly) cost += 2200;
            if (destination.damaging) cost += bot.inventory[GET_BOOTS] > 0 ? 900 : 3600;
            Route& to = result[portal.destination];
            if (cost < to.cost)
            {
                to = { cost, from.first ? from.first : &portal, portal.arrival };
                open.emplace(cost, portal.destination);
            }
        }
    }
    return result;
}

double travel(std::vector<Route> const& paths, int sectorNum, vec3_t const& pos)
{
    auto const& path = paths[sectorNum];
    return path.cost + distance(path.arrival, pos);
}

float pickupValue(Snapshot const& world, BotState const& bot, Pickup const& pickup, bool hasGoodWeapon)
{
    auto const index = pickup.kindIndex;
    switch (pickup.kind)
    {
        case PickupKind::Health:
            if (bot.health < bot.maxHealth) return 210.f + (bot.maxHealth - bot.health) + pickup.value;
            if (pickup.value >= 50 && bot.health < 2 * bot.maxHealth) return 55.f;
            return 0;
        case PickupKind::Armor:
            if (bot.inventory[GET_SHIELD] < bot.maxArmor)
                return 100.f + (bot.maxArmor - bot.inventory[GET_SHIELD]);
            return 0;
        case PickupKind::Weapon:
            if (pickup.weaponStays && std::find(bot.collectedWeapons.begin(), bot.collectedWeapons.end(), pickup.tile)
                                      != bot.collectedWeapons.end()) return 0;
            if (!armed(bot, world.weaponIds[index])) return pickup.value + (hasGoodWeapon ? 0.f : pickup.value);
            // Weapon-stay pickups can only be collected once. Target ammo boxes for replenishment.
            return 0;
        case PickupKind::Ammo:
        {
            int const weapon = world.weaponIds[index];
            if (!(bot.ownedWeapons & BIT(weapon)) || bot.ammo[weapon] >= bot.maxAmmo[weapon]) return 0;
            return bot.ammo[weapon] == 0 ? pickup.value + (hasGoodWeapon ? 30.f : 125.f) : pickup.value;
        }
        case PickupKind::Inventory:
            if (bot.inventory[index] == 0)
                return index == GET_FIRSTAID && bot.health < bot.maxHealth ? 185.f : pickup.value;
            return 0;
    }
    return 0;
}

vec3_t lead(BotState const& bot, Threat const& threat, int speed, int delay)
{
    double const dx = double(threat.pos.x) - bot.pos.x + threat.velocity.x * delay;
    double const dy = double(threat.pos.y) - bot.pos.y + threat.velocity.y * delay;
    double const time = delay + netBotInterceptTime(dx, dy, threat.velocity.x, threat.velocity.y, speed, 40. - delay);
    return { threat.pos.x + int(threat.velocity.x * time), threat.pos.y + int(threat.velocity.y * time),
             threat.pos.z + int(threat.velocity.z * std::min(10., time)) };
}

double wireDistance(Tripwire const& mine, double x, double y)
{
    double const dx = double(mine.end.x) - mine.origin.x;
    double const dy = double(mine.end.y) - mine.origin.y;
    double const offsetX = x - mine.origin.x, offsetY = y - mine.origin.y;
    double const lengthSquared = dx * dx + dy * dy;
    double const fraction = lengthSquared > 0 ? clamp((offsetX * dx + offsetY * dy) / lengthSquared, 0., 1.) : 0.;
    return std::hypot(offsetX - fraction * dx, offsetY - fraction * dy);
}

int movement(Snapshot const& world, BotState const& bot, int desired, bool leavingDanger)
{
    int preferred = 0;
    double best = -Unreachable;
    for (int i = 0; i < Directions; ++i)
    {
        int const angle = i * 2048 / Directions;
        auto const& probe = bot.probes[i];
        vec3_t const& pos = probe.pos;
        double const moved = distance(bot.pos, pos);
        int const advanced = moved > 1. ? angleDifference(desired, direction(bot.pos, pos)) : 1024;
        double score = moved * (512. - std::abs(advanced)) / 512. - std::abs(angleDifference(desired, angle)) * .25;
        if (probe.sector >= 0)
        {
            auto const& next = world.rooms[probe.sector];
            if (next.mirror) score -= 4000.;
            if (next.damaging && !bot.jetpack)
            {
                if (probe.deepDrop && bot.inventory[GET_JETPACK] <= 0) score -= 4000.;
                else if (bot.inventory[GET_BOOTS] <= 0) score -= leavingDanger ? 600. : 120.;
            }
        }
        for (auto const& other : bot.nearbyPlayers)
            score += .8 * std::min(distance(other, pos), 480.);
        for (auto const& mine : world.mines)
        {
            if (std::abs(double(bot.pos.z) - mine.origin.z) > (42 << 8)) continue;
            double const before = wireDistance(mine, bot.pos.x, bot.pos.y);
            double const after = wireDistance(mine, pos.x, pos.y);
            if (before + after > 2 * ProbeDistance + 240.) continue;
            double const mid = wireDistance(mine, (double(bot.pos.x) + pos.x) * .5, (double(bot.pos.y) + pos.y) * .5);
            if (before < 224.)
                score += after > before ? 4. * (after - before) : -1800.;
            else if (mid < 224. || after < 224.)
                score -= 1800.;
        }
        if (score > best)
        {
            best = score;
            preferred = angle;
        }
    }
    return preferred;
}

Plan decideBot(Snapshot const& world, int slot, std::vector<bool> const& claimedPickups)
{
    auto const& bot = world.players[slot];
    Plan plan;
    plan.token = bot.token;
    plan.tick = world.tick;
    if (bot.health <= 0 || bot.down || bot.out)
    {
        plan.respawn = !bot.out;
        return plan;
    }
    if (bot.sector < 0 || static_cast<size_t>(bot.sector) >= world.rooms.size()) return plan;

    auto const paths = routes(world, bot);
    auto const& room = world.rooms[bot.sector];
    bool const hasGoodWeapon = combatWeapon(world, bot, 6000) >= 0;
    bool const ready = hasGoodWeapon && bot.health >= bot.maxHealth && !bot.shrunk && !bot.shielded;
    plan.useMedkit = bot.health < bot.maxHealth && bot.inventory[GET_FIRSTAID] > 0;
    plan.useSteroids = bot.shrunk && bot.inventory[GET_STEROIDS] == 400;

    int const roam = normalizeAngle(int(world.tick / (2 * TickRate)) * 769 + slot * 783);
    int desired = roam;
    double best = 0.;
    int goalSector = bot.sector;
    vec3_t goal = room.center;
    bool hasGoal = false;
    Threat const* opponent = nullptr;
    int weaponType = -1;
    for (auto const& threat : bot.threats)
    {
        double const range = distance(bot.pos, threat.pos);
        if (!ready || threat.protectedTarget) continue;
        int const weapon = combatWeapon(world, bot, range);
        double const trip = threat.visible ? range : travel(paths, threat.sector, threat.pos);
        double const score = (threat.visible ? 195. : 120.) / (1. + trip / 3000.) + (trip < 4000 ? 120. / (2 + threat.health) : 0.);
        if (score > best)
        {
            best = score;
            goalSector = threat.sector;
            goal = threat.pos;
            opponent = &threat;
            weaponType = weapon;
        }
    }

    for (size_t i = 0; i < world.pickups.size(); ++i)
    {
        auto const& pickup = world.pickups[i];
        if (pickup.sprite == bot.avoidPickup) continue;
        float value = pickup.available ? pickupValue(world, bot, pickup, hasGoodWeapon) : 0.f;
        if (value <= 0) continue;
        double const trip = travel(paths, pickup.sector, pickup.pos);
        double const score = value / (1. + trip / 2600.) * (claimedPickups[i] && trip > 1200. ? .6 : 1.);
        if (score > best)
        {
            best = score;
            goal = pickup.pos;
            goalSector = pickup.sector;
            opponent = nullptr;
            plan.pickup = int(i);
            plan.pickupSprite = pickup.sprite;
        }
    }

    bool helpAlly = false;
    for (vec3_t const& ally : bot.alliesDown)
    {
        auto const range = distance(bot.pos, ally);
        double const score = 200. / (1. + range / 1500.);
        if (score > best)
        {
            best = score;
            goal = ally;
            goalSector = bot.sector;
            opponent = nullptr;
            plan.pickup = -1;
            plan.pickupSprite = -1;
            helpAlly = range < 780;
        }
    }
    hasGoal = best > 0;
    bool const leavingDanger = room.damaging && !bot.jetpack && bot.inventory[GET_BOOTS] == 0;
    if (leavingDanger)
    {
        double nearestSafe = Unreachable;
        for (size_t i = 0; i < world.rooms.size(); ++i)
        {
            if (world.rooms[i].damaging || !paths[i].first || paths[i].cost >= nearestSafe) continue;
            nearestSafe = paths[i].cost;
            goalSector = int(i);
        }
        if (nearestSafe < Unreachable)
        {
            goal = world.rooms[goalSector].center;
            opponent = nullptr;
            helpAlly = false;
            hasGoal = true;
            plan.pickup = plan.pickupSprite = -1;
        }
    }
    if (!hasGoal)
    {
        // Patrol around armor spawns; vary the sector so the bot keeps moving.
        size_t const offset = (world.tick / (3 * TickRate) + unsigned(slot) * 7) % world.rooms.size();
        double patrolScore = 0.;
        for (auto const& pickup : world.pickups)
        {
            if (pickup.kind != PickupKind::Armor || pickup.sector == bot.sector || world.rooms[pickup.sector].damaging) continue;
            double const cost = travel(paths, pickup.sector, pickup.pos);
            double const score = 1. / (3000. + cost);
            if (score > patrolScore)
            {
                patrolScore = score;
                goal = pickup.pos;
                goalSector = pickup.sector;
                hasGoal = true;
            }
        }
        if (!hasGoal)
        {
            for (size_t i = 0; i < world.rooms.size(); ++i)
            {
                size_t const index = (i + offset) % world.rooms.size();
                if (!paths[index].first || paths[index].cost > 12000. || world.rooms[index].damaging) continue;
                goalSector = int(index);
                goal = world.rooms[index].center;
                hasGoal = true;
                break;
            }
        }
    }

    if (hasGoal)
    {
        Portal const* const edge = paths[goalSector].first;
        vec3_t const waypoint = edge ? edge->pos : goal;
        double const range = distance(bot.pos, waypoint);
        if (range > 96. || edge) desired = direction(bot.pos, waypoint);
        if (edge)
        {
            plan.portal = edge->id;
            bool const door = edge->passage == Passage::Door;
            if (door && range < 1150.)
            {
                plan.open = !edge->moving;
                plan.doorSector = edge->operatorSector;
                plan.look = desired;
                plan.speed = 48;
            }
            if (edge->passage == Passage::Walk && range < 1100.)
            {
                plan.jump = edge->rise > bot.step;
                plan.climb = (edge->rise > (28 << 8) || (bot.jetpack && leavingDanger))
                    && waypoint.z - bot.pos.z < -(5 << 8);
                if (edge->narrow && range < 450.) plan.speed = 38;
            }
            if (edge->passage == Passage::Dive) plan.crouch = true;
            if (edge->passage == Passage::Surface) plan.jump = true;
            if (edge->passage == Passage::Transport && range < 200.)
            {
                // Floor teleporters need a grounded player inside the source sector.
                plan.speed = 1;
            }
        }
        else if (!opponent && range < 1400. && waypoint.z < bot.pos.z - (20 << 8)) plan.climb = 1;
    }
    plan.open |= helpAlly;
    if (world.duke && bot.inventory[GET_JETPACK] > 0)
    {
        plan.toggleJetpack = (plan.climb != 0) != bot.jetpack;
        if (plan.climb) plan.jump = true;
    }
    if (bot.stuck > 10 && !plan.open && !plan.climb && plan.portal < 0)
    {
        desired = normalizeAngle(desired + ((bot.stuck / 10 + slot) & 1 ? 512 : -512));
        plan.jump = true;
    }

    if (opponent && opponent->visible && plan.doorSector < 0 && !leavingDanger)
    {
        auto const range = distance(bot.pos, opponent->pos);
        int const aim = direction(bot.pos, opponent->pos);
        int const strafe = ((world.tick / 20 + slot) & 1) ? 1 : -1;
        if (weaponType >= 0)
        {
            plan.weapon = world.weaponIds[weaponType];
            plan.targetId = opponent->id;
            plan.targetSector = opponent->sector;
            plan.projectileSpeed = explosiveSpeed(weaponType);
            if (weaponType == FREEZE_WEAPON__STATIC || weaponType == SHRINKER_WEAPON__STATIC)
                plan.projectileSpeed = RocketSpeed;
            int const fireDelay = plan.projectileSpeed ? 3 : (world.instantHitscan ? 0 : 2);
            int const speed = explosiveSpeed(weaponType) && bot.underwater ? plan.projectileSpeed / 2 : plan.projectileSpeed;
            plan.aim = lead(bot, *opponent, speed, fireDelay);
        }
        // Back away when the only loaded combat weapons need more splash clearance.
        desired = normalizeAngle(aim + strafe * (weaponType < 0 || range < 1080. ? 768 : range > 5000. ? 200 : 550));
    }
    else if (!opponent && world.duke && !bot.shrunk && !plan.useMedkit && !plan.open && !plan.climb
             && !plan.crouch && !plan.jump && !leavingDanger)
    {
        int const tripmine = world.weaponIds[TRIPBOMB_WEAPON__STATIC];
        bool const placing = bot.weapon == tripmine && bot.kickback > 0 && bot.kickback <= 4;
        bool const canPlace = bot.armedMines == 0 && armed(bot, tripmine) && bot.health >= bot.maxHealth;
        if (bot.trapMount >= 0 && (placing || canPlace))
        {
            plan.weapon = tripmine;
            plan.look = bot.trapMount;
            plan.placeMine = true;
            desired = normalizeAngle(bot.trapMount + ((slot & 1) ? 512 : -512));
            plan.speed = 21;
        }
        else if (canPlace && hasGoodWeapon && best < 50. && bot.hasTrapPosition)
        {
            desired = direction(bot.pos, bot.trapPosition);
            plan.speed = 45;
        }
    }
    // Map start positions can be reused when the roster has more players than
    // distinct starts. Send coincident players in different directions first.
    for (auto const& other : bot.nearbyPlayers)
        if (distance(bot.pos, other) < 80.)
        {
            desired = normalizeAngle(desired + 192 + ((slot * 783) & 1023));
            break;
        }
    plan.move = movement(world, bot, desired, leavingDanger);
    if (plan.look < 0) plan.look = plan.move;
    return plan;
}

Decisions decide(Snapshot const& world)
{
    Decisions result{};
    std::vector<bool> claimedPickups(world.pickups.size());
    for (int i = 0; i < MAXPLAYERS; ++i)
    {
        int const p = (i + world.tick / TickRate) % MAXPLAYERS;
        if (!(world.mask & BIT(p))) continue;
        result[p] = decideBot(world, p, claimedPickups);
        if (result[p].pickup >= 0) claimedPickups[result[p].pickup] = true;
    }
    return result;
}

NetBotWorker<Snapshot, Decisions> worker(decide);

bool visible(vec3_t const& source, int sourceSector, vec3_t const& target, int targetSector)
{
    return validSector(sourceSector) && validSector(targetSector)
        && cansee(source.x, source.y, source.z, sourceSector, target.x, target.y, target.z, targetSector);
}

void addPickups(Snapshot& world)
{
    struct PickupTile { int tile; PickupKind kind; int index; float value; };
    static constexpr PickupTile tiles[] = {
        { SHOTGUNSPRITE__STATIC, PickupKind::Weapon, SHOTGUN_WEAPON__STATIC, 156.f },
        { RPGSPRITE__STATIC, PickupKind::Weapon, RPG_WEAPON__STATIC, 145.f },
        { CHAINGUNSPRITE__STATIC, PickupKind::Weapon, CHAINGUN_WEAPON__STATIC, 127.f },
        { DEVISTATORSPRITE__STATIC, PickupKind::Weapon, DEVISTATOR_WEAPON__STATIC, 113.f },
        { SHRINKERSPRITE__STATIC, PickupKind::Weapon, SHRINKER_WEAPON__STATIC, 89.f },
        { FREEZESPRITE__STATIC, PickupKind::Weapon, FREEZE_WEAPON__STATIC, 88.f },
        { TRIPBOMBSPRITE__STATIC, PickupKind::Weapon, TRIPBOMB_WEAPON__STATIC, 42.f },
        { FIRSTGUNSPRITE__STATIC, PickupKind::Weapon, PISTOL_WEAPON__STATIC, 33.f },
        { SHOTGUNAMMO__STATIC, PickupKind::Ammo, SHOTGUN_WEAPON__STATIC, 65.f },
        { RPGAMMO__STATIC, PickupKind::Ammo, RPG_WEAPON__STATIC, 60.f },
        { BATTERYAMMO__STATIC, PickupKind::Ammo, CHAINGUN_WEAPON__STATIC, 57.f },
        { DEVISTATORAMMO__STATIC, PickupKind::Ammo, DEVISTATOR_WEAPON__STATIC, 55.f },
        { CRYSTALAMMO__STATIC, PickupKind::Ammo, SHRINKER_WEAPON__STATIC, 36.f },
        { FREEZEAMMO__STATIC, PickupKind::Ammo, FREEZE_WEAPON__STATIC, 35.f },
        { COLA__STATIC, PickupKind::Health, 0, 10.f }, { SIXPAK__STATIC, PickupKind::Health, 0, 30.f },
        { ATOMICHEALTH__STATIC, PickupKind::Health, 0, 50.f }, { SHIELD__STATIC, PickupKind::Armor, 0, 0.f },
        { FIRSTAID__STATIC, PickupKind::Inventory, GET_FIRSTAID, 88.f },
        { JETPACK__STATIC, PickupKind::Inventory, GET_JETPACK, 76.f },
        { STEROIDS__STATIC, PickupKind::Inventory, GET_STEROIDS, 47.f },
        { BOOTS__STATIC, PickupKind::Inventory, GET_BOOTS, 41.f },
        { AIRTANK__STATIC, PickupKind::Inventory, GET_SCUBA, 35.f },
        { HOLODUKE__STATIC, PickupKind::Inventory, GET_HOLODUKE, 31.f },
        { HEATSENSOR__STATIC, PickupKind::Inventory, GET_HEATS, 27.f },
    };
    for (int status : { STAT_DEFAULT, STAT_ACTOR, STAT_ZOMBIEACTOR, STAT_STANDABLE })
    {
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            if (!validSector(s.sectnum)) continue;
            int tile = std::abs(DYNAMICTILEMAP(s.picnum));
            if (s.picnum == ATOMICHEALTH) tile = ATOMICHEALTH__STATIC;
            for (auto const& item : tiles)
            {
                if (item.tile != tile) continue;
                bool const available = s.xrepeat > 0 && !(s.cstat & 32768);
                if (available || item.kind == PickupKind::Armor)
                    world.pickups.push_back({ { s.x, s.y, s.z - world.height }, s.sectnum, item.index, s.picnum, i,
                                              item.kind, available, GTFLAGS(GAMETYPE_WEAPSTAY) && s.owner == i, item.value });
                break;
            }
            if (world.duke && s.picnum == TRIPBOMB && s.xrepeat > 0)
            {
                int const angle = normalizeAngle(actor[i].t_data[5]);
                vec3_t from{ s.x, s.y, s.z - (3 << 8) };
                from.x += sintable[(angle + 512) & 2047] >> 9;
                from.y += sintable[angle] >> 9;
                hitdata_t hit{};
                hitscan(&from, s.sectnum, sintable[(angle + 512) & 2047], sintable[angle], 0, &hit, CLIPMASK1 & 0xffff);
                if (hit.sect >= 0) world.mines.push_back({ from, { hit.x, hit.y, hit.z }, s.owner });
            }
        }
    }
}

void addRooms(Snapshot& world)
{
    world.rooms.resize(numsectors);
    for (int n = 0; n < numsectors; ++n)
    {
        auto const& sec = sector[n];
        auto& room = world.rooms[n];
        room.mirror = sec.ceilingpicnum == MIRROR || sec.floorpicnum == MIRROR;
        room.damaging = sec.floorpicnum == FLOORSLIME || sec.floorpicnum == HURTRAIL
            || sec.floorpicnum == FLOORPLASMA || sec.floorpicnum == PURPLELAVA || sec.ceilingpicnum == PURPLELAVA;
        room.externalOperator = (sec.lotag & 16384) != 0;
    }
    for (int i = 0; i < g_animateCnt; ++i)
        if (validSector(g_animateSect[i])) world.rooms[g_animateSect[i]].moving = true;
    for (int status : { STAT_ACTIVATOR, STAT_STANDABLE })
    {
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            if (validSector(s.sectnum) && (s.picnum == ACTIVATOR || s.picnum == ACTIVATORLOCKED || s.picnum == MASTERSWITCH))
                world.rooms[s.sectnum].externalOperator = true;
        }
    }
    for (int n = 0; n < numsectors; ++n)
    {
        auto const& sec = sector[n];
        Room& room = world.rooms[n];
        if (room.mirror) continue;
        int64_t x = 0, y = 0;
        for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
        {
            auto const& a = wall[w];
            x += a.x;
            y += a.y;
            if (!validSector(a.nextsector) || world.rooms[a.nextsector].mirror || a.overpicnum == MIRROR) continue;
            auto const& next = world.rooms[a.nextsector];
            bool const useWall = a.lotag > 0 && CheckDoorTile(a.picnum) != 0;
            if ((a.cstat & 1) && !useWall) continue;
            auto const& b = wall[a.point2];
            int const mx = int((int64_t(a.x) + b.x) / 2), my = int((int64_t(a.y) + b.y) / 2);
            int32_t fromCz, fromFz, toCz, toFz;
            getzsofslope(n, mx, my, &fromCz, &fromFz);
            getzsofslope(a.nextsector, mx, my, &toCz, &toFz);
            int const opening = std::min(fromFz, toFz) - std::max(fromCz, toCz);
            int const tag = sector[a.nextsector].lotag;
            int const oper = !next.externalOperator && isanearoperator(tag) ? a.nextsector
                : !room.externalOperator && isanunderoperator(sec.lotag) ? n : -1;
            bool const door = ((a.cstat & 1) != 0 || opening < (38 << 8)) && (useWall || oper >= 0);
            if (opening < (30 << 8) && !door) continue;
            int const width = std::max(1, int(distance({ a.x, a.y, 0 }, { b.x, b.y, 0 })));
            bool const narrow = width < 336;
            // A short wall split on a continuous floor is not a narrow opening.
            if (narrow && (fromFz != toFz || fromCz != toCz)) continue;
            // Normal directed to the neighbor. Move beyond the seam before choosing a new goal.
            vec3_t point{ mx, my, toFz - world.height };
            for (int inset : { 96, 48, 16, 4 })
            {
                int const px = mx + int((int64_t(b.y) - a.y) * inset / width);
                int const py = my + int((int64_t(a.x) - b.x) * inset / width);
                if (!inside_p(px, py, a.nextsector)) continue;
                point.x = px;
                point.y = py;
                break;
            }
            bool const moving = (oper >= 0 && world.rooms[oper].moving) || (useWall && G_CheckActivatorMotion(a.lotag));
            room.portals.push_back({ point, point, a.nextsector, fromFz - toFz, w, oper,
                                    door ? Passage::Door : Passage::Walk, moving, narrow });
        }
        int const count = std::max(1, int(sec.wallnum));
        room.center = { int(x / count), int(y / count), sec.floorz - world.height };
    }

    for (int i = headspritestat[STAT_TRANSPORT]; i >= 0; i = nextspritestat[i])
    {
        auto const& src = sprite[i];
        if (src.owner == i || !E_SpriteIsValid(src.owner) || !validSector(src.sectnum) || !actor[i].t_data[4]) continue;
        auto const& dst = sprite[src.owner];
        if (!validSector(dst.sectnum) || dst.sectnum == src.sectnum || world.rooms[dst.sectnum].mirror) continue;
        auto const lotag = sector[src.sectnum].lotag;
        Passage passage;
        if (lotag == 0) passage = Passage::Transport;
        else if (lotag == ST_1_ABOVE_WATER) passage = Passage::Dive;
        else if (lotag == ST_2_UNDERWATER) passage = Passage::Surface;
        else continue;
        vec3_t const entry{ src.x, src.y, src.z - world.height };
        vec3_t const exit{ dst.x, dst.y, dst.z - world.height };
        world.rooms[src.sectnum].portals.push_back({ entry, exit, dst.sectnum, 0, MAXWALLS + i, -1, passage, false, false });
    }
}

bool wallForMine(vec3_t const& pos, int sect, int angle, int maxDistance)
{
    hitdata_t hit{};
    hitscan(&pos, sect, sintable[(angle + 512) & 2047], sintable[angle], 0, &hit, CLIPMASK1);
    if (hit.wall < 0 || hit.sprite >= 0 || !validSector(hit.sect) || sector[hit.sect].lotag > 2) return false;
    auto const& w = wall[hit.wall];
    if ((w.cstat & 16) || w.overpicnum == BIGFORCE || w.overpicnum == MIRROR) return false;
    if (w.nextsector >= 0 && sector[w.nextsector].lotag > 2) return false;
    return distance(pos, { hit.x, hit.y, hit.z }) < maxDistance;
}

void observeMinePosition(BotState& bot)
{
    if (sector[bot.sector].lotag > 2 || bot.armedMines > 0) return;
    auto const& room = sector[bot.sector];
    double nearest = 1250.;
    for (int w = room.wallptr, end = w + room.wallnum; w < end; ++w)
    {
        auto const& a = wall[w];
        if (a.nextsector >= 0 || (a.cstat & 16) || a.overpicnum == BIGFORCE || a.overpicnum == MIRROR) continue;
        auto const& b = wall[a.point2];
        double const x = double(b.x) - a.x, y = double(b.y) - a.y;
        double const length = std::hypot(x, y);
        if (length < 384.) continue;
        double const t = clamp(((double(bot.pos.x) - a.x) * x + (double(bot.pos.y) - a.y) * y) / (length * length), .2, .8);
        // Just inside the wall, close enough to set a mine while moving sideways.
        vec3_t const spot{ int(a.x + x * t - y * 232. / length), int(a.y + y * t + x * 232. / length), bot.pos.z };
        double const travel = distance(bot.pos, spot);
        if (travel >= nearest || !inside_p(spot.x, spot.y, bot.sector)
            || !visible(bot.pos, bot.sector, spot, bot.sector)) continue;
        nearest = travel;
        bot.trapPosition = spot;
        bot.hasTrapPosition = true;
    }
}

vec3_t spriteCenter(int p)
{
    auto const& s = sprite[p];
    return { s.x, s.y, s.z - 2 * (s.yrepeat * tilesiz[s.picnum].y) };
}

vec3_t velocity(DukePlayer_t const& p)
{
    auto const speed = [](double delta, int limit) { return std::abs(delta) <= limit ? int(delta) : 0; };
    return { speed(double(p.pos.x) - p.opos.x, 480), speed(double(p.pos.y) - p.opos.y, 480),
             speed(double(p.pos.z) - p.opos.z, 1536) };
}

void observe(Snapshot& world, int slot)
{
    DukePlayer_t const& p = *g_player[slot].ps;
    auto& bot = world.players[slot];
    bot.token = slotStates[slot].token;
    bot.out = rules::spectating(slot);
    bot.down = rules::downed(slot);
    if (!E_SpriteIsValid(p.i)) return;
    bot.sprite = p.i;
    bot.health = sprite[p.i].extra;
    bot.sector = validSector(p.cursectnum) ? p.cursectnum : -1;
    if (bot.health <= 0 || bot.sector < 0 || bot.down || bot.out) return;
    bot.angle = normalizeAngle(fix16_to_int(p.q16ang));
    bot.pos = p.pos;
    bot.stuck = slotStates[slot].stuck;
    bot.maxHealth = p.max_player_health;
    bot.maxArmor = p.max_shield_amount;
    bot.ownedWeapons = p.gotweapon;
    bot.weapon = p.curr_weapon;
    bot.kickback = p.kickback_pic;
    bot.step = p.autostep;
    bot.shrunk = sprite[p.i].xrepeat < (world.duke ? 32 : 8);
    bot.jetpack = p.jetpack_on != 0;
    bot.underwater = sector[bot.sector].lotag == ST_2_UNDERWATER;
    bot.shielded = rules::spawnProtected(slot);
    auto const& state = slotStates[slot];
    if (int32_t(world.tick - state.retryAt) < 0) bot.avoidPickup = state.avoidPickup;
    for (size_t i = 0; i < state.failedPortals.size(); ++i)
    {
        auto const& blocked = state.failedPortals[i];
        if (int32_t(world.tick - blocked.second) < 0) bot.avoidPortals[i] = blocked.first;
    }
    for (int w = 0; w < MAX_WEAPONS; ++w)
    {
        bot.ammo[w] = p.ammo_amount[w];
        bot.maxAmmo[w] = p.max_ammo_amount[w];
    }
    for (int i = 0; i < GET_MAX; ++i) bot.inventory[i] = p.inv_amount[i];
    if (GTFLAGS(GAMETYPE_WEAPSTAY))
        for (int i = 0; i < p.weapreccnt; ++i) bot.collectedWeapons.push_back(p.weaprecs[i]);

    for (auto const& mine : world.mines)
        bot.armedMines += mine.owner == p.i;
    for (int i = 0; i < Directions; ++i)
    {
        int const angle = i * 2048 / Directions;
        auto& probe = bot.probes[i];
        probe.sector = p.cursectnum;
        probe.pos = p.pos;
        clipmove(&probe.pos, &probe.sector, sintable[(angle + 512) & 2047] * ProbeDistance,
                 sintable[angle] * ProbeDistance, 164, 4 << 8, p.autostep, CLIPMASK0);
        if (validSector(probe.sector))
            probe.deepDrop = probe.sector != p.cursectnum
                && getflorzofslope(probe.sector, probe.pos.x, probe.pos.y) - p.truefz > DangerousDrop;
        else probe.sector = -1;
    }
    if (world.duke && armed(bot, TRIPBOMB_WEAPON) && (bot.armedMines == 0 || bot.weapon == TRIPBOMB_WEAPON))
    {
        for (int i = 0; i < Directions; ++i)
        {
            int const turn = ((i + 1) / 2) * ((i & 1) ? 1 : -1) * (2048 / Directions);
            int const angle = normalizeAngle(bot.angle + turn);
            if (!wallForMine(p.pos, bot.sector, angle, 275)) continue;
            bot.trapMount = angle;
            break;
        }
        if (bot.trapMount < 0) observeMinePosition(bot);
    }

    for (int enemy = 0; enemy < MAXPLAYERS; ++enemy)
    {
        if (enemy == slot || !playing(enemy) || !g_player[enemy].ps) continue;
        auto const& other = *g_player[enemy].ps;
        if (!E_SpriteIsValid(other.i) || !validSector(other.cursectnum) || rules::spectating(enemy)) continue;
        if (sprite[other.i].extra > 0 && distance(bot.pos, other.pos) < 480.
            && std::abs(double(bot.pos.z) - other.pos.z) < (35 << 8)) bot.nearbyPlayers.push_back(other.pos);
        if (rules::coop() || (rules::teams() && p.team == other.team))
        {
            if (rules::downed(enemy) && visible(bot.pos, bot.sector, other.pos, other.cursectnum))
                bot.alliesDown.push_back(other.pos);
            continue;
        }
        if (sprite[other.i].extra <= 0 || rules::downed(enemy)) continue;
        vec3_t const aim = spriteCenter(other.i);
        bot.threats.push_back({ aim, velocity(other), other.i, other.cursectnum, sprite[other.i].extra,
                                visible(bot.pos, bot.sector, aim, other.cursectnum), rules::spawnProtected(enemy) });
    }
    if (rules::coop())
    {
        for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR })
        {
            for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
            {
                auto const& s = sprite[i];
                if (s.extra <= 0 || !s.xrepeat || !A_CheckEnemySprite(&s) || !validSector(s.sectnum)) continue;
                auto const aim = spriteCenter(i);
                if (distance(bot.pos, aim) > 16000.) continue;
                auto const enemyVelocity = vec3_t{ mulscale14(s.xvel, sintable[(s.ang + 512) & 2047]),
                                                   mulscale14(s.xvel, sintable[s.ang & 2047]), s.zvel / 2 };
                bool const seen = visible(bot.pos, bot.sector, aim, s.sectnum);
                bot.threats.push_back({ aim, enemyVelocity, i, s.sectnum, s.extra, seen, false });
            }
        }
    }
}

bool reachableDoor(DukePlayer_t const& p, int wallNum, int doorSector)
{
    if (wallNum < 0 || wallNum >= numwalls) return false;
    auto const& wanted = wall[wallNum];
    int const angle = normalizeAngle(fix16_to_int(p.q16ang));
    for (int height : { 0, ZOFFSET3, ZOFFSET2 })
    {
        int16_t hitSector = -1, hitWall = -1, hitSprite = -1;
        int32_t nearDistance = 0;
        neartag(p.pos.x, p.pos.y, p.pos.z + height, p.cursectnum, angle,
                &hitSector, &hitWall, &hitSprite, &nearDistance, 1280, 1, nullptr);
        if (hitSprite >= 0) return false;
        if (hitWall >= 0 || hitSector >= 0)
            return (hitWall == wallNum && wanted.lotag > 0 && CheckDoorTile(wanted.picnum))
                || (doorSector >= 0 && hitSector == doorSector);
    }
    return p.cursectnum == doorSector && isanunderoperator(sector[doorSector].lotag);
}

// Projectiles use a different vertical scale from hitscan attacks in A_Shoot.
int aimHorizon(vec3_t const& pos, vec3_t const& aim, int projectileSpeed)
{
    double const horizontalRange = std::max(1., distance(pos, aim));
    double const scale = projectileSpeed ? (2. * projectileSpeed / 81.) : 8.;
    return int(clamp((double(pos.z) - aim.z) * scale / horizontalRange + 100., double(HORIZ_MIN), double(HORIZ_MAX)));
}

} // namespace

void update(uint32_t tick, uint32_t botMask)
{
    currentTick = tick;
    Decisions result;
    if (worker.take(result))
    {
        for (int p = 0; p < MAXPLAYERS; ++p)
            if ((botMask & BIT(p)) && result[p].token == slotStates[p].token)
                slotStates[p].plan = result[p];
    }
    bool urgent = false;
    for (int p = 0; p < MAXPLAYERS; ++p)
    {
        if (!(botMask & BIT(p)) || !g_player[p].ps) continue;
        auto& state = slotStates[p];
        auto const& player = *g_player[p].ps;
        vec3_t const pos = player.pos;
        state.stuck = distance(pos, state.lastPos) < 12. ? std::min(39, state.stuck + 1) : 0;
        state.lastPos = pos;
        if (E_SpriteIsValid(player.i))
        {
            int const health = sprite[player.i].extra;
            urgent |= health < state.health && (health <= 0 || player.inv_amount[GET_FIRSTAID] > 0);
            state.health = health;
        }
        if (distance(pos, state.progressPos) >= 768.
            || (player.jetpack_on && std::abs(double(pos.z) - state.progressPos.z) >= (20 << 8)))
        {
            state.lastProgress = tick;
            state.progressPos = pos;
        }
        else if (tick - state.lastProgress >= 2 * TickRate)
        {
            if (state.plan.portal >= 0)
            {
                auto oldest = std::min_element(state.failedPortals.begin(), state.failedPortals.end(),
                    [](auto const& a, auto const& b) { return int32_t(a.second - b.second) < 0; });
                *oldest = { state.plan.portal, tick + NavigationRetryDelay };
            }
            else if (state.plan.pickupSprite >= 0)
            {
                state.avoidPickup = state.plan.pickupSprite;
                state.retryAt = tick + NavigationRetryDelay;
            }
            state.lastProgress = tick;
        }
    }
    bool const changed = currentMask != botMask;
    currentMask = botMask;
    if (!botMask || (!changed && !urgent && int32_t(tick - nextSnapshot) < 0) || numsectors <= 0) return;
    nextSnapshot = tick + PlanningInterval;
    Snapshot snapshot;
    snapshot.tick = tick;
    snapshot.mask = botMask;
    snapshot.height = PHEIGHT;
    snapshot.duke = !RR;
    snapshot.splashRadius = g_rpgRadius;
    snapshot.instantHitscan = rules::instantHitscan();
    for (int i = 0; i < MAX_WEAPONS; ++i) snapshot.weaponIds[i] = i;
    for (int i = 0; i < MAX_WEAPONS; ++i)
    {
        int const mapped = DynamicWeaponMap[i];
        if (static_cast<unsigned>(mapped) < MAX_WEAPONS) snapshot.weaponIds[mapped] = i;
    }
    addRooms(snapshot);
    addPickups(snapshot);
    for (int p = 0; p < MAXPLAYERS; ++p)
        if ((botMask & BIT(p)) && g_player[p].ps) observe(snapshot, p);
    worker.submit(std::move(snapshot));
}

input_t input(int slot)
{
    input_t command{};
    auto& state = slotStates[slot];
    auto const& plan = state.plan;
    auto const* p = g_player[slot].ps;
    if (!p || !E_SpriteIsValid(p->i) || plan.token != state.token || currentTick - plan.tick > PlanLifetime) return command;
    if (sprite[p->i].extra <= 0 || rules::downed(slot) || rules::spectating(slot))
    {
        if (plan.respawn && !rules::spectating(slot) && (rules::downed(slot) || (currentTick & 1)))
            command.bits = BIT(SK_OPEN);
        return command;
    }
    if (plan.move < 0 || !validSector(p->cursectnum)) return command;

    int look = plan.look;
    int horizon = 100;
    int const health = sprite[p->i].extra;
    bool canAttack = E_SpriteIsValid(plan.targetId) && sprite[plan.targetId].extra > 0
        && health >= p->max_player_health && sprite[p->i].xrepeat >= (RR ? 8 : 32) && !rules::spawnProtected(slot);
    if (canAttack && sprite[plan.targetId].picnum == APLAYER)
    {
        int const target = P_Get(plan.targetId);
        canAttack = playing(target) && rules::damageAllowed(target, slot) && !rules::coop()
            && (!rules::teams() || g_player[target].ps->team != p->team);
    }
    if (canAttack)
    {
        look = getangle(plan.aim.x - p->pos.x, plan.aim.y - p->pos.y);
        vec3_t const barrel{ p->pos.x, p->pos.y, p->pos.z + p->pyoff + (4 << 8) };
        horizon = aimHorizon(barrel, plan.aim, plan.projectileSpeed);
    }
    int const turn = angleDifference(fix16_to_int(p->q16ang), look);
    int const pitch = horizon - fix16_to_int(p->q16horiz) - fix16_to_int(p->q16horizoff);
    command.q16avel = fix16_from_int(clamp(turn, -112, 112));
    command.q16horz = fix16_from_int(clamp(pitch, -24, 24));
    command.fvel = mulscale9(plan.speed, sintable[(plan.move + 512) & 2047]) + p->fric.x;
    command.svel = mulscale9(plan.speed, sintable[plan.move]) + p->fric.y;
    command.extbits = 1;
    command.bits = BIT(SK_RUN) | BIT(SK_AIMMODE);
    if (plan.open && !p->toggle_key_flag && (plan.portal < 0 || currentTick - state.usedDoorAt >= TickRate / 2)
        && (plan.portal < 0 || (std::abs(turn) <= 64 && reachableDoor(*p, plan.portal, plan.doorSector))))
    {
        command.bits |= BIT(SK_OPEN);
        state.usedDoorAt = currentTick;
    }
    if (plan.jump && (p->jetpack_on || (currentTick & 7) > 2)) command.bits |= BIT(SK_JUMP);
    if (plan.crouch) command.bits |= BIT(SK_CROUCH);
    if (plan.useMedkit && p->inv_amount[GET_FIRSTAID] > 0 && health < p->max_player_health)
    {
        if (!p->interface_toggle_flag) command.bits |= BIT(SK_MEDKIT);
    }
    else if (plan.useSteroids && p->inv_amount[GET_STEROIDS] == 400)
    {
        if (!p->interface_toggle_flag) command.bits |= BIT(SK_STEROIDS);
    }
    else if (plan.toggleJetpack && ((plan.climb != 0) != (p->jetpack_on != 0)))
    {
        if (!p->interface_toggle_flag) command.bits |= BIT(SK_JETPACK);
    }
    else if ((canAttack || plan.placeMine) && plan.weapon >= 0 && plan.weapon != p->curr_weapon)
    {
        if (!p->interface_toggle_flag && plan.weapon < 10) command.bits |= uint32_t(plan.weapon + 1) << SK_WEAPON_BITS;
    }
    else if (plan.placeMine && p->curr_weapon == plan.weapon && std::abs(turn) <= 16 && std::abs(pitch) <= 5
             && wallForMine(p->pos, p->cursectnum, normalizeAngle(look), 279))
        command.bits |= BIT(SK_FIRE);
    else if (canAttack && p->curr_weapon == plan.weapon && std::abs(turn) <= 20 && std::abs(pitch) <= 9)
    {
        vec3_t const target = spriteCenter(plan.targetId);
        auto const targetSector = sprite[plan.targetId].sectnum;
        int16_t projectedSector = plan.targetSector;
        updatesector(plan.aim.x, plan.aim.y, &projectedSector);
        bool const explosive = p->curr_weapon == RPG_WEAPON || p->curr_weapon == DEVISTATOR_WEAPON;
        if ((!explosive || distance(p->pos, plan.aim) > g_rpgRadius + 400.)
            && visible(p->pos, p->cursectnum, target, targetSector)
            && visible(p->pos, p->cursectnum, plan.aim, projectedSector)) command.bits |= BIT(SK_FIRE);
    }
    return command;
}

void clearSlot(int slot)
{
    auto const token = slotStates[slot].token + 1;
    slotStates[slot] = SlotState{};
    slotStates[slot].token = token;
    currentMask &= ~BIT(slot);
    nextSnapshot = currentTick;
}

void reset()
{
    worker.reset();
    slotStates = {};
    currentMask = currentTick = nextSnapshot = 0;
}

void stop()
{
    worker.stop();
    reset();
}

} }
#endif // NETCODE_DISABLE
