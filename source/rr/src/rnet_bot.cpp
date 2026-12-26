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
// At this input Duke covers roughly 560 map units by the apex of a jump.
constexpr int LedgeJumpSpeed = 50;
constexpr int LedgeRunUp = 560;
constexpr int DangerousDrop = 64 << 8;
constexpr int LongDrop = 72 << 8;
constexpr int MaxSlimeCrossing = 4096;
constexpr int NarrowPortalWidth = 336;
constexpr int BotRunInput = 80 << 5;
constexpr int DefensiveRange = 4200;
constexpr int TrappedDefensiveRange = 7200;
constexpr int RecoveryDefensiveRange = 9600;
constexpr double Unreachable = std::numeric_limits<double>::infinity();
// Rockets move at half their nominal xvel of 644 in A_MoveSprite.
constexpr int RocketSpeed = 322;
constexpr int ShrinkerSpeed = 384;
constexpr int StompRepeatThreshold = 32;
constexpr double StompApproachRange = 1400.;
constexpr double StompCrouchRange = 768.;

enum class PickupKind { Weapon, Ammo, Health, Armor, Inventory, AccessCard };
enum class Passage { Walk, Door, Transport, Dive, Surface, Fall, CrossSlime, LedgeJump };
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
    bool moving, narrow, escapeOnly = false;
    int controlTag = 0, blocker = -1;
    int pool = -1, shore = -1; // Intermediate sector and exit wall of a slime crossing.
};
struct Room
{
    vec3_t center;
    std::vector<Portal> portals;
    bool damaging = false, severeHazard = false, mirror = false, externalOperator = false, moving = false;
    bool hazardRim = false, concave = false, activeForcefield = false;
    bool flatSlime = false, crawlspace = false, platform = false;
    int activatorTag = 0, lockTag = 0, rotatingPanel = -1;
    bool triggerOnly = false;
    int64_t ceilingTravel = 0, floorTravel = 0;
};
struct DoorControl
{
    vec3_t pos;
    int sprite, sector, tag, accessMask;
    bool unlocks;
};
struct MovementObstacle
{
    vec3_t pos{};
    int sprite = -1, sector = -1, extentX = 0, extentY = 0;
};
struct ObstacleDetour
{
    MovementObstacle obstacle;
    uint32_t until = 0;
    int source = -1, destination = -1, forward = 0, side = 0;
};
struct MovementProbe
{
    vec3_t pos;
    int16_t sector;
    bool deepDrop, touchesForcefield;
    MovementObstacle obstacle;
};
struct Threat
{
    vec3_t pos, velocity;
    int id, sector, health;
    bool visible, protectedTarget;
    uint32_t attackUntil = 0;
    bool stompable = false;
};
struct Tripwire
{
    vec3_t origin, end;
    int owner;
};
struct PanelApproach
{
    vec3_t aim{}, pivot{}, waypoint{};
    int portal = -1, effect = -1, wall = -1;
    double radius = 0.;
    bool closed = false, moving = false, hasBypass = false;
};
struct DuctRoute
{
    // Keep an approach across planning ticks, including a jump from a platform.
    // A retreat without a through exit is a short stay behind cover.
    int sector = -1, exit = -1;
    uint32_t until = 0;
    bool retreat = false;
};
struct BotState
{
    vec3_t pos;
    vec3_t trapPosition;
    std::array<MovementProbe, Directions> probes{};
    ObstacleDetour detour;
    PanelApproach panel;
    DuctRoute duct;
    uint32_t enteredAt = 0;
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
    int trapMount = -1, armedMines = 0, avoidPickup = -1, accessMask = 0;
    int shore = -1;
    int enteredFrom = -1, jumpTo = -1, cornerPortal = -1, patrol = -1;
    vec3_t landing{}, corner{};
    bool grounded = false;
    bool hasTrapPosition = false;
    bool shrunk = false, jetpack = false, underwater = false, surfaceWater = false;
    bool down = false, out = false, shielded = false;
};
struct Snapshot
{
    std::vector<Room> rooms;
    std::vector<int> ducts;
    std::vector<DoorControl> controls;
    std::vector<Pickup> pickups;
    std::vector<Tripwire> mines;
    std::array<BotState, MAXPLAYERS> players{};
    std::array<int, MAX_WEAPONS> weaponIds{};
    uint32_t tick = 0, mask = 0;
    int splashRadius = 0, height = 0;
    bool duke = false;
};
struct Plan
{
    uint32_t token = 0, tick = 0;
    uint32_t recoveryFireUntil = 0;
    int move = -1, speed = 80, weapon = -1, look = -1, climb = 0;
    int targetId = -1, weaponKind = -1, pickup = -1, pickupSprite = -1;
    int stompTarget = -1;
    int portal = -1, doorSector = -1, controlSprite = -1, controlTag = 0, blocker = -1;
    int walkFrom = -1, walkTo = -1;
    int jumpTo = -1, patrol = -1;
    int pool = -1, shore = -1;
    int panel = -1, panelWall = -1;
    vec3_t leadOffset{}, approach{};
    ObstacleDetour detour;
    DuctRoute duct;
    bool respawn = false, open = false, jump = false, crouch = false, useMedkit = false;
    bool useSteroids = false, toggleJetpack = false, placeMine = false, precise = false, defensiveFire = false;
    bool retrySafeWalk = false, retryLongWalk = false, alternateEntry = false;
    bool roundingCorner = false;
};
using Decisions = std::array<Plan, MAXPLAYERS>;

struct SlotState
{
    Plan plan;
    uint32_t token = 0, lastProgress = 0, retryAt = 0, usedDoorAt = 0, enteredAt = 0;
    int lastSector = -1, enteredFrom = -1, enteredBy = -1, entryPickup = -1;
    std::array<std::pair<int, uint32_t>, 3> failedPortals{{ { -1, 0 }, { -1, 0 }, { -1, 0 } }};
    vec3_t lastPos{}, progressPos{};
    int stuck = 0, health = 0, avoidPickup = -1;
};
std::array<SlotState, MAXPLAYERS> slotStates;
enum class HazardRegion : uint8_t { Clear, Adjacent, Inside };
std::vector<HazardRegion> hazardRegions;
uint32_t currentTick = 0, currentMask = 0, nextSnapshot = 0;

bool validSector(int s) { return static_cast<unsigned>(s) < static_cast<unsigned>(numsectors); }

bool activeForcefield(int w)
{
    if (w < 0 || w >= numwalls || !(wall[w].cstat & 1)) return false;
    int const tile = G_GetForcefieldPicnum(w);
    return static_cast<unsigned>(tile) < MAXTILES && DYNAMICTILEMAP(tile) == W_FORCEFIELD__STATIC;
}

bool touchesForcefield(int collision)
{
    return (collision & 0xc000) == 0x8000 && activeForcefield(collision & 0x3fff);
}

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

int projectileSplashRadius(int staticWeapon, int radius)
{
    if (staticWeapon == RPG_WEAPON__STATIC) return radius;
    if (staticWeapon == DEVISTATOR_WEAPON__STATIC) return radius / 2;
    return 0;
}

bool armed(BotState const& bot, int weapon)
{
    return weapon >= 0 && weapon < MAX_WEAPONS && (bot.ownedWeapons & BIT(weapon)) && bot.ammo[weapon] > 0;
}

int clearingWeapon(Snapshot const& world, BotState const& bot)
{
    for (int kind : { PISTOL_WEAPON__STATIC, CHAINGUN_WEAPON__STATIC, SHOTGUN_WEAPON__STATIC })
        if (armed(bot, world.weaponIds[kind])) return world.weaponIds[kind];
    return -1;
}

int combatWeapon(Snapshot const& world, BotState const& bot, double range)
{
    int const close[] = { SHOTGUN_WEAPON__STATIC, CHAINGUN_WEAPON__STATIC, FREEZE_WEAPON__STATIC, SHRINKER_WEAPON__STATIC };
    int const longRangeWeapons[] = { RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC, CHAINGUN_WEAPON__STATIC,
                                    SHOTGUN_WEAPON__STATIC, SHRINKER_WEAPON__STATIC, FREEZE_WEAPON__STATIC };
    if (range < std::max(world.splashRadius + 600, 3000))
    {
        for (int weapon : close)
            if (armed(bot, world.weaponIds[weapon])) return weapon;
        for (int weapon : { DEVISTATOR_WEAPON__STATIC, RPG_WEAPON__STATIC })
            if (range > projectileSplashRadius(weapon, world.splashRadius) + 850. && armed(bot, world.weaponIds[weapon]))
                return weapon;
    }
    else
    {
        for (int weapon : longRangeWeapons)
            if (armed(bot, world.weaponIds[weapon])) return weapon;
    }
    return -1;
}

struct Route
{
    double cost = Unreachable;
    Portal const* first = nullptr;
    vec3_t arrival{};
    DoorControl const* activation = nullptr;
    bool crossesSlime = false;
    int ductEntry = -1; // First sector of the current run of low ceilings.
};
struct AvailableControl
{
    DoorControl const* control;
    double cost;
};

bool validShore(Snapshot const& world, Portal const& exit, int step)
{
    auto const& bank = world.rooms[exit.destination];
    return exit.passage == Passage::Walk && !exit.narrow && !exit.moving && exit.rise >= 0 && exit.rise <= step
        && !bank.damaging && !bank.severeHazard && !bank.moving;
}

bool avoiding(BotState const& bot, int portal)
{
    return std::find(bot.avoidPortals.begin(), bot.avoidPortals.end(), portal) != bot.avoidPortals.end();
}

// Find the first portal on the cheapest path to every reachable sector. Travel
// through closed doors, jumps and damaging floors has an added cost.
std::vector<Route> routes(Snapshot const& world, BotState const& bot, bool escaping, std::vector<AvailableControl> const& controls = {})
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
            if (portal.escapeOnly && !escaping) continue;
            if (avoiding(bot, portal.id)) continue;
            if (portal.passage == Passage::CrossSlime && (portal.destination == entry.second || avoiding(bot, portal.shore)))
                continue;
            auto const& destination = world.rooms[portal.destination];
            bool const door = portal.passage == Passage::Door;
            auto const* activation = from.activation;
            double controlCost = 0.;
            if (portal.controlTag)
            {
                if (activation && activation->tag != portal.controlTag) continue;
                if (!activation)
                {
                    auto const found = std::find_if(controls.begin(), controls.end(), [&](AvailableControl const& entry) {
                        return entry.control->tag == portal.controlTag;
                    });
                    if (found == controls.end()) continue;
                    activation = found->control;
                    controlCost = found->cost + distance(activation->pos, portal.pos) * .5;
                }
            }
            if (portal.rise > JumpRise && !canFly && !door && portal.passage != Passage::LedgeJump) continue;
            // A shrunken player moves too low to step up even a small curb.
            if (world.duke && bot.shrunk && !bot.jetpack && !door && portal.rise > 0) continue;
            if (portal.blocker >= 0 && (bot.shrunk || clearingWeapon(world, bot) < 0)) continue;
            // A pit or an active crusher can kill a bot before its next planned move.
            if (destination.severeHazard && !world.rooms[entry.second].severeHazard) continue;
            if (destination.damaging && portal.rise < -DangerousDrop && !canFly) continue;
            double cost = from.cost + distance(from.arrival, portal.pos) + 128 + controlCost;
            if (door) cost += 1200;
            if (portal.passage == Passage::Dive || portal.passage == Passage::Surface) cost += 700;
            if (portal.passage == Passage::Fall) cost += 1200;
            if (portal.passage == Passage::LedgeJump) cost += distance(portal.pos, portal.arrival);
            if (portal.rise > bot.step) cost += 500;
            if (portal.rise < -LongDrop && !canFly) cost += 2200;
            if (portal.passage == Passage::CrossSlime)
            {
                double const exposure = distance(portal.pos, portal.arrival);
                cost += bot.inventory[GET_BOOTS] > 0 || bot.jetpack ? exposure + 400. : exposure * 1.5 + 1200.;
            }
            if (destination.damaging) cost += bot.inventory[GET_BOOTS] > 0 ? 900 : 3600;
            Route& to = result[portal.destination];
            if (cost < to.cost)
            {
                to = { cost, from.first ? from.first : &portal, portal.arrival, activation,
                       from.crossesSlime || portal.passage == Passage::CrossSlime };
                if (destination.crawlspace) to.ductEntry = from.ductEntry >= 0 ? from.ductEntry : portal.destination;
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
    // Duke's pickups reject shrunken players. Keep moving until normal size.
    if (world.duke && bot.shrunk) return 0;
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
        case PickupKind::AccessCard:
            return (bot.accessMask & index) ? 0.f : pickup.value;
        case PickupKind::Weapon:
            if (pickup.weaponStays && std::find(bot.collectedWeapons.begin(), bot.collectedWeapons.end(), pickup.tile)
                                      != bot.collectedWeapons.end()) return 0;
            if (index == HANDBOMB_WEAPON__STATIC)
            {
                int const weapon = world.weaponIds[index];
                return bot.ammo[weapon] < bot.maxAmmo[weapon] ? pickup.value : 0.f;
            }
            if (!armed(bot, world.weaponIds[index])) return pickup.value + (hasGoodWeapon ? 0.f : pickup.value);
            // Weapon-stay pickups can only be collected once. Target ammo boxes for replenishment.
            return 0;
        case PickupKind::Ammo:
        {
            int const weapon = world.weaponIds[index];
            if (bot.ammo[weapon] >= bot.maxAmmo[weapon]) return 0;
            // Ammo can be collected before the weapon. Stock up while exploring a duct.
            if (!(bot.ownedWeapons & BIT(weapon))) return world.rooms[pickup.sector].crawlspace ? pickup.value : 0.f;
            return bot.ammo[weapon] == 0 ? pickup.value + (hasGoodWeapon ? 30.f : 125.f) : pickup.value;
        }
        case PickupKind::Inventory:
            if (bot.inventory[index] == 0)
                return index == GET_FIRSTAID && bot.health < bot.maxHealth ? 185.f : pickup.value;
            return 0;
    }
    return 0;
}

bool recoveryPickup(Pickup const& pickup)
{
    return pickup.kind == PickupKind::Health || (pickup.kind == PickupKind::Inventory && pickup.kindIndex == GET_FIRSTAID);
}

vec3_t leadOffset(vec3_t const& source, vec3_t const& target, vec3_t const& velocity, int speed)
{
    double const dx = double(target.x) - source.x;
    double const dy = double(target.y) - source.y;
    double const time = netBotInterceptTime(dx, dy, velocity.x, velocity.y, speed, 40.);
    return { int(velocity.x * time), int(velocity.y * time), int(velocity.z * std::min(10., time)) };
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

int movement(Snapshot const& world, BotState const& bot, int desired, bool leavingDanger, int pool)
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
        // When wedged against a jamb, a sideways step can score below
        // pressing straight into it. Favor a probe with room to move.
        if (world.duke && bot.stuck >= 6 && moved < 64.) score -= 256.;
        if (probe.touchesForcefield) score -= 1200.;
        if (probe.sector >= 0 && probe.sector != pool)
        {
            auto const& next = world.rooms[probe.sector];
            if (next.mirror) score -= 4000.;
            if (next.severeHazard && !world.rooms[bot.sector].severeHazard) score -= 4000.;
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

void detourAroundObstacle(Snapshot const& world, BotState const& bot, Portal const& edge,
                          double range, int& desired, Plan& plan)
{
    constexpr int AnglePerProbe = 2048 / Directions;
    auto const probeIndex = [](int angle) { return ((angle + AnglePerProbe / 2) / AnglePerProbe) % Directions; };
    auto detour = bot.detour;
    if ((detour.obstacle.sprite < 0 && detour.obstacle.sector < 0)
        || detour.source != bot.sector || detour.destination != edge.destination
        || int32_t(world.tick - detour.until) >= 0)
    {
        auto const& probe = bot.probes[probeIndex(desired)];
        if (probe.obstacle.sector < 0 && (probe.obstacle.sprite < 0 || range >= 1100.)) return;

        // Clear the obstacle's side before turning back toward the portal.
        detour.obstacle = probe.obstacle;
        detour.until = world.tick + 2 * TickRate;
        detour.source = bot.sector;
        detour.destination = edge.destination;
        detour.forward = normalizeAngle((desired + 256) & ~511);
        int const left = normalizeAngle(detour.forward + 512);
        int const right = normalizeAngle(detour.forward - 512);
        auto const& leftProbe = bot.probes[probeIndex(left)];
        auto const& rightProbe = bot.probes[probeIndex(right)];
        double const leftTravel = distance(bot.pos, leftProbe.pos);
        double const rightTravel = distance(bot.pos, rightProbe.pos);
        double const side = left == 0 ? double(bot.pos.x) - detour.obstacle.pos.x
            : left == 512 ? double(bot.pos.y) - detour.obstacle.pos.y
            : left == 1024 ? double(detour.obstacle.pos.x) - bot.pos.x : double(detour.obstacle.pos.y) - bot.pos.y;
        detour.side = leftTravel > rightTravel + 64. ? left : rightTravel > leftTravel + 64. ? right : side >= 0. ? left : right;
    }

    auto const progress = [&](int angle) {
        switch (angle)
        {
            case 0: return double(bot.pos.x) - detour.obstacle.pos.x;
            case 512: return double(bot.pos.y) - detour.obstacle.pos.y;
            case 1024: return double(detour.obstacle.pos.x) - bot.pos.x;
            default: return double(detour.obstacle.pos.y) - bot.pos.y;
        }
    };
    auto const extent = [&](int angle) {
        return angle & 512 ? detour.obstacle.extentY : detour.obstacle.extentX;
    };
    if ((detour.obstacle.sprite >= 0 && range >= 1100.) || progress(detour.forward) >= extent(detour.forward)) return;
    desired = progress(detour.side) < extent(detour.side) ? detour.side : detour.forward;
    plan.speed = 48;
    plan.detour = detour;
}

// A concave walkway can be on both sides of the gap. Sector routing
// alone cannot find such a crossing, even when the goal is on the far arm.
Portal const* acrossGap(Snapshot const& world, BotState const& bot, vec3_t const& goal)
{
    constexpr int angleStep = 2048 / Directions;
    int const angle = direction(bot.pos, goal);
    auto const& probe = bot.probes[((angle + angleStep / 2) / angleStep) % Directions];
    if (probe.sector < 0 || !world.rooms[probe.sector].flatSlime) return nullptr;
    Portal const* best = nullptr;
    double bestCost = distance(bot.pos, goal);
    for (auto const& edge : world.rooms[bot.sector].portals)
    {
        if (edge.pool != probe.sector || edge.destination != bot.sector
            || distance(bot.pos, edge.pos) > 2 * ProbeDistance
            || avoiding(bot, edge.id) || avoiding(bot, edge.shore)) continue;
        double const cost = distance(edge.arrival, goal) + .25 * distance(bot.pos, edge.arrival);
        if (cost < bestCost)
        {
            bestCost = cost;
            best = &edge;
        }
    }
    return best;
}

bool usableDuctExit(Snapshot const& world, BotState const& bot, Portal const& exit)
{
    auto const& next = world.rooms[exit.destination];
    return exit.passage == Passage::Walk && !exit.narrow && !exit.moving && !exit.controlTag
        && !avoiding(bot, exit.id) && !next.damaging && !next.severeHazard && !next.crawlspace
        && exit.rise >= -(160 << 8) && exit.rise <= JumpRise && (!bot.shrunk || exit.rise <= 0)
        && (exit.blocker < 0 || (!bot.shrunk && clearingWeapon(world, bot) >= 0));
}

// Compare the actual ends of a duct. The shortest route into a large
// room can arrive a long way from the objective, or right in front of a foe.
DuctRoute chooseDuct(Snapshot const& world, BotState const& bot, std::vector<Route> const& paths,
                     int goalSector, vec3_t const& goal, Threat const* opponent, Threat const* pursuer)
{
    DuctRoute best, shelter;
    double bestCost = Unreachable;
    bool const patrol = goalSector < 0 && !pursuer;
    double const dangerRange = pursuer ? distance(bot.pos, pursuer->pos) : 0.;
    double const direct = goalSector >= 0 ? travel(paths, goalSector, goal) : Unreachable;
    for (int n : world.ducts)
    {
        auto const& path = paths[n];
        if (!path.first || path.activation || path.crossesSlime || path.ductEntry < 0 || path.ductEntry == bot.enteredFrom)
            continue;
        auto const& entry = paths[path.ductEntry];
        if (entry.cost > 6000.) continue;
        auto const& first = world.rooms[path.first->destination];
        if (!first.crawlspace && !first.platform && bot.duct.sector != n) continue;
        auto const& duct = world.rooms[n];
        bool const continuing = bot.duct.sector == n;
        bool const retreat = pursuer || (continuing && bot.duct.retreat);
        if (pursuer)
        {
            double const margin = std::min(2. * ProbeDistance, .2 * dangerRange);
            if (pursuer->sector == n || pursuer->sector == path.ductEntry
                || distance(entry.arrival, pursuer->pos) + margin < dangerRange) continue;
            // The first step may only lead onto a box. Check the grate at
            // the actual entrance before committing to a slow escape.
            auto const& openings = world.rooms[path.ductEntry].portals;
            if (dangerRange < 1600. && !(continuing && bot.duct.retreat) && std::any_of(openings.begin(), openings.end(),
                [&](Portal const& edge) { return edge.blocker >= 0 && distance(entry.arrival, edge.pos) < 2 * ProbeDistance; }))
                continue;
        }

        for (auto const& exit : duct.portals)
        {
            if (!usableDuctExit(world, bot, exit)) continue;
            double const length = distance(path.arrival, exit.pos);
            if (length < 2 * ProbeDistance) continue; // Same opening.
            double cost = path.cost + length + (exit.rise < -LongDrop ? 2200. : 0.);
            if (pursuer)
            {
                double const separation = distance(exit.pos, pursuer->pos);
                if (separation < dangerRange || exit.destination == pursuer->sector) continue;
                cost -= .5 * std::min(separation, double(TrappedDefensiveRange));
            }
            if (continuing && bot.duct.exit == exit.id && (!pursuer || bot.duct.retreat)) return bot.duct;
            if (patrol)
            {
                // Explore through-routes, including ones whose far end lies
                // beyond the normal patrol radius. Don't loop back to the start.
                if (exit.destination == bot.sector || exit.destination == bot.enteredFrom) continue;
            }
            else if (!pursuer)
            {
                double const remaining = distance(exit.pos, goal);
                cost += remaining;
                // A short detour to approach an enemy from the side or rear
                // can be worth more than a head-on rush down the main lane.
                auto const& beyond = world.rooms[exit.destination].portals;
                bool const flank = opponent && remaining < 4800. && combatWeapon(world, bot, remaining) >= 0
                    && std::abs(angleDifference(direction(goal, bot.pos), direction(goal, exit.pos))) >= 256
                    && cost < distance(bot.pos, goal) + 4200.
                    && (exit.destination == goalSector || std::any_of(beyond.begin(), beyond.end(), [&](Portal const& edge) {
                        return edge.destination == goalSector && usableDuctExit(world, bot, edge);
                    }));
                if (!flank && (exit.destination != goalSector || cost + ProbeDistance >= direct)) continue;
            }
            if (cost < bestCost)
            {
                bestCost = cost;
                best = { n, exit.id, world.tick + 3 * TickRate, retreat };
            }
        }
        // A deep, reversible recess can break sight even without a second exit.
        if (retreat && !duct.concave && duct.portals.size() == 1
            && usableDuctExit(world, bot, duct.portals.front()) && distance(duct.center, path.arrival) > 2 * ProbeDistance
            && (shelter.sector < 0 || path.cost < paths[shelter.sector].cost))
            shelter = continuing ? bot.duct : DuctRoute{ n, -1, world.tick + 3 * TickRate, true };
    }
    return best.sector >= 0 ? best : shelter;
}

Portal const* chooseDuctExit(Snapshot const& world, BotState const& bot, Portal const* onward,
                             vec3_t const& goal, Threat const* pursuer)
{
    auto const& room = world.rooms[bot.sector];
    if (onward && world.rooms[onward->destination].crawlspace && bot.duct.sector != bot.sector) return onward;

    Portal const* best = nullptr;
    double bestCost = Unreachable;
    for (auto const& exit : room.portals)
    {
        if (!usableDuctExit(world, bot, exit)) continue;
        if (exit.destination == bot.enteredFrom && exit.id != bot.duct.exit && room.portals.size() > 1) continue;
        double cost = distance(bot.pos, exit.pos);
        if (bot.duct.retreat && pursuer)
        {
            // An opponent may have moved to the planned exit during the crossing.
            if (exit.destination == pursuer->sector) cost += TrappedDefensiveRange;
            cost -= distance(pursuer->pos, exit.pos);
        }
        else
        {
            if (exit.id == bot.duct.exit || (bot.duct.exit < 0 && onward == &exit)) return &exit;
            if (onward) cost += distance(exit.pos, goal);
        }
        if (cost < bestCost)
        {
            bestCost = cost;
            best = &exit;
        }
    }
    return best;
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

    auto const& room = world.rooms[bot.sector];
    // Finish a committed crossing before reconsidering pickups or retreating
    // to the nearest bank (which is usually the one we just left).
    plan.useMedkit = bot.health < bot.maxHealth && bot.inventory[GET_FIRSTAID] > 0;
    if (bot.jumpTo >= 0)
    {
        // The player crosses the lower room in midair. Don't route back
        // to the takeoff platform while still clearing the ledge.
        plan.jumpTo = bot.jumpTo;
        plan.duct = bot.duct;
        plan.approach = bot.landing;
        plan.look = plan.move = direction(bot.pos, bot.landing);
        plan.speed = LedgeJumpSpeed;
        return plan;
    }
    plan.crouch = room.crawlspace;
    if (bot.shore >= 0)
    {
        for (auto const& exit : room.portals)
        {
            if (exit.id != bot.shore || avoiding(bot, exit.id) || !validShore(world, exit, bot.step)) continue;
            plan.pool = bot.sector;
            plan.portal = plan.shore = exit.id;
            // Slime damages grounded players. Hop during longer exposed
            // stretches, leaving room to land before a low doorway.
            plan.jump = !bot.jetpack && !bot.inventory[GET_BOOTS] && distance(bot.pos, exit.pos) > 4 * ProbeDistance;
            plan.look = plan.move = movement(world, bot, direction(bot.pos, exit.pos), true, plan.pool);
            return plan;
        }
    }
    bool const leavingDanger = room.severeHazard || (room.damaging && !bot.jetpack && bot.inventory[GET_BOOTS] == 0);
    bool const onEscapeRim = room.hazardRim
        && std::any_of(room.portals.begin(), room.portals.end(), [](Portal const& portal) { return portal.escapeOnly; })
        && std::none_of(room.portals.begin(), room.portals.end(), [&](Portal const& portal) {
            auto const& next = world.rooms[portal.destination];
            return !portal.escapeOnly && !portal.controlTag && !next.damaging && !next.severeHazard && portal.rise <= JumpRise;
        });
    bool const escaping = leavingDanger || onEscapeRim;
    auto const directPaths = routes(world, bot, escaping);
    // A remote switch is an escape option if the local room has no
    // ordinary safe exit. Use direct routes for normal movement and combat.
    std::vector<AvailableControl> controls;
    bool ordinaryExit = false;
    if (!world.controls.empty())
    {
        for (size_t i = 0; i < directPaths.size(); ++i)
        {
            auto const& next = world.rooms[i];
            if (directPaths[i].first && directPaths[i].cost < 12000. && !next.damaging && !next.severeHazard)
            {
                ordinaryExit = true;
                break;
            }
        }
    }
    for (auto const& control : world.controls)
    {
        if ((ordinaryExit && !control.unlocks) || (control.accessMask & ~bot.accessMask)) continue;
        double const cost = travel(directPaths, control.sector, control.pos);
        if (cost > (control.unlocks ? 24000. : 12000.)) continue;
        auto existing = std::find_if(controls.begin(), controls.end(), [&](AvailableControl const& entry) {
            return entry.control->tag == control.tag;
        });
        if (existing == controls.end()) controls.push_back({ &control, cost });
        else if (cost < existing->cost) *existing = { &control, cost };
    }
    auto alternativePaths = controls.empty() ? std::vector<Route>{} : routes(world, bot, escaping, controls);
    // Use a switch to reach otherwise inaccessible rooms. Avoid a detour to
    // a switch when an ordinary path already leads to the same destination.
    for (size_t i = 0; i < alternativePaths.size(); ++i)
        if (directPaths[i].cost != Unreachable) alternativePaths[i] = directPaths[i];
    auto const& paths = alternativePaths.empty() ? directPaths : alternativePaths;
    bool const hasGoodWeapon = combatWeapon(world, bot, 6000) >= 0;
    bool const canFight = hasGoodWeapon && !bot.shrunk && !bot.shielded;
    bool const ready = canFight && bot.health >= bot.maxHealth;
    plan.useSteroids = bot.shrunk && bot.inventory[GET_STEROIDS] == 400;
    bool const recoveryNearby = !ready && canFight && (plan.useMedkit
        || std::any_of(world.pickups.begin(), world.pickups.end(), [&](Pickup const& pickup) {
            return pickup.available && pickup.sprite != bot.avoidPickup
                && recoveryPickup(pickup)
                && travel(paths, pickup.sector, pickup.pos) <= 5400.;
        }));

    int const roam = normalizeAngle(int(world.tick / (2 * TickRate)) * 769 + slot * 783);
    int desired = roam;
    double best = 0.;
    int goalSector = bot.sector;
    vec3_t goal = room.center;
    bool hasGoal = false;
    Threat const* opponent = nullptr;
    Threat const* stompTarget = nullptr;
    Threat const* defenderTarget = nullptr;
    Threat const* pursuer = nullptr;
    double pursuerRange = Unreachable;
    double stompTrip = Unreachable;
    double defenderRange = bot.stuck > 8 || !recoveryNearby ? TrappedDefensiveRange : DefensiveRange;
    int weaponType = -1, defenderWeapon = -1;
    for (auto const& threat : bot.threats)
    {
        if (threat.protectedTarget) continue;
        double const range = distance(bot.pos, threat.pos);
        if (threat.visible && !threat.stompable && range < pursuerRange)
        {
            pursuer = &threat;
            pursuerRange = range;
        }
        if (threat.stompable && !escaping)
        {
            double const trip = travel(paths, threat.sector, threat.pos);
            if (trip < stompTrip)
            {
                stompTrip = trip;
                stompTarget = &threat;
            }
        }
        if (!canFight) continue;
        int const weapon = combatWeapon(world, bot, range);
        // At point-blank range backing away can pin two explosive-only
        // opponents in opposite corners. Seek a weapon or an exit instead.
        if (world.duke && weapon < 0 && threat.visible && range < 1080.) continue;
        if (!ready)
        {
            if (threat.visible && weapon >= 0 && range < defenderRange)
            {
                defenderRange = range;
                defenderTarget = &threat;
                defenderWeapon = weapon;
            }
            continue;
        }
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
        // Don't interrupt an escape or double back through a duct for ammo.
        // Items directly in the bot's path are still collected on the way.
        auto const* first = paths[pickup.sector].first;
        if (!recoveryPickup(pickup) && (bot.duct.retreat || (first && first->destination == bot.enteredFrom
            && world.rooms[first->destination].crawlspace && world.tick - bot.enteredAt < 2 * TickRate))) continue;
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

    bool approachAlly = false, helpAlly = false;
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
            approachAlly = true;
            helpAlly = range < 780;
        }
    }
    if (stompTarget)
    {
        goal = stompTarget->pos;
        goalSector = stompTarget->sector;
        opponent = stompTarget;
        plan.pickup = plan.pickupSprite = -1;
        helpAlly = false;
    }
    hasGoal = stompTarget || best > 0;
    Portal const* ductExit = nullptr;
    bool const useDucts = !world.ducts.empty() && !escaping && !stompTarget && !approachAlly;
    if (useDucts && plan.pickup >= 0 && goalSector == bot.duct.sector)
        plan.duct = bot.duct;
    if (useDucts && !room.crawlspace)
    {
        bool const vulnerable = pursuerRange < TrappedDefensiveRange && !bot.shielded
            && (!hasGoodWeapon || bot.health * 3 <= bot.maxHealth * 2);
        bool const nearbySupply = plan.pickup >= 0 && travel(paths, goalSector, goal) < 2000.
            && (recoveryPickup(world.pickups[plan.pickup]) || (!hasGoodWeapon && world.pickups[plan.pickup].kind == PickupKind::Weapon));
        // Rotate the preference on patrol so an empty vent can lead to
        // unexplored rooms without always taking priority over ordinary doors.
        bool const explore = bot.duct.sector >= 0 || (bot.patrol < 0 && (world.tick / (3 * TickRate) + slot) % 3 == 0);
        if (!nearbySupply && (vulnerable || (hasGoal ? !world.rooms[goalSector].crawlspace : explore)))
            plan.duct = chooseDuct(world, bot, paths, hasGoal ? goalSector : -1, goal, opponent, vulnerable ? pursuer : nullptr);
        if (plan.duct.sector >= 0)
        {
            goalSector = plan.duct.sector;
            goal = paths[goalSector].arrival;
            hasGoal = true;
            if (plan.duct.retreat) plan.pickup = plan.pickupSprite = -1;
        }
    }
    if (useDucts && room.crawlspace && bot.enteredFrom >= 0
        && (!hasGoal || goalSector != bot.sector))
    {
        plan.duct = bot.duct;
        // A winding duct may occupy several consecutive low sectors.
        if (plan.duct.sector >= 0 && plan.duct.sector != bot.sector && paths[plan.duct.sector].first
            && world.rooms[paths[plan.duct.sector].first->destination].crawlspace)
        {
            goalSector = plan.duct.sector;
            goal = paths[goalSector].arrival;
            hasGoal = true;
        }
        // Keep moving on escape routes so a pursuer cannot catch up.
        // In a blind recess, watch the entrance briefly once out of sight.
        bool const shelter = plan.duct.retreat && plan.duct.exit < 0;
        auto const elapsed = world.tick - bot.enteredAt;
        constexpr unsigned ClearEntranceTicks = 8;
        if (shelter && !pursuer && elapsed >= ClearEntranceTicks && elapsed < ClearEntranceTicks + TickRate)
        {
            for (auto const& entry : room.portals)
            {
                if (entry.destination != bot.enteredFrom || entry.passage != Passage::Walk) continue;
                plan.move = plan.look = direction(bot.pos, entry.pos);
                plan.precise = true;
                plan.approach = bot.pos;
                plan.pickup = plan.pickupSprite = -1;
                return plan;
            }
        }
        if (shelter && elapsed < ClearEntranceTicks)
        {
            goalSector = bot.sector;
            goal = room.center;
            plan.pickup = plan.pickupSprite = -1;
            hasGoal = true;
        }
        else ductExit = chooseDuctExit(world, bot, hasGoal ? paths[goalSector].first : nullptr, goal, pursuer);
        if (ductExit)
        {
            goalSector = ductExit->destination;
            goal = ductExit->pos;
            plan.pickup = plan.pickupSprite = -1;
            hasGoal = true;
        }
    }
    if (leavingDanger)
    {
        double nearestSafe = Unreachable;
        for (size_t i = 0; i < world.rooms.size(); ++i)
        {
            if (world.rooms[i].damaging || world.rooms[i].severeHazard || !paths[i].first || paths[i].activation
                || paths[i].cost >= nearestSafe)
                continue;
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
            if (pickup.kind != PickupKind::Armor || pickup.sector == bot.sector || world.rooms[pickup.sector].damaging
                || paths[pickup.sector].activation) continue;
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
        // Keep a patrol destination while approaching it. Reapplying the
        // minimum range every few ticks causes reversals in narrow doorways.
        if (!hasGoal && bot.patrol >= 0 && !paths[bot.patrol].activation && !paths[bot.patrol].crossesSlime
            && !world.rooms[bot.patrol].damaging && (paths[bot.patrol].first
                || (bot.patrol == bot.sector && !room.concave && distance(bot.pos, room.center) > 2 * ProbeDistance)))
        {
            goalSector = plan.patrol = bot.patrol;
            goal = world.rooms[goalSector].center;
            hasGoal = true;
        }
        if (!hasGoal)
        {
            for (size_t i = 0; i < world.rooms.size(); ++i)
            {
                size_t const index = (i + offset) % world.rooms.size();
                auto const& destination = world.rooms[index];
                if (!paths[index].first || paths[index].cost > 12000. || destination.damaging
                    || destination.platform || destination.crawlspace || paths[index].activation) continue;
                // Don't patrol a tiny alcove or wade through slime just to
                // visit the other bank. Look for a destination beyond it.
                auto const& first = *paths[index].first;
                if (world.duke && (int(index) == bot.enteredFrom || distance(bot.pos, destination.center) < 3 * ProbeDistance))
                    continue;
                if (first.destination == bot.enteredFrom && world.rooms[first.destination].crawlspace) continue;
                if (paths[index].crossesSlime && (hasGoal || (first.passage == Passage::CrossSlime
                    && first.destination == int(index) && first.rise >= -JumpRise))) continue;
                goalSector = plan.patrol = int(index);
                goal = world.rooms[index].center;
                hasGoal = true;
                if (!paths[index].crossesSlime) break;
            }
        }
    }

    if (hasGoal)
    {
        DoorControl const* const control = ductExit ? nullptr : paths[goalSector].activation;
        Portal const* edge = ductExit ? ductExit : control ? directPaths[control->sector].first : paths[goalSector].first;
        vec3_t waypoint = edge ? edge->pos : control ? control->pos : goal;
        if (room.concave && world.duke && (!edge || edge->passage == Passage::CrossSlime)
            && distance(bot.pos, waypoint) > 2 * ProbeDistance)
        {
            if (auto const* shortcut = acrossGap(world, bot, waypoint))
            {
                edge = shortcut;
                waypoint = edge->pos;
            }
        }
        bool const smallPool = edge && edge->passage == Passage::Walk && edge->narrow && (bot.surfaceWater || bot.underwater);
        if (smallPool
            && distance(waypoint, world.rooms[edge->destination].center) < 128.)
            waypoint = world.rooms[edge->destination].center;
        double const range = distance(bot.pos, waypoint);
        if (range > 96. || edge) desired = direction(bot.pos, waypoint);
        if (edge)
        {
            plan.portal = edge->id;
            if (edge->passage == Passage::LedgeJump)
            {
                plan.look = plan.move = direction(bot.pos, edge->arrival);
                plan.precise = true;
                plan.approach = edge->pos;
                plan.toggleJetpack = bot.jetpack;
                if (edge->blocker >= 0)
                {
                    plan.blocker = edge->blocker;
                    plan.weapon = clearingWeapon(world, bot);
                }
                else if (!bot.jetpack && bot.grounded && range < 48.)
                {
                    plan.jump = true;
                    plan.precise = false;
                    plan.jumpTo = edge->destination;
                    plan.approach = edge->arrival;
                    plan.speed = LedgeJumpSpeed;
                }
                return plan;
            }
            if (edge->passage == Passage::CrossSlime && range < 2 * ProbeDistance)
            {
                plan.pool = edge->pool;
                plan.shore = edge->shore;
                if (range < ProbeDistance || edge->destination == bot.sector) desired = direction(bot.pos, edge->arrival);
            }
            if (edge->passage == Passage::Walk && !leavingDanger)
            {
                plan.walkFrom = bot.sector;
                plan.walkTo = edge->destination;
                auto const& next = world.rooms[edge->destination];
                plan.retrySafeWalk = !escaping && !room.hazardRim && !room.damaging
                    && !next.hazardRim && !next.damaging && !next.severeHazard;
                plan.retryLongWalk = room.concave && range > 4000.;
                plan.alternateEntry = plan.retrySafeWalk && std::any_of(room.portals.begin(), room.portals.end(),
                    [&](Portal const& other) {
                        return other.id != edge->id && other.destination == edge->destination && other.passage == Passage::Walk
                            && other.rise <= bot.step && distance(edge->pos, other.pos) >= 768.
                            && !avoiding(bot, other.id);
                    });
            }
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
                plan.jump = edge->rise > bot.step && edge->blocker < 0;
                if (!plan.jump && world.rooms[edge->destination].crawlspace && edge->rise <= bot.step)
                    plan.crouch = true;
                plan.climb = (edge->rise > (28 << 8) || (bot.jetpack && leavingDanger))
                    && waypoint.z - bot.pos.z < -(5 << 8);
                if (plan.jump && world.rooms[edge->destination].platform)
                {
                    plan.precise = true;
                    plan.approach = world.rooms[edge->destination].center;
                }
                else if (smallPool && range < 450.)
                {
                    plan.precise = true;
                    plan.approach = waypoint;
                    // A tiny pad can sit inside the shoreline's collision padding.
                    // Hop the curb so the next plan can dive from inside the pad.
                    if (bot.surfaceWater)
                        plan.jump |= std::none_of(bot.probes.begin(), bot.probes.end(),
                            [edge](MovementProbe const& probe) { return probe.sector == edge->destination; });
                }
                else if (edge->narrow && range < 450.) plan.speed = 38;
                if (edge->blocker >= 0 && !plan.jump && !bot.shielded && !bot.shrunk
                    && (room.crawlspace || plan.duct.sector >= 0 || !opponent || !opponent->visible))
                {
                    plan.blocker = edge->blocker;
                    plan.weapon = clearingWeapon(world, bot);
                    plan.speed = 36;
                }
            }
            if (edge->passage == Passage::Walk && !plan.precise && !plan.jump && !leavingDanger && !plan.climb)
            {
                if (bot.cornerPortal == edge->id)
                {
                    plan.roundingCorner = true;
                    plan.precise = true;
                    plan.approach = bot.corner;
                    desired = direction(bot.pos, bot.corner);
                }
                else detourAroundObstacle(world, bot, *edge, range, desired, plan);
            }
            auto const& panel = bot.panel;
            if (panel.portal == edge->id && panel.effect >= 0 && !leavingDanger)
            {
                if (panel.moving || panel.closed)
                {
                    plan.panel = panel.effect;
                    if (distance(bot.pos, panel.pivot) < panel.radius)
                    {
                        desired = direction(panel.pivot, bot.pos);
                        plan.speed = 48;
                    }
                    else
                    {
                        plan.precise = true;
                        plan.approach = bot.pos;
                        plan.open = panel.closed;
                        plan.look = direction(bot.pos, panel.aim);
                        plan.panelWall = panel.wall;
                    }
                }
                else if (panel.hasBypass)
                {
                    plan.precise = true;
                    plan.approach = panel.waypoint;
                    desired = direction(bot.pos, panel.waypoint);
                }
            }
            if (edge->passage == Passage::Dive) plan.crouch = true;
            if (edge->passage == Passage::Surface) plan.jump = true;
            if ((edge->passage == Passage::Dive || edge->passage == Passage::Surface || edge->passage == Passage::Fall)
                && range < 450.)
            {
                // Remain in the source sector while the transport check runs.
                plan.precise = true;
                plan.approach = waypoint;
            }
            if (edge->passage == Passage::Transport && range < 200.) plan.speed = 1;
        }
        else if (control && range < 1100.)
        {
            plan.controlSprite = control->sprite;
            plan.controlTag = control->tag;
            plan.open = true;
            plan.look = direction(bot.pos, control->pos);
            plan.speed = range < 450. ? 15 : 48;
            if (bot.surfaceWater && control->pos.z < bot.pos.z - (8 << 8)) plan.jump = true;
        }
        else if (!control && stompTarget) plan.stompTarget = stompTarget->id;
        else if (!control && !opponent && range < 1400. && waypoint.z < bot.pos.z - (20 << 8)) plan.climb = 1;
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

    // When leaving an attacker for a healing pickup, use a ready hitscan
    // weapon before the attacker gets close enough for ordinary defense.
    int const recoveryWeapon = bot.weapon == world.weaponIds[SHOTGUN_WEAPON__STATIC] ? SHOTGUN_WEAPON__STATIC
        : bot.weapon == world.weaponIds[CHAINGUN_WEAPON__STATIC] ? CHAINGUN_WEAPON__STATIC : -1;
    if (!ready && canFight && !defenderTarget && recoveryWeapon >= 0 && armed(bot, bot.weapon)
        && plan.pickup >= 0 && recoveryPickup(world.pickups[plan.pickup]))
    {
        double nearestAttacker = recoveryWeapon == SHOTGUN_WEAPON__STATIC ? 6200. : RecoveryDefensiveRange;
        for (auto const& threat : bot.threats)
        {
            if (!threat.visible || threat.protectedTarget || int32_t(threat.attackUntil - world.tick) <= 0) continue;
            double const range = distance(bot.pos, threat.pos);
            if (range >= nearestAttacker || std::abs(angleDifference(desired, direction(bot.pos, threat.pos))) < 512) continue;
            nearestAttacker = range;
            defenderTarget = &threat;
            defenderWeapon = recoveryWeapon;
        }
    }
    Threat const* const combatTarget = defenderTarget ? defenderTarget : opponent;
    if (!stompTarget && combatTarget && combatTarget->visible && !plan.open && plan.doorSector < 0 && plan.panel < 0
        && plan.blocker < 0
        && !plan.precise && !leavingDanger)
    {
        int const chosenWeapon = defenderTarget ? defenderWeapon : weaponType;
        auto const range = distance(bot.pos, combatTarget->pos);
        int const aim = direction(bot.pos, combatTarget->pos);
        int const strafe = ((world.tick / 20 + slot) & 1) ? 1 : -1;
        if (chosenWeapon >= 0)
        {
            plan.weapon = world.weaponIds[chosenWeapon];
            plan.targetId = combatTarget->id;
            plan.weaponKind = chosenWeapon;
            plan.defensiveFire = defenderTarget != nullptr;
            if (defenderTarget && plan.pickup >= 0 && recoveryPickup(world.pickups[plan.pickup]))
                plan.recoveryFireUntil = defenderTarget->attackUntil;
            int speed = explosiveSpeed(chosenWeapon);
            if (speed && bot.underwater) speed /= 2;
            if (chosenWeapon == FREEZE_WEAPON__STATIC) speed = RocketSpeed;
            if (chosenWeapon == SHRINKER_WEAPON__STATIC) speed = ShrinkerSpeed;
            plan.leadOffset = leadOffset(bot.pos, combatTarget->pos, combatTarget->velocity, speed);
        }
        // Back away when the only loaded combat weapons need more splash clearance.
        if (!defenderTarget && plan.pool < 0 && plan.duct.sector < 0 && !ductExit)
            desired = normalizeAngle(aim + strafe * (chosenWeapon < 0 || range < 1080. ? 768 : range > 5000. ? 200 : 550));
        else if (!approachAlly && plan.pickup < 0 && plan.portal < 0)
            desired = normalizeAngle(aim + strafe * 768);
    }
    else if (!opponent && world.duke && !bot.shrunk && !plan.useMedkit && !plan.open && plan.panel < 0 && !plan.climb
             && plan.duct.sector < 0
             && !plan.crouch && !plan.jump && !plan.precise && !leavingDanger && plan.pool < 0)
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
    plan.move = movement(world, bot, desired, leavingDanger, plan.pool);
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

bool visibleForStomp(vec3_t const& source, int sourceSector, vec3_t target, int targetSector)
{
    // The shrunken player sprite can extend below the floor.
    target.z = std::min(target.z, getflorzofslope(targetSector, target.x, target.y) - ZOFFSET6);
    return visible(source, sourceSector, target, targetSector);
}

int accessMaskForPalette(int pal)
{
    if (pal == 0) return 1;
    if (pal == 21) return 2;
    if (pal == 23) return 4;
    return -1;
}

void addPickups(Snapshot& world)
{
    struct PickupTile { int tile; PickupKind kind; int index; float value; bool dukeOnly = false; };
    static constexpr PickupTile tiles[] = {
        { SHOTGUNSPRITE__STATIC, PickupKind::Weapon, SHOTGUN_WEAPON__STATIC, 156.f },
        { RPGSPRITE__STATIC, PickupKind::Weapon, RPG_WEAPON__STATIC, 145.f },
        { CHAINGUNSPRITE__STATIC, PickupKind::Weapon, CHAINGUN_WEAPON__STATIC, 127.f },
        { DEVISTATORSPRITE__STATIC, PickupKind::Weapon, DEVISTATOR_WEAPON__STATIC, 113.f },
        { SHRINKERSPRITE__STATIC, PickupKind::Weapon, SHRINKER_WEAPON__STATIC, 89.f },
        { FREEZESPRITE__STATIC, PickupKind::Weapon, FREEZE_WEAPON__STATIC, 88.f },
        { TRIPBOMBSPRITE__STATIC, PickupKind::Weapon, TRIPBOMB_WEAPON__STATIC, 42.f },
        { HBOMBAMMO__STATIC, PickupKind::Weapon, HANDBOMB_WEAPON__STATIC, 72.f, true },
        { HEAVYHBOMB__STATIC, PickupKind::Weapon, HANDBOMB_WEAPON__STATIC, 36.f, true },
        { FIRSTGUNSPRITE__STATIC, PickupKind::Weapon, PISTOL_WEAPON__STATIC, 33.f },
        { AMMO__STATIC, PickupKind::Ammo, PISTOL_WEAPON__STATIC, 20.f, true },
        { AMMOLOTS__STATIC, PickupKind::Ammo, PISTOL_WEAPON__STATIC, 35.f, true },
        { SHOTGUNAMMO__STATIC, PickupKind::Ammo, SHOTGUN_WEAPON__STATIC, 65.f },
        { RPGAMMO__STATIC, PickupKind::Ammo, RPG_WEAPON__STATIC, 60.f },
        { BATTERYAMMO__STATIC, PickupKind::Ammo, CHAINGUN_WEAPON__STATIC, 57.f },
        { DEVISTATORAMMO__STATIC, PickupKind::Ammo, DEVISTATOR_WEAPON__STATIC, 55.f },
        { CRYSTALAMMO__STATIC, PickupKind::Ammo, SHRINKER_WEAPON__STATIC, 36.f },
        { GROWAMMO__STATIC, PickupKind::Ammo, GROW_WEAPON__STATIC, 36.f, true },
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
        { ACCESSCARD__STATIC, PickupKind::AccessCard, 0, 100.f, true },
    };
    for (int status : { STAT_DEFAULT, STAT_ACTOR, STAT_ZOMBIEACTOR, STAT_STANDABLE })
    {
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            if (!validSector(s.sectnum)) continue;
            int tile = std::abs(DYNAMICTILEMAP(s.picnum));
            // Ignore live or thrown pipebombs. Only map pickups own themselves.
            if (tile == HEAVYHBOMB__STATIC && (s.owner != i || s.xvel || actor[i].t_data[3])) continue;
            if (s.picnum == ATOMICHEALTH) tile = ATOMICHEALTH__STATIC;
            for (auto const& item : tiles)
            {
                if (item.tile != tile || (item.dukeOnly && !world.duke)) continue;
                int const index = item.kind == PickupKind::AccessCard ? accessMaskForPalette(s.pal) : item.index;
                if (index < 0) break;
                bool const available = s.xrepeat > 0 && !(s.cstat & 32768);
                if (available || item.kind == PickupKind::Armor)
                    world.pickups.push_back({ { s.x, s.y, s.z - world.height }, s.sectnum, index, s.picnum, i,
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

bool probeNarrowPortal(int from, int wallNum, int width, int height, vec3_t& waypoint)
{
    auto const& a = wall[wallNum];
    auto const& b = wall[a.point2];
    int const dx = int((int64_t(b.y) - a.y) * 384 / width);
    int const dy = int((int64_t(a.x) - b.x) * 384 / width);
    int const step = sector[from].lotag == ST_1_ABOVE_WATER ? (4 << 8) : (20 << 8);
    // Clip the whole player across the opening. Edges split between adjacent
    // sectors can have usable clearance away from the segment's midpoint.
    for (int fraction : { 5, 2, 8, 4, 6 })
    {
        int const x = a.x + int((int64_t(b.x) - a.x) * fraction / 10) - dx / 2;
        int const y = a.y + int((int64_t(b.y) - a.y) * fraction / 10) - dy / 2;
        if (!inside_p(x, y, from)) continue;
        vec3_t pos{ x, y, getflorzofslope(from, x, y) - height };
        int16_t sect = from;
        if (pushmove(&pos, &sect, 164, 4 << 8, step, CLIPMASK0 & 0xffff) < 0 || sect != from) continue;
        clipmove(&pos, &sect, dx * 16384, dy * 16384, 164, 4 << 8, step, CLIPMASK0 & 0xffff);
        if (sect != a.nextsector) continue;
        if (pushmove(&pos, &sect, 164, 4 << 8, step, CLIPMASK0 & 0xffff) < 0 || sect != a.nextsector) continue;
        waypoint = { pos.x, pos.y, getflorzofslope(sect, pos.x, pos.y) - height };
        return true;
    }
    return false;
}

int switchAccessMask(spritetype const& s)
{
    if (s.picnum == ACCESSSWITCH || s.picnum == ACCESSSWITCH2)
        return accessMaskForPalette(s.pal);
    for (int const pic : { DIPSWITCH2, DIPSWITCH3, SLOTDOOR, SPACEDOORSWITCH,
                           HANDSWITCH, PULLSWITCH, LIGHTSWITCH, LIGHTSWITCH2 })
        if (s.picnum == pic || s.picnum == pic + 1) return 0;
    return -1;
}

int horizontalDoorAtPortal(int from, int wallNum, int width, vec3_t& seam, bool sliding)
{
    auto const& a = wall[wallNum];
    auto const& b = wall[a.point2];
    int64_t const tx = int64_t(b.x) - a.x, ty = int64_t(b.y) - a.y;
    int const dx = int(ty * 768 / width), dy = -int(tx * 768 / width);
    for (int const lateral : { 0, -96, 96 })
    {
        int const x = seam.x + int(tx * lateral / width), y = seam.y + int(ty * lateral / width);
        vec3_t approach{};
        int inset = 0;
        for (int const distance : { 384, 160, 80, 40, 16 })
        {
            approach = { x - dx * distance / 768, y - dy * distance / 768, seam.z };
            if (inside_p(approach.x, approach.y, from))
            {
                inset = distance;
                break;
            }
        }
        if (!inset) continue;

        int16_t nearSector = -1, nearWall = -1, nearSprite = -1;
        int32_t nearDistance = 0;
        neartag(approach.x, approach.y, approach.z, from, getangle(dx, dy),
                &nearSector, &nearWall, &nearSprite, &nearDistance, inset + 192, 1, nullptr);
        if (!validSector(nearSector)) continue;
        int const tag = sector[nearSector].lotag;
        if (sliding ? nearSector != a.nextsector || (tag & 0x40ff) != ST_9_SLIDING_ST_DOOR
                    : (tag & 0x80ff) != ST_23_SWINGING_DOOR) continue;

        int16_t end = from;
        int const collision = clipmove(&approach, &end, dx * 16384, dy * 16384, 164, 4 << 8, 20 << 8, CLIPMASK0 & 0xffff);
        if (!collision) continue;
        seam.x = x;
        seam.y = y;
        return nearSector;
    }
    return -1;
}

bool canFallThroughTransport(Snapshot const& world, spritetype const& src, spritetype const& dst)
{
    auto const& source = sector[src.sectnum];
    auto const& destination = world.rooms[dst.sectnum];
    if (source.lotag != 0 || destination.severeHazard || destination.damaging) return false;

    int32_t sourceCeiling, sourceFloor, destCeiling, destFloor;
    getzsofslope(src.sectnum, src.x, src.y, &sourceCeiling, &sourceFloor);
    getzsofslope(dst.sectnum, dst.x, dst.y, &destCeiling, &destFloor);
    int64_t const sourceStand = int64_t(sourceFloor) - world.height;
    int64_t const destStand = int64_t(destFloor) - world.height;
    int64_t const landing = int64_t(dst.z) + 6144;
    if (src.z < int64_t(sourceCeiling) + (6 << 8) || sourceStand < int64_t(src.z) + 3072
        || landing < int64_t(destCeiling) + (6 << 8) || landing > destStand || !inside_p(dst.x, dst.y, dst.sectnum))
        return false;

    // Gravity must take the player's eye through the marker after entering
    // from a neighboring ledge. Reverse links high above a floor require flight.
    for (int w = source.wallptr, end = w + source.wallnum; w < end; ++w)
    {
        auto const& a = wall[w];
        if (!validSector(a.nextsector)) continue;
        auto const& room = world.rooms[a.nextsector];
        if (room.damaging || room.severeHazard) continue;
        auto const& b = wall[a.point2];
        int const x = int((int64_t(a.x) + b.x) / 2), y = int((int64_t(a.y) + b.y) / 2);
        int64_t const entry = int64_t(getflorzofslope(a.nextsector, x, y)) - world.height;
        int64_t const fallDistance = int64_t(src.z) - entry;
        if (fallDistance < 0 || fallDistance + destStand - landing > (320 << 10)) continue;
        if (std::any_of(room.portals.begin(), room.portals.end(), [&](Portal const& portal) {
                return portal.destination == src.sectnum && portal.passage == Passage::Walk;
            })) return true;
    }
    return false;
}

bool breakableBlocker(int index)
{
    return E_SpriteIsValid(index) && (sprite[index].picnum == FANSPRITE || sprite[index].picnum == GRATE1)
        && (sprite[index].cstat & 257) == 257;
}

int portalBlocker(int from, int wallNum, int height)
{
    if (wallNum < 0 || wallNum >= numwalls) return -1;
    auto const& a = wall[wallNum];
    auto const& b = wall[a.point2];
    double const width = distance({ a.x, a.y, 0 }, { b.x, b.y, 0 });
    if (width < NarrowPortalWidth) return -1;
    int const dx = int((double(b.y) - a.y) * 768. / width), dy = int((double(a.x) - b.x) * 768. / width);
    int const x = int((int64_t(a.x) + b.x - dx) / 2), y = int((int64_t(a.y) + b.y - dy) / 2);
    if (!inside_p(x, y, from)) return -1;
    vec3_t pos{ x, y, getflorzofslope(from, x, y) - height };
    vec3_t const start = pos;
    int16_t end = from;
    int const collision = clipmove(&pos, &end, dx * 16384, dy * 16384, 164, 4 << 8, 20 << 8, CLIPMASK0);
    if ((collision & 0xc000) != 0xc000) return -1;
    int const blocker = collision & 0x3fff;
    // A player pressed against the grate can overlap the movement probe.
    // Check the actual line through the opening before giving up on the shot.
    if (sprite[blocker].picnum == APLAYER)
    {
        hitdata_t hit{};
        hitscan(&start, from, dx, dy, 0, &hit, CLIPMASK1);
        if (breakableBlocker(hit.sprite) && distance(start, { hit.x, hit.y, hit.z }) <= 768.) return hit.sprite;
    }
    return breakableBlocker(blocker) ? blocker : -1;
}

bool forcefieldBlocksApproach(int from, int wallNum, int width, int height, vec3_t const& point)
{
    auto const& a = wall[wallNum];
    auto const& b = wall[a.point2];
    int const dx = int((int64_t(b.y) - a.y) * 288 / width);
    int const dy = int((int64_t(a.x) - b.x) * 288 / width);
    int const x = point.x - dx, y = point.y - dy;
    if (!inside_p(x, y, from)) return false;
    vec3_t pos{ x, y, getflorzofslope(from, x, y) - height };
    int16_t sec = from;
    int const step = sector[from].lotag == ST_1_ABOVE_WATER ? (4 << 8) : (20 << 8);
    int const collision = clipmove(&pos, &sec, dx * 16384, dy * 16384, 164, 4 << 8, step, CLIPMASK0 & 0xffff);
    return touchesForcefield(collision);
}

void addRooms(Snapshot& world)
{
    world.rooms.resize(numsectors);
    hazardRegions.assign(numsectors, HazardRegion::Clear);
    std::vector<int> controlTags, unlockTags;
    std::vector<bool> besideSwingDoor(numsectors);
    for (int n = 0; n < numsectors; ++n)
    {
        auto const& sec = sector[n];
        auto& room = world.rooms[n];
        room.mirror = sec.ceilingpicnum == MIRROR || sec.floorpicnum == MIRROR;
        room.damaging = sec.floorpicnum == FLOORSLIME || sec.floorpicnum == HURTRAIL
            || sec.floorpicnum == FLOORPLASMA || sec.floorpicnum == PURPLELAVA || sec.ceilingpicnum == PURPLELAVA;
        room.flatSlime = world.duke && sec.floorpicnum == FLOORSLIME && sec.ceilingpicnum != PURPLELAVA
            && !(sec.floorstat & 2) && sec.lotag == 0;
        room.externalOperator = (sec.lotag & 16384) != 0;
        if (world.duke)
            for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
                if (activeForcefield(w))
                {
                    room.activeForcefield = true;
                    break;
                }
        if (!room.damaging || sec.wallnum <= 0) continue;

        // A sloped pit can meet the surrounding floor at one end. Inspect
        // the whole perimeter instead of trusting a single portal midpoint.
        int32_t deepestFloor = sec.floorz, highestNeighbor = sec.floorz, lowestNeighbor = INT32_MIN;
        bool hasExit = false;
        for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
        {
            auto const& a = wall[w];
            deepestFloor = std::max(deepestFloor, getflorzofslope(n, a.x, a.y));
            if (!validSector(a.nextsector) || (a.cstat & 1)) continue;
            hasExit = true;
            int32_t const neighbor = getflorzofslope(a.nextsector, a.x, a.y);
            highestNeighbor = std::min(highestNeighbor, neighbor);
            lowestNeighbor = std::max(lowestNeighbor, neighbor);
        }
        // Even a modest drop is a trap if every bank is above jump height.
        room.severeHazard = hasExit && (int64_t(deepestFloor) - highestNeighbor > DangerousDrop
            || (room.flatSlime && int64_t(deepestFloor) - lowestNeighbor > JumpRise));
        if (room.severeHazard) hazardRegions[n] = HazardRegion::Inside;
    }
    for (int i = headspritestat[STAT_EFFECTOR]; i >= 0; i = nextspritestat[i])
    {
        auto const& effect = sprite[i];
        if (!validSector(effect.sectnum)) continue;
        if (effect.lotag == SE_25_PISTON && actor[i].t_data[4])
        {
            world.rooms[effect.sectnum].flatSlime = false;
            world.rooms[effect.sectnum].severeHazard = true;
            hazardRegions[effect.sectnum] = HazardRegion::Inside;
        }
        auto& effectRoom = world.rooms[effect.sectnum];
        auto const& effectSector = sector[effect.sectnum];
        if (world.duke && effect.lotag == SE_0_ROTATING_SECTOR && effectSector.lotag == ST_30_ROTATE_RISE_BRIDGE
            && int64_t(effectSector.floorz) - effectSector.ceilingz < (18 << 8))
        {
            // A solid rotating panel is controlled by player use but is
            // never a room that a player can safely stand inside.
            effectRoom.rotatingPanel = i;
            effectRoom.severeHazard = true;
            hazardRegions[effect.sectnum] = HazardRegion::Inside;
        }
        if (world.duke && effect.lotag == SE_11_SWINGING_DOOR)
        {
            auto const& sec = sector[effect.sectnum];
            world.rooms[effect.sectnum].moving = actor[i].t_data[4] != 0;
            if ((sec.lotag & 0x80ff) == ST_23_SWINGING_DOOR)
                for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
                    if (validSector(wall[w].nextsector)) besideSwingDoor[wall[w].nextsector] = true;
        }
        if (world.duke && (effect.lotag == SE_32_CEILING_RISE_FALL || effect.lotag == SE_31_FLOOR_RISE_FALL))
        {
            // These devices toggle between the map plane and the marker Z.
            auto& room = world.rooms[effect.sectnum];
            auto const& sec = sector[effect.sectnum];
            auto const& data = actor[i].t_data;
            int const target = ((effect.ang == 1536) != (data[2] != 0)) ? effect.z : data[1];
            if (effect.lotag == SE_32_CEILING_RISE_FALL) room.ceilingTravel = int64_t(target) - sec.ceilingz;
            else room.floorTravel = int64_t(target) - sec.floorz;
        }
    }
    // A rotating leaf can sit behind a short ordinary doorway sector.
    auto swingDoorNeighborhood = besideSwingDoor;
    for (int n = 0; n < numsectors; ++n)
    {
        if (!besideSwingDoor[n]) continue;
        auto const& sec = sector[n];
        for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
            if (validSector(wall[w].nextsector)) swingDoorNeighborhood[wall[w].nextsector] = true;
    }
    for (int i = 0; i < g_animateCnt; ++i)
        if (validSector(g_animateSect[i])) world.rooms[g_animateSect[i]].moving = true;
    for (int status : { STAT_ACTIVATOR, STAT_STANDABLE })
    {
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            if (!validSector(s.sectnum)) continue;
            auto& room = world.rooms[s.sectnum];
            int const tag = sector[s.sectnum].lotag;
            if (s.picnum == ACTIVATOR || s.picnum == MASTERSWITCH)
            {
                room.externalOperator = true;
                room.triggerOnly = true;
            }
            if (s.picnum == ACTIVATOR && s.lotag > 0 && !(tag & 16384)) room.activatorTag = s.lotag;
            if (s.picnum == ACTIVATORLOCKED)
            {
                if (world.duke && ((tag & 0xff) == ST_20_CEILING_DOOR || (tag & 0xff) == ST_23_SWINGING_DOOR)
                    && s.lotag > 0)
                    room.lockTag = s.lotag;
                else
                    room.externalOperator = true;
            }
        }
    }
    // Project the open ceiling for ordinary doors as well as locks. Bots
    // need to see the far side before committing to a trip to the door.
    for (int n = 0; n < numsectors; ++n)
    {
        auto& room = world.rooms[n];
        auto const& sec = sector[n];
        if (!room.lockTag && (!world.duke || room.externalOperator)) continue;
        if (room.triggerOnly)
        {
            room.lockTag = 0;
            continue;
        }
        if ((sec.lotag & 0xff) != ST_20_CEILING_DOOR) continue;
        // The open bit flips at activation, before the doorway has clearance.
        int const animation = GetAnimationGoal(&sector[n].ceilingz);
        if (animation >= 0 && g_animateGoal[animation] < sec.ceilingz)
        {
            room.ceilingTravel = int64_t(g_animateGoal[animation]) - sec.ceilingz;
            continue;
        }
        int const neighbor = nextsectorneighborz(n, sec.ceilingz, -1, -1);
        if (!validSector(neighbor) || (sec.lotag & 0x8000))
        {
            room.lockTag = 0;
            continue;
        }
        room.ceilingTravel = int64_t(sector[neighbor].ceilingz) - sec.ceilingz;
    }
    for (int n = 0; n < numsectors; ++n)
    {
        auto const& sec = sector[n];
        Room& room = world.rooms[n];
        for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
        {
            auto const& seam = wall[w];
            if (!validSector(seam.nextsector) || (seam.cstat & 1)) continue;
            auto const& neighbor = world.rooms[seam.nextsector];
            if (neighbor.damaging && !neighbor.severeHazard)
            {
                room.hazardRim = true;
                break;
            }
        }
        if (room.mirror) continue;
        int64_t x = 0, y = 0;
        bool clockwise = false, counterclockwise = false;
        for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
        {
            auto const& a = wall[w];
            x += a.x;
            y += a.y;
            if (!(clockwise && counterclockwise))
            {
                auto const& b = wall[a.point2];
                auto const& c = wall[b.point2];
                double const turn = (double(b.x) - a.x) * (double(c.y) - b.y)
                    - (double(b.y) - a.y) * (double(c.x) - b.x);
                clockwise |= turn > 0.;
                counterclockwise |= turn < 0.;
            }
            if (!validSector(a.nextsector) || world.rooms[a.nextsector].mirror || a.overpicnum == MIRROR) continue;
            auto const& next = world.rooms[a.nextsector];
            if (next.severeHazard && !room.severeHazard) hazardRegions[n] = HazardRegion::Adjacent;
            bool const useWall = a.lotag > 0 && CheckDoorTile(a.picnum) != 0;
            if ((a.cstat & 1) && !useWall) continue;
            auto const& b = wall[a.point2];
            int const mx = int((int64_t(a.x) + b.x) / 2), my = int((int64_t(a.y) + b.y) / 2);
            int32_t fromCz, fromFz, toCz, toFz;
            getzsofslope(n, mx, my, &fromCz, &fromFz);
            getzsofslope(a.nextsector, mx, my, &toCz, &toFz);
            int const opening = std::min(fromFz, toFz) - std::max(fromCz, toCz);
            int const tag = sector[a.nextsector].lotag;
            int oper = !next.externalOperator && isanearoperator(tag) ? a.nextsector
                : !room.externalOperator && isanunderoperator(sec.lotag) ? n : -1;
            bool const obstructed = (a.cstat & 1) != 0 || opening < (38 << 8);
            int const width = std::max(1, int(distance({ a.x, a.y, 0 }, { b.x, b.y, 0 })));
            vec3_t seam{ mx, my, fromFz - world.height };
            // A sliding door can keep full vertical clearance even when its
            // wall leaves close the route. Trust the same collision probe.
            bool const sliding = world.duke && (tag & 0x40ff) == ST_9_SLIDING_ST_DOOR && !next.externalOperator;
            bool const nearSwing = oper < 0 && width <= 1536 && swingDoorNeighborhood[a.nextsector];
            bool const horizontalBlocked = !obstructed && width >= NarrowPortalWidth && (sliding || nearSwing)
                && (oper = horizontalDoorAtPortal(n, w, width, seam, sliding)) >= 0;
            int const horizontalLock = horizontalBlocked && (sector[oper].lotag & 16384) ? world.rooms[oper].lockTag : 0;
            bool const horizontalDoor = horizontalBlocked && (!world.rooms[oper].externalOperator || horizontalLock);
            int controlTag = horizontalLock;
            int const fromLock = (sec.lotag & 16384) ? room.lockTag : 0;
            int const toLock = (tag & 16384) ? next.lockTag : 0;
            if (obstructed && !useWall && oper < 0 && !(a.cstat & 1) && !room.externalOperator
                && (room.lockTag || (world.duke && (sec.lotag & 0xff) == ST_20_CEILING_DOOR && room.ceilingTravel < 0)))
            {
                int64_t const raisedCeiling = fromCz + room.ceilingTravel;
                if (std::min(fromFz, toFz) - std::max(raisedCeiling, int64_t(toCz)) >= world.height)
                    oper = n;
            }
            if (obstructed && !useWall && oper < 0 && !(a.cstat & 1))
            {
                // A closed sector covers both its entrances and its exits.
                // Keep a switch path only if that switch opens a full seam.
                for (int const candidate : { room.activatorTag, next.activatorTag, fromLock, toLock })
                {
                    if (!candidate) continue;
                    bool const fromMoves = candidate == room.activatorTag || candidate == fromLock;
                    bool const toMoves = candidate == next.activatorTag || candidate == toLock;
                    int64_t const fromCeil = fromCz + (fromMoves ? room.ceilingTravel : 0);
                    int64_t const toCeil = toCz + (toMoves ? next.ceilingTravel : 0);
                    int64_t const fromFloor = fromFz + (fromMoves ? room.floorTravel : 0);
                    int64_t const toFloor = toFz + (toMoves ? next.floorTravel : 0);
                    if (std::min(fromFloor, toFloor) - std::max(fromCeil, toCeil) < world.height) continue;
                    if (fromFloor - toFloor > JumpRise || fromFloor - toFloor < INT32_MIN
                        || fromFloor < INT32_MIN || fromFloor > INT32_MAX
                        || toFloor < INT32_MIN + world.height || toFloor > INT32_MAX
                        || fromCeil < INT32_MIN || fromCeil > INT32_MAX || toCeil < INT32_MIN || toCeil > INT32_MAX)
                        continue;
                    controlTag = candidate;
                    fromFz = int32_t(fromFloor);
                    toFz = int32_t(toFloor);
                    fromCz = int32_t(fromCeil);
                    toCz = int32_t(toCeil);
                    break;
                }
            }
            bool const door = horizontalDoor || (obstructed && (useWall || oper >= 0 || controlTag > 0));
            if (opening < (30 << 8) && !door) continue;
            bool const narrow = width < NarrowPortalWidth;
            // Normal directed to the neighbor. Move beyond the seam before choosing a new goal.
            vec3_t point{ seam.x, seam.y, toFz - world.height };
            bool const escapeOnly = narrow && (fromFz != toFz || fromCz != toCz);
            if (escapeOnly)
            {
                if (door || (!room.damaging && !room.hazardRim) || next.damaging || next.severeHazard || width < 256
                    || !probeNarrowPortal(n, w, width, world.height, point)) continue;
            }
            else
            {
                for (int inset : { 96, 48, 16, 4 })
                {
                    int const px = seam.x + int((int64_t(b.y) - a.y) * inset / width);
                    int const py = seam.y + int((int64_t(a.x) - b.x) * inset / width);
                    if (!inside_p(px, py, a.nextsector)) continue;
                    point.x = px;
                    point.y = py;
                    break;
                }
            }
            // A nearby field can block a shallow vestibule even when its
            // incoming seam has ample width and height in the map.
            if (!door && (room.activeForcefield || next.activeForcefield)
                && forcefieldBlocksApproach(n, w, width, world.height, point)) continue;
            // A thin ledge against a solid wall may have a wide seam but
            // no room for the player's center to actually cross it.
            if (world.duke && !sec.lotag && !tag && !door && !escapeOnly && (narrow || fromFz - toFz < -JumpRise))
            {
                vec3_t landing{ point.x, point.y, seam.z };
                int16_t endSector = a.nextsector;
                if (pushmove(&landing, &endSector, 164, 4 << 8, 20 << 8, CLIPMASK0 & 0xffff) < 0
                    || endSector != a.nextsector) continue;
            }
            bool const moving = (oper >= 0 && world.rooms[oper].moving) || (useWall && G_CheckActivatorMotion(a.lotag));
            int const id = narrow && !door && !escapeOnly ? MAXWALLS + MAXSPRITES + a.nextsector : w;
            room.portals.push_back({ point, point, a.nextsector, fromFz - toFz, id, oper,
                                    door ? Passage::Door : Passage::Walk, moving, narrow, escapeOnly, controlTag });
            if (controlTag && std::find(controlTags.begin(), controlTags.end(), controlTag) == controlTags.end())
                controlTags.push_back(controlTag);
            if (controlTag && (controlTag == fromLock || controlTag == toLock || controlTag == horizontalLock)
                && std::find(unlockTags.begin(), unlockTags.end(), controlTag) == unlockTags.end())
                unlockTags.push_back(controlTag);
        }
        room.concave = clockwise && counterclockwise;
        int const count = std::max(1, int(sec.wallnum));
        room.center = { int(x / count), int(y / count), sec.floorz - world.height };
        if (world.duke && !sec.lotag && !room.moving && !room.damaging && !room.severeHazard)
        {
            int const height = sec.floorz - sec.ceilingz;
            room.crawlspace = height >= (30 << 8) && height < world.height;
            // An isolated raised island is a useful foothold, but an empty
            // one makes a poor patrol goal when leaving the surrounding room.
            room.platform = !room.concave && !room.portals.empty() && int(room.portals.size()) == sec.wallnum
                && std::all_of(room.portals.begin(), room.portals.end(), [&](Portal const& edge) {
                    return edge.passage == Passage::Walk && edge.rise < 0 && distance(room.center, edge.pos) < 768.
                        && edge.destination == room.portals.front().destination;
                });
        }
    }

    for (int i = headspritestat[STAT_DEFAULT]; i >= 0; i = nextspritestat[i])
    {
        auto const& s = sprite[i];
        if (s.lotag <= 0 || !validSector(s.sectnum) || (s.cstat & 32768) || !s.xrepeat
            || std::find(controlTags.begin(), controlTags.end(), s.lotag) == controlTags.end()) continue;
        int const access = switchAccessMask(s);
        if (access < 0 || G_CheckActivatorMotion(s.lotag)) continue;
        bool const unlocks = std::find(unlockTags.begin(), unlockTags.end(), s.lotag) != unlockTags.end();
        world.controls.push_back({ s.xyz, i, s.sectnum, s.lotag, access, unlocks });
    }

    for (int i = headspritestat[STAT_TRANSPORT]; i >= 0; i = nextspritestat[i])
    {
        auto const& src = sprite[i];
        if (src.owner == i || !E_SpriteIsValid(src.owner) || !validSector(src.sectnum)) continue;
        auto const& dst = sprite[src.owner];
        if (!validSector(dst.sectnum) || dst.sectnum == src.sectnum || world.rooms[dst.sectnum].mirror) continue;
        auto const lotag = sector[src.sectnum].lotag;
        Passage passage;
        if (!actor[i].t_data[4])
        {
            if (!world.duke || !canFallThroughTransport(world, src, dst)) continue;
            passage = Passage::Fall;
        }
        else if (lotag == 0) passage = Passage::Transport;
        else if (lotag == ST_1_ABOVE_WATER) passage = Passage::Dive;
        else if (lotag == ST_2_UNDERWATER) passage = Passage::Surface;
        else continue;
        vec3_t const entry{ src.x, src.y, src.z - world.height };
        vec3_t const exit{ dst.x, dst.y, passage == Passage::Fall ? dst.z + 6144 : dst.z - world.height };
        world.rooms[src.sectnum].portals.push_back({ entry, exit, dst.sectnum, 0, MAXWALLS + i, -1, passage, false, false });
        if (passage != Passage::Fall) continue;
        auto const& shaft = sector[src.sectnum];
        for (int w = shaft.wallptr, end = w + shaft.wallnum; w < end; ++w)
        {
            int const from = wall[w].nextsector;
            if (!validSector(from)) continue;
            for (auto& portal : world.rooms[from].portals)
                if (portal.destination == src.sectnum && portal.passage == Passage::Walk)
                    portal.blocker = portalBlocker(from, portal.id, world.height);
        }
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

vec3_t velocity(spritetype const& s)
{
    return { mulscale14(s.xvel, sintable[(s.ang + 512) & 2047]), mulscale14(s.xvel, sintable[s.ang & 2047]), s.zvel / 2 };
}

MovementObstacle blockingProp(int id)
{
    constexpr int SpriteCollision = 0xc000;
    if ((id & SpriteCollision) != SpriteCollision) return {};
    int const index = id & 0x3fff;
    if (!E_SpriteIsValid(index)) return {};
    auto const& s = sprite[index];
    if ((s.cstat & 49) != 1 || s.picnum == APLAYER || s.picnum == TRIPBOMB || A_CheckEnemySprite(&s)) return {};
    int const extent = 4 * s.clipdist + 164 + 96;
    return { s.xyz, index, -1, extent, extent };
}

MovementObstacle raisedObstacle(Snapshot const& world, BotState const& bot, int obstacleSector)
{
    if (!validSector(obstacleSector) || obstacleSector == bot.sector) return {};
    auto const& room = world.rooms[obstacleSector];
    auto const& from = world.rooms[bot.sector];
    if (room.moving || room.rotatingPanel >= 0 || room.severeHazard || from.damaging || from.severeHazard) return {};
    auto const& sec = sector[obstacleSector];
    int32_t minX = INT32_MAX, minY = INT32_MAX, maxX = INT32_MIN, maxY = INT32_MIN;
    for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
    {
        auto const& seam = wall[w];
        if (seam.nextsector != bot.sector) return {};
        if (int64_t(getflorzofslope(bot.sector, seam.x, seam.y)) - getflorzofslope(obstacleSector, seam.x, seam.y) <= bot.step)
            return {};
        minX = std::min(minX, int32_t(seam.x));
        minY = std::min(minY, int32_t(seam.y));
        maxX = std::max(maxX, int32_t(seam.x));
        maxY = std::max(maxY, int32_t(seam.y));
    }
    int64_t const width = int64_t(maxX) - minX, depth = int64_t(maxY) - minY;
    if (width <= 0 || depth <= 0 || width > 4096 || depth > 4096) return {};
    vec3_t const center{ int((int64_t(minX) + maxX) / 2), int((int64_t(minY) + maxY) / 2), bot.pos.z };
    return { center, -1, obstacleSector, int(width / 2) + 260, int(depth / 2) + 260 };
}

MovementObstacle blockingObstacle(Snapshot const& world, BotState const& bot, int collision)
{
    if ((collision & 0xc000) != 0x8000) return blockingProp(collision);
    int const w = collision & 0x3fff;
    if (w >= numwalls) return {};
    auto const& sec = sector[bot.sector];
    int const seam = w >= sec.wallptr && w < sec.wallptr + sec.wallnum ? w : wall[w].nextwall;
    if (seam < sec.wallptr || seam >= sec.wallptr + sec.wallnum) return {};
    return raisedObstacle(world, bot, wall[seam].nextsector);
}

bool clipToPoint(vec3_t from, int16_t fromSector, vec3_t const& to, int toSector, int step)
{
    clipmove(&from, &fromSector, (to.x - from.x) * 16384, (to.y - from.y) * 16384,
             164, 4 << 8, step, CLIPMASK0);
    return fromSector == toSector && distance(from, to) < 48.;
}

// A high opening may be reachable from a nearby platform across a strip
// of lower floor. Keep the normal walk limit for the room underneath it.
void addCrawlspaceRoutes(Snapshot& world)
{
    for (int n = 0; n < numsectors; ++n)
    {
        auto& duct = world.rooms[n];
        if (!duct.crawlspace) continue;
        world.ducts.push_back(n);
        for (auto& exit : duct.portals)
        {
            if (exit.passage != Passage::Walk || exit.narrow || exit.moving || exit.rise > 0) continue;
            exit.blocker = portalBlocker(n, exit.id, 24 << 8);
            auto& below = world.rooms[exit.destination];
            if (below.damaging || below.severeHazard || below.moving) continue;
            auto const& a = wall[exit.id];
            auto const entry = std::find_if(below.portals.begin(), below.portals.end(), [&](Portal const& edge) {
                return edge.id == a.nextwall && edge.passage == Passage::Walk;
            });
            if (entry == below.portals.end()) continue;
            entry->blocker = exit.blocker;
            if (exit.rise >= -JumpRise) continue;

            auto const& b = wall[a.point2];
            double const width = distance({ a.x, a.y, 0 }, { b.x, b.y, 0 });
            double const dx = (double(b.y) - a.y) / width, dy = (double(a.x) - b.x) / width;
            int const x = int((int64_t(a.x) + b.x) / 2), y = int((int64_t(a.y) + b.y) / 2);
            // Stand back far enough to aim up at the grate, and run straight
            // into the opening as the jump reaches its apex.
            vec3_t launch{ x + int(dx * LedgeRunUp), y + int(dy * LedgeRunUp), 0 };
            int16_t source = exit.destination;
            updatesector(launch.x, launch.y, &source);
            if (!validSector(source) || source == n || source == exit.destination) continue;
            auto& platform = world.rooms[source];
            if (platform.damaging || platform.severeHazard || platform.moving || platform.mirror
                || platform.crawlspace || sector[source].lotag) continue;
            int const floor = getflorzofslope(source, launch.x, launch.y);
            int const rise = floor - getflorzofslope(n, x, y);
            // The eye rises about 104 units. Allow a 20-unit step and some
            // margin for the short window in which the player clears the lip.
            if (rise <= 0 || rise > (80 << 8) || rise >= -exit.rise
                || floor - getceilzofslope(source, launch.x, launch.y) < rise + (28 << 8))
                continue;
            launch.z = floor - world.height;
            vec3_t const face{ x + int(dx * 16), y + int(dy * 16), floor - rise - (16 << 8) };
            if (!inside_p(face.x, face.y, exit.destination) || !visible(launch, source, face, exit.destination)) continue;
            vec3_t const landing{ x - int(dx * 256), y - int(dy * 256), face.z };
            if (!inside_p(landing.x, landing.y, n)) continue;
            platform.portals.push_back({ launch, landing, n, rise, a.nextwall, -1, Passage::LedgeJump,
                                         false, false, false, 0, exit.blocker });
        }
    }
}

// Price the entrance and exit as one edge. A pool can border the same
// walkway many times, so its closest entrance may be far from the exit.
// Keep the ordinary pit classification for all unplanned movement.
void addSlimeCrossings(Snapshot& world)
{
    constexpr int step = 20 << 8;
    // Bound game-thread work even on maps with highly subdivided shorelines.
    unsigned pairs = 0, probes = 0;
    for (int n = 0; n < numsectors; ++n)
    {
        auto& room = world.rooms[n];
        if (room.damaging || room.severeHazard || room.moving) continue;
        size_t const count = room.portals.size();
        for (size_t i = 0; i < count; ++i)
        {
            auto const entry = room.portals[i];
            auto const& pool = world.rooms[entry.destination];
            if (!pool.flatSlime || pool.moving || entry.passage != Passage::Walk || entry.narrow || entry.moving
                || entry.rise < -LongDrop || entry.rise > step) continue;
            bool local = false;
            // Same-sector crossings are only useful to nearby bots, never
            // to the sector search. Avoid probing them elsewhere on the map.
            if (room.concave)
            {
                for (int p = 0; p < MAXPLAYERS; ++p)
                    if ((world.mask & BIT(p)) && g_player[p].ps && g_player[p].ps->cursectnum == n
                        && distance(g_player[p].ps->pos, entry.pos) <= 2 * ProbeDistance)
                    {
                        local = true;
                        break;
                    }
            }
            for (auto const& exit : pool.portals)
            {
                if (++pairs > 8192) return;
                if ((exit.destination == n && !local) || !validShore(world, exit, step)
                    || wall[entry.id].nextwall == exit.id || distance(entry.pos, exit.pos) > MaxSlimeCrossing) continue;
                if (++probes > 128) return;
                if (!inside_p(int((int64_t(entry.pos.x) + exit.pos.x) / 2),
                              int((int64_t(entry.pos.y) + exit.pos.y) / 2), entry.destination)
                    || !clipToPoint(entry.pos, entry.destination, exit.pos, exit.destination, step)) continue;
                Portal crossing = entry;
                crossing.passage = Passage::CrossSlime;
                crossing.pool = entry.destination;
                crossing.shore = exit.id;
                crossing.destination = exit.destination;
                crossing.arrival = exit.pos;
                room.portals.push_back(crossing);
            }
        }
    }
}

// Try either side of an obstructed opening, then a short lateral step
// to line up before passing a sprite or an open swinging panel.
bool portalBypass(BotState const& bot, Portal const& edge, vec3_t& waypoint)
{
    auto const& start = wall[edge.id];
    auto const& end = wall[start.point2];
    double const width = distance({ start.x, start.y, 0 }, { end.x, end.y, 0 });
    if (width < 2 * 164.) return false;
    double const tx = (double(end.x) - start.x) / width, ty = (double(end.y) - start.y) / width;
    for (int const side : { -1, 1 })
    {
        double const inset = std::min(width / 3., 384.) * side;
        vec3_t const exit{ edge.pos.x + int(tx * inset), edge.pos.y + int(ty * inset), bot.pos.z };
        if (clipToPoint(bot.pos, bot.sector, exit, edge.destination, bot.step))
        {
            waypoint = exit;
            return true;
        }
        vec3_t const detour{ bot.pos.x + int(tx * inset), bot.pos.y + int(ty * inset), bot.pos.z };
        if (clipToPoint(bot.pos, bot.sector, detour, bot.sector, bot.step)
            && clipToPoint(detour, bot.sector, exit, edge.destination, bot.step))
        {
            waypoint = detour;
            return true;
        }
    }
    return false;
}

// The path to a portal can clip an inside corner or the end of a wall
// alongside the player. Check both legs of a sidestep at full body radius.
void observeCorner(BotState& bot, Portal const& edge, Plan const& previous)
{
    // Keep moving sideways until the shoulder clears the end of the wall.
    // A diagonal probe can slide past the corner before the player can turn.
    if (previous.roundingCorner && distance(bot.pos, previous.approach) > 64.
        && clipToPoint(bot.pos, bot.sector, previous.approach, bot.sector, bot.step))
    {
        bot.cornerPortal = edge.id;
        bot.corner = previous.approach;
        return;
    }
    vec3_t pos = bot.pos;
    int16_t end = bot.sector;
    int const hit = clipmove(&pos, &end, (edge.pos.x - pos.x) * 16384, (edge.pos.y - pos.y) * 16384,
                             164, 4 << 8, bot.step, CLIPMASK0);
    if (blockingProp(hit).sprite >= 0 && portalBypass(bot, edge, bot.corner))
    {
        bot.cornerPortal = edge.id;
        return;
    }
    if ((hit & 0xc000) != 0x8000 || end == edge.destination) return;
    auto const& a = wall[hit & 0x3fff];
    if (a.nextsector >= 0) return;
    auto const& b = wall[a.point2];
    double dx = double(b.x) - a.x, dy = double(b.y) - a.y;
    double const length = std::hypot(dx, dy);
    if (length < 1.) return;
    // When already parallel to the wall, step away from it instead.
    double const along = dx * (double(edge.pos.x) - bot.pos.x) + dy * (double(edge.pos.y) - bot.pos.y);
    if (std::abs(along) > .7 * length * distance(bot.pos, edge.pos))
    {
        std::swap(dx, dy);
        dx = -dx;
    }
    for (int step : { 1, -1, 2, -2, 3, -3, 4, -4 })
    {
        double const offset = step * ProbeDistance / length;
        vec3_t const corner{ bot.pos.x + int(dx * offset), bot.pos.y + int(dy * offset), bot.pos.z };
        if (!inside_p(corner.x, corner.y, bot.sector)
            || !clipToPoint(bot.pos, bot.sector, corner, bot.sector, bot.step)
            || !clipToPoint(corner, bot.sector, edge.pos, edge.destination, bot.step)) continue;
        bot.cornerPortal = edge.id;
        bot.corner = corner;
        return;
    }
}

void observeApproach(Snapshot const& world, BotState& bot, Plan const& previous)
{
    if (previous.walkFrom != bot.sector || previous.portal < 0 || previous.portal >= numwalls) return;
    auto const& room = world.rooms[bot.sector];
    auto const edge = std::find_if(room.portals.begin(), room.portals.end(), [&](Portal const& portal) {
        return portal.id == previous.portal && portal.passage == Passage::Walk;
    });
    if (edge == room.portals.end()) return;
    double const range = distance(bot.pos, edge->pos);
    if ((room.concave || bot.shrunk || bot.stuck >= 6 || previous.roundingCorner)
        && !room.damaging && !room.hazardRim && !room.activeForcefield && edge->rise <= bot.step
        && range < 8 * ProbeDistance && edge->blocker < 0)
        observeCorner(bot, *edge, previous);
    if (range >= 1600.) return;

    int16_t nearSector = -1, nearWall = -1, nearSprite = -1;
    int32_t nearDistance = 0;
    neartag(bot.pos.x, bot.pos.y, bot.pos.z, bot.sector,
            getangle(edge->pos.x - bot.pos.x, edge->pos.y - bot.pos.y),
            &nearSector, &nearWall, &nearSprite, &nearDistance, 1280, 1, nullptr);
    if (nearWall < 0 || !validSector(wall[nearWall].nextsector) || !CheckDoorTile(wall[nearWall].picnum)
        || wall[nearWall].lotag <= 0) return;
    int const panelSector = wall[nearWall].nextsector;
    int const effect = world.rooms[panelSector].rotatingPanel;
    if (effect < 0 || !E_SpriteIsValid(sprite[effect].owner)) return;

    auto& panel = bot.panel;
    panel.portal = edge->id;
    panel.effect = effect;
    panel.wall = nearWall;
    auto const& a = wall[nearWall];
    auto const& b = wall[a.point2];
    panel.aim = { int((int64_t(a.x) + b.x) / 2), int((int64_t(a.y) + b.y) / 2), bot.pos.z };
    panel.pivot = sprite[sprite[effect].owner].xyz;
    auto const& sec = sector[panelSector];
    int const phase = actor[effect].tempang;
    bool const opening = sprite[effect].extra == 1;
    bool const closing = sprite[effect].extra == 3;
    panel.moving = (opening && (phase < 256 || sec.floorz != sprite[effect].z))
        || (closing && (phase > 0 || sec.floorz != actor[effect].t_data[3]));
    panel.closed = !opening && !panel.moving && phase == 0;
    for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
        panel.radius = std::max(panel.radius, distance(panel.pivot, { wall[w].x, wall[w].y, bot.pos.z }));
    panel.radius += 192.;
    if (panel.closed || panel.moving) return;

    panel.hasBypass = portalBypass(bot, *edge, panel.waypoint);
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
    bot.accessMask = p.got_access;
    // The pickup scripts check width, while movement and firing check height.
    bot.shrunk = world.duke ? (sprite[p.i].xrepeat < 32 || sprite[p.i].yrepeat < 32) : sprite[p.i].xrepeat < 8;
    bot.jetpack = p.jetpack_on != 0;
    bot.underwater = sector[bot.sector].lotag == ST_2_UNDERWATER;
    bot.surfaceWater = sector[bot.sector].lotag == ST_1_ABOVE_WATER;
    // Player movement lowers the view after clipmove. Probe at the
    // collision height so a shrunken bot can see low blocking sprites.
    if (world.duke && sprite[p.i].yrepeat < 32 && !bot.jetpack && !bot.underwater && !bot.surfaceWater)
        bot.pos.z -= ZOFFSET5;
    bot.step = bot.surfaceWater || p.spritebridge ? p.autostep_sbw : p.autostep;
    bot.shielded = rules::spawnProtected(slot);
    auto const& state = slotStates[slot];
    bot.enteredFrom = state.enteredFrom;
    bot.enteredAt = state.enteredAt;
    auto const& duct = state.plan.duct;
    if (validSector(duct.sector) && world.rooms[duct.sector].crawlspace && state.enteredFrom != duct.sector
        && world.tick - state.plan.tick <= PlanLifetime && (world.rooms[bot.sector].crawlspace || int32_t(duct.until - world.tick) > 0))
        bot.duct = duct;
    if (world.duke && validSector(state.plan.patrol) && state.plan.tick / (3 * TickRate) == world.tick / (3 * TickRate))
        bot.patrol = state.plan.patrol;
    bot.grounded = p.on_ground && !p.jumping_counter && !p.jumping_toggle;
    if (state.plan.jumpTo >= 0 && state.plan.jumpTo != bot.sector && !p.on_ground
        && world.tick - state.plan.tick <= PlanLifetime)
    {
        bot.jumpTo = state.plan.jumpTo;
        bot.landing = state.plan.approach;
    }
    if (state.plan.pool == bot.sector && world.rooms[bot.sector].flatSlime && !world.rooms[bot.sector].moving
        && world.tick - state.enteredAt < 2 * TickRate && world.tick - state.plan.tick <= PlanLifetime)
        bot.shore = state.plan.shore;
    if (world.duke) observeApproach(world, bot, state.plan);
    if (world.duke && (state.plan.detour.obstacle.sprite >= 0 || state.plan.detour.obstacle.sector >= 0))
    {
        bot.detour = state.plan.detour;
        auto const& obstacle = state.plan.detour.obstacle;
        bot.detour.obstacle = obstacle.sprite >= 0 ? blockingProp(0xc000 | obstacle.sprite)
                                                  : raisedObstacle(world, bot, obstacle.sector);
    }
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
        probe.pos = bot.pos;
        int const collision = clipmove(&probe.pos, &probe.sector, sintable[(angle + 512) & 2047] * ProbeDistance,
                                       sintable[angle] * ProbeDistance, 164, 4 << 8, bot.step, CLIPMASK0);
        if (world.duke && collision > 0)
        {
            probe.obstacle = blockingObstacle(world, bot, collision);
            probe.touchesForcefield = touchesForcefield(collision);
        }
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

    int const pendingAttacker = actor[p.i].extra > 0 ? actor[p.i].owner : -1;
    auto const attackUntil = [&](int id, bool firingAtBot) -> uint32_t {
        if (bot.health >= bot.maxHealth) return 0;
        if (id == pendingAttacker || firingAtBot) return world.tick + TickRate / 2;
        if (state.plan.targetId == id) return state.plan.recoveryFireUntil;
        return 0;
    };
    bool const canStomp = DUKE && sprite[p.i].yrepeat > StompRepeatThreshold && !bot.shielded;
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
        bool const seen = visible(bot.pos, bot.sector, aim, other.cursectnum);
        bool const stompable = canStomp && sprite[other.i].yrepeat < StompRepeatThreshold
            && (seen || visibleForStomp(bot.pos, bot.sector, aim, other.cursectnum));
        bool const firingAtBot = other.kickback_pic && std::abs(angleDifference(fix16_to_int(other.q16ang),
            getangle(bot.pos.x - other.pos.x, bot.pos.y - other.pos.y))) <= 128;
        bot.threats.push_back({ aim, velocity(other), other.i, other.cursectnum, sprite[other.i].extra,
                                seen, rules::spawnProtected(enemy), attackUntil(other.i, firingAtBot), stompable });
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
                bool const seen = visible(bot.pos, bot.sector, aim, s.sectnum);
                bot.threats.push_back({ aim, velocity(s), i, s.sectnum, s.extra, seen, false, attackUntil(i, false) });
            }
        }
    }
}

bool reachableDoor(DukePlayer_t const& p, int wallNum, int doorSector, int controlSprite, int controlTag)
{
    // Another player may have started opening the door since we planned.
    // A second use would immediately reverse its travel.
    if (DUKE && validSector(doorSector) && (sector[doorSector].lotag & 0xff) == ST_20_CEILING_DOOR)
    {
        if (GetAnimationGoal(&sector[doorSector].ceilingz) >= 0) return false;
        for (auto const& other : slotStates)
            if (other.usedDoorAt == currentTick && other.plan.doorSector == doorSector) return false;
    }
    if (controlSprite >= 0)
    {
        if (!E_SpriteIsValid(controlSprite) || p.access_incs) return false;
        auto const& control = sprite[controlSprite];
        int const access = switchAccessMask(control);
        if (control.lotag != controlTag || access < 0 || (access & ~p.got_access) || G_CheckActivatorMotion(controlTag)) return false;
    }
    else if (wallNum < 0 || wallNum >= numwalls) return false;
    int const angle = normalizeAngle(fix16_to_int(p.q16ang));
    for (int height : { 0, ZOFFSET3, ZOFFSET2 })
    {
        int16_t hitSector = -1, hitWall = -1, hitSprite = -1;
        int32_t nearDistance = 0;
        neartag(p.pos.x, p.pos.y, p.pos.z + height, p.cursectnum, angle,
                &hitSector, &hitWall, &hitSprite, &nearDistance, 1280, 1, nullptr);
        if (hitSprite >= 0) return hitSprite == controlSprite;
        if (hitWall >= 0 || hitSector >= 0)
            return controlSprite < 0 && ((hitWall == wallNum && wall[wallNum].lotag > 0 && CheckDoorTile(wall[wallNum].picnum))
                || (doorSector >= 0 && hitSector == doorSector));
    }
    return controlSprite < 0 && p.cursectnum == doorSector && isanunderoperator(sector[doorSector].lotag);
}

// Projectiles use a different vertical scale from hitscan attacks in A_Shoot.
int aimHorizon(DukePlayer_t const& player, vec3_t const& aim, int weapon)
{
    double const horizontalRange = std::max(1., distance(player.pos, aim));
    double scale = 8.;
    int muzzleHeight = 2 << 8;
    if (explosiveSpeed(weapon))
    {
        scale = 2. * RocketSpeed / 81.;
        muzzleHeight = 3 << 8;
    }
    else if (weapon == FREEZE_WEAPON__STATIC || weapon == SHRINKER_WEAPON__STATIC)
    {
        scale = weapon == FREEZE_WEAPON__STATIC ? 2. * RocketSpeed / 81. : 2. * ShrinkerSpeed / 98.;
        muzzleHeight = 6 << 8;
    }
    double const dz = double(player.pos.z) + player.pyoff + muzzleHeight - aim.z;
    return int(clamp(dz * scale / horizontalRange + 100., double(HORIZ_MIN), double(HORIZ_MAX)));
}

bool rocketClearance(DukePlayer_t const& player, vec3_t const& aim, int look, int radius)
{
    if (!radius) return true;
    double const range = distance(player.pos, aim);
    double const safeRange = radius + 850.;
    if (range <= safeRange) return false;

    vec3_t muzzle = player.pos;
    muzzle.x += sintable[(look + 348 + 512) & 2047] / 448;
    muzzle.y += sintable[(look + 348) & 2047] / 448;
    muzzle.z += player.pyoff + (3 << 8);
    hitdata_t hit{};
    hitscan(&muzzle, player.cursectnum, sintable[(look + 512) & 2047], sintable[look],
            int32_t((double(aim.z) - muzzle.z) * 16384. / range), &hit, CLIPMASK1);
    return hit.sect < 0 || distance(player.pos, { hit.x, hit.y, hit.z }) > safeRange;
}

vec3_t rocketMuzzle(DukePlayer_t const& player, int look, int weapon)
{
    vec3_t muzzle = player.pos;
    muzzle.x += sintable[(look + 348 + 512) & 2047] / 448;
    muzzle.y += sintable[(look + 348) & 2047] / 448;
    muzzle.z += player.pyoff + (3 << 8);
    if (weapon == DEVISTATOR_WEAPON__STATIC)
    {
        // The Devastator toggles its barrel at the start of each burst.
        bool const alternate = player.kickback_pic ? player.hbomb_hold_delay : !player.hbomb_hold_delay;
        int const sideX = sintable[look], sideY = sintable[(look + 1536) & 2047];
        muzzle.x += alternate ? -sideX / 644 : sideX >> 8;
        muzzle.y += alternate ? -sideY / 644 : sideY >> 8;
    }
    return muzzle;
}

bool rocketFloorAim(DukePlayer_t const& player, vec3_t const& projectedTarget, int16_t targetSector,
                    int weapon, int targetSprite, int& look, int& horizon)
{
    int const radius = projectileSplashRadius(weapon, g_rpgRadius);
    double const safeRange = radius + 850.;
    if (radius <= 0 || distance(player.pos, projectedTarget) <= safeRange) return false;

    int16_t floorSector = targetSector;
    updatesectorz(projectedTarget.x, projectedTarget.y, projectedTarget.z, &floorSector);
    if (!validSector(floorSector) || (sector[floorSector].floorstat & 1) || sector[floorSector].lotag == ST_1_ABOVE_WATER
        || (sector[floorSector].lotag == ST_2_UNDERWATER) != (sector[player.cursectnum].lotag == ST_2_UNDERWATER))
        return false;

    vec3_t floor = projectedTarget;
    floor.z = getflorzofslope(floorSector, floor.x, floor.y);
    int floorLook = getangle(floor.x - player.pos.x, floor.y - player.pos.y);
    auto muzzle = rocketMuzzle(player, floorLook, weapon);
    floorLook = getangle(floor.x - muzzle.x, floor.y - muzzle.y);
    muzzle = rocketMuzzle(player, floorLook, weapon);

    // Match A_Shoot's integer pitch and the velocity ratio used by A_MoveSprite.
    // Both velocity components are halved underwater, leaving the ray's slope unchanged.
    constexpr int PitchVelocity = 81;
    constexpr int NominalRocketSpeed = 2 * RocketSpeed;
    double const pitch = 100. - (double(floor.z) - muzzle.z) * NominalRocketSpeed
        / (PitchVelocity * std::max(1., distance(muzzle, floor)));
    if (pitch < HORIZ_MIN || pitch > HORIZ_MAX) return false;
    int const floorHorizon = int(std::lround(pitch));
    int const zVelocity = (100 - floorHorizon) * PitchVelocity;

    // Trace the nominal Devastator shot. A_Shoot still applies its native spread.
    hitdata_t hit{};
    hitscan(&muzzle, player.cursectnum, sintable[(floorLook + 512) & 2047], sintable[floorLook],
            zVelocity * 16384 / NominalRocketSpeed, &hit, CLIPMASK1);
    if (hit.sect != floorSector || hit.wall >= 0 || (hit.sprite >= 0 && hit.sprite != targetSprite)
        || distance(player.pos, hit.xyz) <= safeRange)
        return false;
    if (hit.sprite < 0)
    {
        // A rising slope can meet an upward shot. Identify the plane at the hit.
        int32_t ceilingZ, floorZ;
        getzsofslope(floorSector, hit.x, hit.y, &ceilingZ, &floorZ);
        auto const floorError = std::abs(int64_t(hit.z) - floorZ);
        if (floorError > ZOFFSET6 || floorError >= std::abs(int64_t(hit.z) - ceilingZ)) return false;
    }

    // Measure the blast against the target position used by A_RadiusDamage.
    auto const& enemy = sprite[targetSprite];
    int const damageZ = projectedTarget.z + (enemy.z - spriteCenter(targetSprite).z)
        - (enemy.picnum == APLAYER ? PHEIGHT : 0);
    if (FindDistance3D(hit.x - projectedTarget.x, hit.y - projectedTarget.y, hit.z - damageZ) >= radius) return false;
    if (!visible({ hit.x, hit.y, hit.z - ZOFFSET4 }, hit.sect, projectedTarget, floorSector)) return false;
    look = floorLook;
    horizon = floorHorizon;
    return true;
}

int16_t preciseMovement(int32_t position, int32_t target, int32_t velocity)
{
    // Duke's world-space velocity has 14 fractional bits. Brake proportionally
    // to the remaining distance so the bot can settle on the destination.
    double const wantedSpeed = clamp((double(target) - position) / 3., -36., 36.);
    return int16_t(clamp(wantedSpeed * 92. - (velocity / 16384.) * 64., -1600., 1600.));
}

DukePlayer_t const* stompOpponent(int slot, int id)
{
    if (!E_SpriteIsValid(id) || sprite[id].picnum != APLAYER || sprite[id].extra <= 0
        || sprite[id].yrepeat >= StompRepeatThreshold) return nullptr;
    int const target = P_Get(id);
    if (target == slot || !playing(target) || !rules::damageAllowed(target, slot) || rules::coop()) return nullptr;
    auto const* opponent = g_player[target].ps;
    if (!opponent || opponent->i != id || (rules::teams() && opponent->team == g_player[slot].ps->team)) return nullptr;
    return opponent;
}

void brakeAtHazard(DukePlayer_t const& p, input_t& command, int pool)
{
    int const sect = p.cursectnum;
    if (static_cast<size_t>(sect) >= hazardRegions.size() || hazardRegions[sect] != HazardRegion::Adjacent) return;

    auto const forecast = [&p](int32_t velocity, int16_t movement) {
        constexpr int64_t LookAheadLimit = 768 << 14;
        int64_t const next = ((int64_t(velocity) + int64_t(movement) * (64 * TICSPERFRAME)) * p.runspeed) >> 16;
        return int32_t(clamp(next * 3, -LookAheadLimit, LookAheadLimit));
    };
    vec3_t pos = p.pos;
    int16_t end = p.cursectnum;
    int const step = sector[sect].lotag == ST_1_ABOVE_WATER || p.spritebridge ? p.autostep_sbw : p.autostep;
    clipmove(&pos, &end, forecast(p.vel.x, command.fvel), forecast(p.vel.y, command.svel), 164, 4 << 8, step, CLIPMASK0);
    if (static_cast<size_t>(end) >= hazardRegions.size() || hazardRegions[end] != HazardRegion::Inside) return;
    if (end == pool && int64_t(getflorzofslope(end, pos.x, pos.y)) - p.truefz <= LongDrop) return;

    command.fvel = clamp(-p.vel.x / (64 * TICSPERFRAME), -BotRunInput, BotRunInput);
    command.svel = clamp(-p.vel.y / (64 * TICSPERFRAME), -BotRunInput, BotRunInput);
}

void retryPortalLater(SlotState& state, int portal, uint32_t tick)
{
    auto oldest = std::min_element(state.failedPortals.begin(), state.failedPortals.end(),
        [](auto const& a, auto const& b) { return int32_t(a.second - b.second) < 0; });
    *oldest = { portal, tick + NavigationRetryDelay };
}

void trackPortalEntry(SlotState& state, int sectorNum, uint32_t tick)
{
    if (sectorNum == state.lastSector) return;

    auto const& plan = state.plan;
    bool const walking = tick - plan.tick <= PlanLifetime && plan.walkFrom == state.lastSector
        && plan.walkTo >= 0 && plan.pickupSprite >= 0 && plan.retrySafeWalk && !plan.placeMine;
    // In a concave room, aiming straight for an exit can send the bot back
    // through its entrance. Temporarily try another seam into that room.
    if (walking && plan.retryLongWalk && sectorNum == state.enteredFrom && plan.walkTo != sectorNum
        && state.enteredBy >= 0 && plan.pickupSprite == state.entryPickup
        && tick - state.enteredAt <= 2 * TickRate)
        retryPortalLater(state, state.enteredBy, tick);

    state.enteredAt = tick;
    state.enteredFrom = state.lastSector;
    state.enteredBy = walking && plan.alternateEntry && plan.walkTo == sectorNum ? plan.portal : -1;
    state.entryPickup = state.enteredBy >= 0 ? plan.pickupSprite : -1;
    state.lastSector = sectorNum;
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
            if (health > 0 && state.health > 0 && validSector(player.cursectnum))
                trackPortalEntry(state, player.cursectnum, tick);
            else
                state.lastSector = state.enteredFrom = state.enteredBy = state.entryPickup = -1;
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
                retryPortalLater(state, state.plan.portal, tick);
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
    for (int i = 0; i < MAX_WEAPONS; ++i) snapshot.weaponIds[i] = i;
    for (int i = 0; i < MAX_WEAPONS; ++i)
    {
        int const mapped = DynamicWeaponMap[i];
        if (static_cast<unsigned>(mapped) < MAX_WEAPONS) snapshot.weaponIds[mapped] = i;
    }
    addRooms(snapshot);
    if (snapshot.duke)
    {
        addCrawlspaceRoutes(snapshot);
        addSlimeCrossings(snapshot);
    }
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
    if (!p || !E_SpriteIsValid(p->i)) return command;
    bool const freshPlan = plan.token == state.token && currentTick - plan.tick <= PlanLifetime;
    if (sprite[p->i].extra <= 0 || rules::downed(slot) || rules::spectating(slot))
    {
        if (freshPlan && plan.respawn && !rules::spectating(slot) && (rules::downed(slot) || (currentTick & 1)))
            command.bits = BIT(SK_OPEN);
        return command;
    }
    if (!validSector(p->cursectnum)) return command;
    bool const canStomp = DUKE && sprite[p->i].yrepeat > StompRepeatThreshold && !rules::spawnProtected(slot);
    if (canStomp && p->knee_incs)
    {
        // The engine stops horizontal movement during the kick. Crouching
        // lowers the bot toward the victim for the distance check at impact.
        auto const* opponent = stompOpponent(slot, p->actorsqu);
        if (opponent && opponent->pos.z > p->pos.z)
        {
            command.bits = BIT(SK_CROUCH) | BIT(SK_AIMMODE);
            command.extbits = 1;
            return command;
        }
    }
    if (!freshPlan || plan.move < 0) return command;

    auto const* stomp = canStomp ? stompOpponent(slot, plan.stompTarget) : nullptr;
    bool const closeStomp = stomp && !plan.jump && stomp->cursectnum == p->cursectnum
        && distance(p->pos, stomp->pos) < StompApproachRange
        && visibleForStomp(p->pos, p->cursectnum, spriteCenter(stomp->i), stomp->cursectnum);
    bool const crouchForStomp = closeStomp && stomp->pos.z > p->pos.z
        && distance(p->pos, stomp->pos) < StompCrouchRange;

    int look = plan.look;
    int horizon = 100;
    int const health = sprite[p->i].extra;
    bool canAttack = E_SpriteIsValid(plan.targetId) && sprite[plan.targetId].extra > 0
        && (health >= p->max_player_health || plan.defensiveFire)
        && sprite[p->i].xrepeat >= (RR ? 8 : 32) && !rules::spawnProtected(slot);
    if (canAttack && sprite[plan.targetId].picnum == APLAYER)
    {
        int const target = P_Get(plan.targetId);
        canAttack = playing(target) && rules::damageAllowed(target, slot) && !rules::coop()
            && (!rules::teams() || g_player[target].ps->team != p->team);
    }
    bool const clearBlocker = plan.targetId < 0 && !plan.placeMine && !rules::spawnProtected(slot)
        && sprite[p->i].xrepeat >= 32 && plan.weapon >= 0 && p->ammo_amount[plan.weapon] > 0
        && breakableBlocker(plan.blocker);
    vec3_t target{}, aim{};
    int16_t targetSector = -1, projectedSector = -1;
    bool floorAim = false;
    if (closeStomp && (stomp->pos.x != p->pos.x || stomp->pos.y != p->pos.y))
        look = getangle(stomp->pos.x - p->pos.x, stomp->pos.y - p->pos.y);
    if (clearBlocker)
    {
        aim = spriteCenter(plan.blocker);
        look = getangle(aim.x - p->pos.x, aim.y - p->pos.y);
        horizon = aimHorizon(*p, aim, PISTOL_WEAPON__STATIC);
    }
    else if (canAttack)
    {
        // Refresh the tracking point until the weapon fires; the worker's
        // offset is the projectile's predicted travel after that instant.
        target = spriteCenter(plan.targetId);
        targetSector = sprite[plan.targetId].sectnum;
        aim = { target.x + plan.leadOffset.x, target.y + plan.leadOffset.y, target.z + plan.leadOffset.z };
        if (validSector(targetSector) && sector[targetSector].lotag == ST_1_ABOVE_WATER)
        {
            int const floor = getflorzofslope(targetSector, target.x, target.y);
            if (target.z >= floor) target.z = floor - (4 << 8);
        }
        projectedSector = targetSector;
        updatesector(aim.x, aim.y, &projectedSector);
        if (validSector(projectedSector) && sector[projectedSector].lotag == ST_1_ABOVE_WATER)
        {
            int const floor = getflorzofslope(projectedSector, aim.x, aim.y);
            if (aim.z >= floor) aim.z = floor - (4 << 8);
        }
        int speed = explosiveSpeed(plan.weaponKind);
        if (DUKE && speed)
        {
            // Track the target's latest motion between the worker's decisions and the shot.
            if (sector[p->cursectnum].lotag == ST_2_UNDERWATER) speed /= 2;
            auto const& enemy = sprite[plan.targetId];
            auto const motion = enemy.picnum == APLAYER ? velocity(*g_player[P_Get(plan.targetId)].ps) : velocity(enemy);
            auto const lead = leadOffset(p->pos, target, motion, speed);
            vec3_t const projected { target.x + lead.x, target.y + lead.y, target.z + lead.z };
            floorAim = rocketFloorAim(*p, projected, targetSector, plan.weaponKind, plan.targetId, look, horizon);
        }
        if (!floorAim)
        {
            look = getangle(aim.x - p->pos.x, aim.y - p->pos.y);
            horizon = aimHorizon(*p, aim, plan.weaponKind);
        }
    }
    int const turn = angleDifference(fix16_to_int(p->q16ang), look);
    int const pitch = horizon - fix16_to_int(p->q16horiz) - fix16_to_int(p->q16horizoff);
    command.q16avel = fix16_from_int(clamp(turn, -112, 112));
    command.q16horz = fix16_from_int(clamp(pitch, -24, 24));
    command.fvel = mulscale9(plan.speed, sintable[(plan.move + 512) & 2047]) + p->fric.x;
    command.svel = mulscale9(plan.speed, sintable[plan.move]) + p->fric.y;
    if (plan.precise || closeStomp)
    {
        auto const& approach = closeStomp ? stomp->pos : plan.approach;
        command.fvel = preciseMovement(p->pos.x, approach.x, p->vel.x) + p->fric.x;
        command.svel = preciseMovement(p->pos.y, approach.y, p->vel.y) + p->fric.y;
    }
    brakeAtHazard(*p, command, plan.portal == plan.shore ? -1 : plan.pool);
    command.extbits = 1;
    command.bits = BIT(SK_RUN) | BIT(SK_AIMMODE);
    int const doorWall = plan.panelWall >= 0 ? plan.panelWall : plan.portal;
    bool const useDoor = doorWall >= 0 || plan.controlSprite >= 0;
    bool panelClosed = plan.panel < 0;
    if (E_SpriteIsValid(plan.panel) && sprite[plan.panel].lotag == SE_0_ROTATING_SECTOR)
    {
        auto const& mover = sprite[plan.panel];
        panelClosed = mover.extra != 1 && actor[plan.panel].tempang == 0 && validSector(mover.sectnum)
            && (mover.extra != 3 || sector[mover.sectnum].floorz == actor[plan.panel].t_data[3]);
    }
    if (plan.open && panelClosed && !p->toggle_key_flag && (!useDoor || (currentTick - state.usedDoorAt >= TickRate / 2
        && std::abs(turn) <= 64 && reachableDoor(*p, doorWall, plan.doorSector, plan.controlSprite, plan.controlTag))))
    {
        command.bits |= BIT(SK_OPEN);
        state.usedDoorAt = currentTick;
    }
    if (plan.jump && (p->jetpack_on || plan.jumpTo >= 0 || (currentTick & 7) > 2)) command.bits |= BIT(SK_JUMP);
    if (plan.crouch || crouchForStomp) command.bits |= BIT(SK_CROUCH);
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
    else if ((canAttack || clearBlocker || plan.placeMine) && plan.weapon >= 0 && plan.weapon != p->curr_weapon)
    {
        if (!p->interface_toggle_flag && plan.weapon < 10) command.bits |= uint32_t(plan.weapon + 1) << SK_WEAPON_BITS;
    }
    else if (plan.placeMine && p->curr_weapon == plan.weapon && std::abs(turn) <= 16 && std::abs(pitch) <= 5
             && wallForMine(p->pos, p->cursectnum, normalizeAngle(look), 279))
        command.bits |= BIT(SK_FIRE);
    else if (clearBlocker && p->curr_weapon == plan.weapon && std::abs(turn) <= 20 && std::abs(pitch) <= 9)
    {
        vec3_t muzzle = p->pos;
        muzzle.z += 2 << 8;
        hitdata_t hit{};
        hitscan(&muzzle, p->cursectnum, aim.x - muzzle.x, aim.y - muzzle.y, aim.z - muzzle.z, &hit, CLIPMASK1);
        if (hit.sprite == plan.blocker) command.bits |= BIT(SK_FIRE);
    }
    else if (canAttack && p->curr_weapon == plan.weapon)
    {
        bool const aligned = std::abs(turn) <= 20 && std::abs(pitch) <= 9;
        bool const hitscanWeapon = plan.weaponKind == SHOTGUN_WEAPON__STATIC || plan.weaponKind == CHAINGUN_WEAPON__STATIC
            || plan.weaponKind == PISTOL_WEAPON__STATIC;
        // A grounded Duke player applies the supplied turn and pitch before
        // processing the weapon. A hitscan shot can use that same update.
        bool const canFinishAim = !RR && !REALITY && hitscanWeapon && p->on_ground
            && !p->hard_landing && !p->access_incs && !p->knee_incs && !p->fist_incs
            && !p->return_to_center && p->transporter_hold <= 2 && sector[p->cursectnum].lotag != ST_2_UNDERWATER
            && std::abs(turn - fix16_to_int(command.q16avel)) <= 16
            && std::abs(pitch - fix16_to_int(command.q16horz)) <= 6;
        int const splash = projectileSplashRadius(plan.weaponKind, g_rpgRadius);
        if ((aligned || canFinishAim) && visible(p->pos, p->cursectnum, target, targetSector)
            && (floorAim || (rocketClearance(*p, aim, look, splash)
                && visible(p->pos, p->cursectnum, aim, projectedSector)))) command.bits |= BIT(SK_FIRE);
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
    hazardRegions.clear();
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
