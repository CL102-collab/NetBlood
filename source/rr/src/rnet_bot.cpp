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
// Bound a deliberate fall to a jetpack. Keep a health reserve for
// landing damage and a short run across the floor to collect it.
constexpr int JetpackDrop = 400 << 8;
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
enum class Passage { Walk, Door, Transport, Dive, Surface, Fall, CrossSlime, LedgeJump, Bridge, Leap, Crane, Shrunk, WarpLift };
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
    bool lowEntry = false;
    bool needsPlatform = false, glass = false;
    vec3_t seam = pos;
};
struct Room
{
    vec3_t center;
    std::vector<Portal> portals;
    bool damaging = false, severeHazard = false, mirror = false, externalOperator = false, moving = false;
    bool water = false, fallArrival = false, deepPit = false, jetpackPit = false;
    bool hazardRim = false, concave = false, activeForcefield = false;
    bool flatSlime = false, crawlspace = false, platform = false;
    int activatorTag = 0, lockTag = 0, rotatingPanel = -1, ringTag = 0;
    bool turntable = false, doubleDoor = false;
    bool triggerOnly = false, lift = false, rotating = false, warpLift = false;
    int train = -1;
    vec2_t divider{}, axis{};
    bool divided() const { return axis.x || axis.y; }
    bool side(vec3_t const& p) const
    {
        return (double(p.x) - divider.x) * axis.y > (double(p.y) - divider.y) * axis.x;
    }
    int64_t ceilingTravel = 0, floorTravel = 0;
};
struct DoorControl
{
    vec3_t pos;
    int sprite, sector, tag, accessMask;
    bool unlocks;
};
enum class Task { Exit, Button, Card, Switch, Boss, Trigger, Shrinker, Crack, Supply, Jetpack };
enum class GateUse { Ordinary, DisableField, EnterTurntable, CallTurntable, LeaveTurntable, CallTrain, RideTrain, AwaitTrain, Disembark, WallSwitch, RaiseExit, AwaitExit };
struct Objective
{
    vec3_t pos, aim;
    int sector, sprite, tag, access;
    Task task;
    int priority = 0;
    GateUse gate = GateUse::Ordinary;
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
    bool cover = false, inProjectilePath = false;
    MovementObstacle obstacle;
};
struct Threat
{
    vec3_t pos, velocity;
    int id, sector, health;
    bool visible, protectedTarget;
    uint32_t attackUntil = 0;
    bool stompable = false, boss = false, egg = false, miniboss = false;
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
struct Boundary
{
    vec3_t a, b;
    int wallNum;
    bool blocking;
};
enum class FirstLife { Active, DiedWithArmor, DiedWithoutArmor };

struct CornerTurn
{
    vec3_t first{}, second{};
    int sector = -1;
    uint32_t until = 0;
};

struct BotState
{
    CornerTurn turn;
    std::vector<Boundary> outline;
    std::vector<vec3_t> bends;
    bool cliff = false;
    vec3_t pos;
    vec3_t trapPosition;
    std::array<MovementProbe, Directions> probes{};
    ObstacleDetour detour;
    PanelApproach panel;
    DuctRoute duct;
    uint32_t enteredAt = 0;
    std::array<int, 3> avoidPortals{{ -1, -1, -1 }};
    std::vector<int> avoidObjectives;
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
    int enteredFrom = -1, jumpTo = -1, jumpSpeed = 0, cornerPortal = -1, patrol = -1;
    vec3_t landing{}, corner{};
    int pendingControl = -1, engagedTarget = -1;
    int lastTrain = -1;
    FirstLife firstLife = FirstLife::Active;
    bool lastLife = false, blockedLanding = false;
    bool scavengeForBoss = false, bossNearby = false, seekCover = false;
    bool grounded = false, standingClearance = false;
    bool unsupported = false;
    bool cautious = false;
    bool riding = false;
    bool hasTrapPosition = false;
    bool shrunk = false, jetpack = false, underwater = false, surfaceWater = false;
    bool down = false, out = false, shielded = false, exiting = false, thrown = false;
};
struct Snapshot
{
    std::vector<Room> rooms;
    std::vector<int> ducts;
    std::vector<DoorControl> controls;
    std::vector<Objective> objectives;
    std::vector<Pickup> pickups;
    std::vector<Tripwire> mines;
    std::array<BotState, MAXPLAYERS> players{};
    std::array<int, MAX_WEAPONS> weaponIds{};
    uint32_t tick = 0, mask = 0;
    int splashRadius = 0, height = 0;
    bool duke = false, coop = false, guardedExit = false, bossEncounter = false;
};
struct Plan
{
    CornerTurn turn;
    uint32_t token = 0, tick = 0;
    uint32_t recoveryFireUntil = 0;
    int move = -1, speed = 80, weapon = -1, look = -1, climb = 0;
    int targetId = -1, weaponKind = -1, pickup = -1, pickupSprite = -1;
    int stompTarget = -1;
    int portal = -1, doorSector = -1, controlSprite = -1, controlTag = 0, blocker = -1;
    int walkFrom = -1, walkTo = -1;
    int jumpTo = -1, patrol = -1;
    int objective = -1, demolitionTarget = -1;
    int pool = -1, shore = -1, jetpackLanding = -1;
    int panel = -1, panelWall = -1;
    vec3_t leadOffset{}, approach{};
    ObstacleDetour detour;
    DuctRoute duct;
    bool respawn = false, open = false, jump = false, crouch = false, useMedkit = false;
    bool useSteroids = false, toggleJetpack = false, placeMine = false, precise = false, defensiveFire = false;
    bool retrySafeWalk = false, retryLongWalk = false, alternateEntry = false;
    bool prioritizeActiveThreats = false;
    bool directAim = false, throwBomb = false, roundingCorner = false, followBend = false, waitingForTransport = false;
};
using Decisions = std::array<Plan, MAXPLAYERS>;

struct SlotState
{
    Plan plan;
    uint32_t token = 0, lastProgress = 0, retryAt = 0, usedDoorAt = 0, enteredAt = 0;
    int nearbyPickup = -1;
    double pickupRange = 0.;
    uint32_t pickupProgress = 0;
    unsigned immediateReturns = 0;
    int lastSector = -1, enteredFrom = -1, enteredBy = -1, entryPickup = -1;
    std::array<std::pair<int, uint32_t>, 3> failedPortals{{ { -1, 0 }, { -1, 0 }, { -1, 0 } }};
    int lastFailure = -1, consecutiveFailures = 0;
    int lastTrain = -1, trainAccess = 0;
    uint32_t trainTick = 0;
    uint32_t activeUntil = 0, hitscanFireUntil = 0;
    int hitscanAttacker = -1;
    FirstLife firstLife = FirstLife::Active;
    bool checkLoadout = false, cautious = false, shortOnAmmo = false;
    std::vector<std::pair<int, uint32_t>> failedObjectives;
    vec3_t lastPos{}, progressPos{};
    int stuck = 0, health = 0, avoidPickup = -1, lastUsedControl = -1;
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

int usableAmmo(BotState const& bot, int weapon)
{
    return armed(bot, weapon) ? bot.ammo[weapon] : 0;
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
    Portal const* recessedEntry = nullptr;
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
    std::vector<Route> otherSide;
    using Node = std::pair<double, int>;
    std::priority_queue<Node, std::vector<Node>, std::greater<Node>> open;
    result[bot.sector] = { 0, nullptr, bot.pos };
    open.emplace(0, bot.sector);
    bool const canFly = world.duke && (bot.jetpack || bot.inventory[GET_JETPACK] > 0);
    while (!open.empty())
    {
        auto const entry = open.top();
        open.pop();
        int const index = entry.second < 0 ? ~entry.second : entry.second;
        auto const& room = world.rooms[index];
        Route const from = entry.second < 0 ? otherSide[index] : result[index];
        if (entry.first > from.cost) continue;
        // Don't plan a shortcut through a pit before collecting the jetpack.
        if (room.jetpackPit && !canFly && from.first) continue;
        for (Portal const& portal : room.portals)
        {
            if (room.divided() && room.side(from.arrival) != room.side(portal.pos)) continue;
            if (portal.escapeOnly && !escaping) continue;
            if (portal.passage == Passage::Shrunk && !bot.shrunk) continue;
            // A distant ledge still indicates which way to explore. On
            // approach, route via the lift or its control before jumping.
            if (portal.needsPlatform && bot.unsupported && !canFly && from.cost < 6000.) continue;
            // Keep the walk above a room separate from its ground floor.
            if (portal.passage == Passage::Bridge && std::abs(int64_t(from.arrival.z) - portal.pos.z) > (20 << 8))
                continue;
            if (avoiding(bot, portal.id)) continue;
            if (portal.passage == Passage::CrossSlime && (portal.destination == index || avoiding(bot, portal.shore)))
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
            if (portal.rise > (world.coop && !destination.crawlspace ? (96 << 8) : JumpRise)
                && !destination.water && !canFly && !door && portal.passage != Passage::LedgeJump) continue;
            // A shrunken player moves too low to step up even a small curb.
            if (world.duke && bot.shrunk && !bot.jetpack && !door && portal.rise > 0 && (!world.coop || !from.first)) continue;
            if (portal.blocker >= 0 && (bot.shrunk || clearingWeapon(world, bot) < 0)) continue;
            // A pit or an active crusher can kill a bot before its next planned move.
            bool const landing = destination.jetpackPit && portal.passage == Passage::Walk
                && bot.health > 40 && portal.rise >= -JetpackDrop && !bot.shrunk;
            if (destination.severeHazard && !room.severeHazard && !landing) continue;
            if (destination.damaging && portal.rise < -DangerousDrop && !canFly
                && (!world.coop || destination.severeHazard) && !landing) continue;
            double cost = from.cost + distance(from.arrival, portal.pos) + 128 + controlCost;
            if (door) cost += 1200;
            if (portal.passage == Passage::Dive || portal.passage == Passage::Surface) cost += 700;
            if (portal.passage == Passage::Fall) cost += 1200;
            if (portal.passage == Passage::Crane) cost += 5000 + distance(portal.pos, portal.arrival);
            if (portal.passage == Passage::Leap) cost += 1800 + distance(portal.pos, portal.arrival);
            if (portal.passage == Passage::LedgeJump || portal.passage == Passage::Bridge)
                cost += distance(portal.pos, portal.arrival);
            if (portal.rise > bot.step) cost += 500;
            if (world.coop && portal.rise > JumpRise) cost += 2500;
            if (portal.rise < -LongDrop && !canFly) cost += 2200;
            if (portal.passage == Passage::CrossSlime)
            {
                double const exposure = distance(portal.pos, portal.arrival);
                cost += bot.inventory[GET_BOOTS] > 0 || bot.jetpack ? exposure + 400. : exposure * 1.5 + 1200.;
            }
            if (destination.damaging) cost += bot.inventory[GET_BOOTS] > 0 ? 900 : 3600;
            // A closed partition can cut one sector in two. Re-entering from
            // the opposite side (e.g. through a duct) reaches different exits.
            int next = portal.destination;
            if (destination.divided() && result[next].cost < Unreachable
                && destination.side(result[next].arrival) != destination.side(portal.arrival))
            {
                if (otherSide.empty()) otherSide.resize(result.size());
                next = ~next;
            }
            Route& to = next < 0 ? otherSide[~next] : result[next];
            if (cost < to.cost)
            {
                to = { cost, from.first ? from.first : &portal, portal.arrival, activation,
                       from.crossesSlime || portal.passage == Passage::CrossSlime };
                // Player collision can stop us before a shallow door jamb.
                // Keep the usable wall on the route through that recess.
                to.recessedEntry = from.recessedEntry;
                bool const duct = destination.crawlspace && portal.passage == Passage::Walk && portal.blocker < 0;
                bool const directDoor = door && (destination.warpLift || (!destination.lift && portal.operatorSector == portal.destination)
                    || portal.operatorSector < 0);
                if (world.coop && (directDoor || duct) && from.first && from.first->passage == Passage::Walk
                    && !to.recessedEntry && !portal.controlTag && distance(from.first->seam, portal.seam) < 164.)
                    to.recessedEntry = &portal;
                if (destination.crawlspace) to.ductEntry = from.ductEntry >= 0 ? from.ductEntry : portal.destination;
                open.emplace(cost, next);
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
            if ((world.bossEncounter || bot.unsupported) && !pickup.weaponStays && bot.ammo[world.weaponIds[index]] < bot.maxAmmo[world.weaponIds[index]])
                return pickup.value * .5f;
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

double segmentDistance(vec3_t const& a, vec3_t const& b, double x, double y)
{
    double const dx = double(b.x) - a.x, dy = double(b.y) - a.y;
    double const offsetX = x - a.x, offsetY = y - a.y;
    double const lengthSquared = dx * dx + dy * dy;
    double const fraction = lengthSquared > 0 ? clamp((offsetX * dx + offsetY * dy) / lengthSquared, 0., 1.) : 0.;
    return std::hypot(offsetX - fraction * dx, offsetY - fraction * dy);
}

double wireDistance(Tripwire const& mine, double x, double y)
{
    return segmentDistance(mine.origin, mine.end, x, y);
}

// A beam across a corridor can leave no safe lateral escape. Start
// jumping before reaching it, including during a combat sidestep.
bool approachingWire(Snapshot const& world, BotState const& bot, int angle, double minAdvance)
{
    auto const& ahead = bot.probes[normalizeAngle(angle + 1024 / Directions) * Directions / 2048].pos;
    for (auto const& mine : world.mines)
    {
        if (std::abs(int64_t(bot.pos.z) - mine.origin.z) > (42 << 8)) continue;
        double const gap = wireDistance(mine, bot.pos.x, bot.pos.y);
        if (gap < 1500. && wireDistance(mine, ahead.x, ahead.y) < gap - minAdvance) return true;
    }
    return false;
}

int movement(Snapshot const& world, BotState const& bot, int desired, bool leavingDanger, int pool, bool seekCover = false)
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
        if (probe.touchesForcefield || probe.inProjectilePath) score -= 1200.;
        if (seekCover && probe.cover && moved >= 96.) score += 650.;
        if (probe.sector >= 0 && probe.sector != pool)
        {
            auto const& next = world.rooms[probe.sector];
            if (next.mirror) score -= 4000.;
            if (next.severeHazard && !world.rooms[bot.sector].severeHazard) score -= 4000.;
            if (next.damaging && !bot.jetpack)
            {
                if (probe.deepDrop && bot.inventory[GET_JETPACK] <= 0) score -= 4000.;
                else if (bot.inventory[GET_BOOTS] <= 0) score -= seekCover ? 1800. : leavingDanger ? 600. : 120.;
            }
        }
        for (auto const& other : bot.nearbyPlayers)
            score += .8 * std::min(distance(other, pos), 480.);
        for (auto const& mine : world.mines)
        {
            // Keep the crossing direction while clearing the beam.
            if (bot.unsupported && !bot.grounded && !bot.jetpack && !bot.underwater) continue;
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

bool bossTile(int pic)
{
    return pic == BOSS1 || pic == BOSS2 || pic == BOSS3 || pic == BOSS4;
}

// A lone player with no healing needs to reduce the number of attackers.
// After losing the first life without armor, keep finishing wounded enemies
// even when the replacement loadout has little health or ammunition.
bool focusFire(Snapshot const& world, BotState const& bot, int strongest)
{
    if (bot.firstLife != FirstLife::Active) return bot.firstLife == FirstLife::DiedWithoutArmor;
    if (bot.engagedTarget < 0 || bot.inventory[GET_FIRSTAID]) return false;
    if (bot.health * 4 >= bot.maxHealth * 5) return true;
    if (bot.inventory[GET_SHIELD] || bot.health * 4 < bot.maxHealth * 3) return false;

    int const pistol = world.weaponIds[PISTOL_WEAPON__STATIC];
    return strongest == PISTOL_WEAPON__STATIC || usableAmmo(bot, pistol) >= bot.maxAmmo[pistol] / 2;
}

// Rank visible enemies by the cost of engaging them. Prefer a recent
// attacker and finish a wounded target before switching to a fresh one.
double targetCost(Snapshot const& world, BotState const& bot, Threat const& enemy, double cost, bool focus)
{
    if (int32_t(enemy.attackUntil - world.tick) > 0) cost *= .75;
    if (focus)
    {
        cost *= .65 + .35 * std::min(enemy.health, 100) / 100.;
        if (enemy.id == bot.engagedTarget) cost *= .8;
    }
    return cost;
}

bool clustered(Snapshot const& world, BotState const& bot, Threat const& enemy)
{
    return std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& nearby) {
        return nearby.id != enemy.id && nearby.visible && distance(enemy.pos, nearby.pos) < world.splashRadius
            && std::abs(int64_t(enemy.pos.z) - nearby.pos.z) < (32 << 8);
    });
}

void coopCombat(Snapshot const& world, BotState const& bot, Plan& plan)
{
    if (bot.shrunk || bot.shielded || plan.open || plan.blocker >= 0 || plan.placeMine) return;

    // Keep a loaded hitscan weapon in hand while moving between objectives.
    int gun = -1, strongest = -1;
    for (int kind : { CHAINGUN_WEAPON__STATIC, SHOTGUN_WEAPON__STATIC, PISTOL_WEAPON__STATIC })
    {
        int const weapon = world.weaponIds[kind];
        if (!armed(bot, weapon)) continue;
        if (strongest < 0) strongest = kind;
        if (gun < 0 || weapon == bot.weapon) gun = kind;
    }

    bool const soloFight = bot.unsupported && !world.bossEncounter;
    bool const focus = soloFight && focusFire(world, bot, strongest);
    int const shotgun = world.weaponIds[SHOTGUN_WEAPON__STATIC];
    int const rockets = world.weaponIds[RPG_WEAPON__STATIC];
    int const shells = usableAmmo(bot, shotgun);
    bool const preferShotgun = focus && shells > 0;

    // Keep a rocket reserve for tougher enemies. Spend it earlier if hurt
    // or if one blast can hit several enemies and the shotgun is low.
    bool const vulnerable = bot.health * 5 < bot.maxHealth * 2
        || (!bot.inventory[GET_SHIELD] && bot.health * 2 < bot.maxHealth);
    bool const emergency = vulnerable && (shells < bot.maxAmmo[shotgun] / 2 || usableAmmo(bot, rockets) >= 10);
    bool const needBurst = strongest != SHOTGUN_WEAPON__STATIC || shells < 4;
    bool const allowSplash = soloFight && !focus && bot.inventory[GET_SHIELD] < bot.maxArmor
        && bot.inventory[GET_FIRSTAID] < bot.maxHealth / 5
        && (armed(bot, rockets) || armed(bot, world.weaponIds[DEVISTATOR_WEAPON__STATIC]));

    double best = Unreachable;
    for (auto const& enemy : bot.threats)
    {
        if (!enemy.visible || enemy.protectedTarget || enemy.health <= 0) continue;
        double const range = distance(bot.pos, enemy.pos);
        // A ceiling gun can be visible far above the maximum weapon pitch.
        // Do not stop or empty a magazine into the wall below it.
        double const pitch = 8. * (double(bot.pos.z) - enemy.pos.z) / std::max(1., range);
        if ((soloFight || (bot.scavengeForBoss && !enemy.boss))
            && (pitch < HORIZ_MIN - 100 || pitch > HORIZ_MAX - 100)) continue;
        int const aim = direction(bot.pos, enemy.pos);
        double const effort = std::hypot(range, (double(enemy.pos.z) - bot.pos.z) / 16.)
            + .5 * std::abs(angleDifference(bot.angle, aim));
        double const cost = targetCost(world, bot, enemy, effort, focus) * (enemy.miniboss ? .65 : 1.)
            + (plan.prioritizeActiveThreats && enemy.egg ? 5000. : 0.);
        if (cost >= best) continue;

        // Keep the shotgun out until the target is well outside its
        // effective range. Switching back and forth interrupts firing.
        int kind = bot.unsupported || enemy.boss || range < 4000. ? strongest : gun;
        if (preferShotgun && range < (bot.weapon == shotgun ? 3800. : 3000.)) kind = SHOTGUN_WEAPON__STATIC;
        bool const useSplash = allowSplash && enemy.health >= 75 && (emergency || (needBurst && clustered(world, bot, enemy)));
        // Leave extra room for movement. The input tick checks the actual ray.
        if ((enemy.boss ? bot.unsupported : enemy.health >= 250) || gun < 0 || useSplash)
            for (int rocket : { RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC })
                if (armed(bot, world.weaponIds[rocket]) && range > projectileSplashRadius(rocket, world.splashRadius) + 1200.)
                {
                    kind = rocket;
                    break;
                }
        if (kind < 0 && range < 700.) kind = KNEE_WEAPON__STATIC;
        if (kind < 0 && armed(bot, world.weaponIds[FREEZE_WEAPON__STATIC])) kind = FREEZE_WEAPON__STATIC;
        if (kind < 0 && range > 1200. && armed(bot, world.weaponIds[SHRINKER_WEAPON__STATIC])) kind = SHRINKER_WEAPON__STATIC;
        if (kind < 0) continue;

        best = cost;
        plan.look = aim;
        plan.targetId = enemy.id;
        plan.weaponKind = kind;
        plan.weapon = world.weaponIds[kind];
        plan.defensiveFire = true;
        plan.recoveryFireUntil = enemy.attackUntil;
        int speed = explosiveSpeed(kind);
        if (bot.underwater) speed /= 2;
        if (kind == FREEZE_WEAPON__STATIC) speed = RocketSpeed;
        if (kind == SHRINKER_WEAPON__STATIC) speed = ShrinkerSpeed;
        // A large target turning in place can report full running velocity.
        // A direct shot is more reliable than leading it into a wall.
        plan.directAim = enemy.boss && bot.unsupported;
        plan.leadOffset = plan.directAim ? vec3_t{} : leadOffset(bot.pos, enemy.pos, enemy.velocity, speed);
    }
}

// Both endpoints are inside the room. A straight walk may still cross a
// wall or cut over the edge of a drop. Leave room for the player's radius.
bool clearWalk(BotState const& bot, vec3_t const& a, vec3_t const& b, bool shortcut = false, bool radius = true)
{
    double const dx = double(b.x) - a.x, dy = double(b.y) - a.y;
    double const length2 = dx*dx + dy*dy;
    if (length2 < 1.) return true;
    for (auto const& line : bot.outline)
    {
        if (shortcut && !line.blocking) continue;
        double const x = double(line.a.x) - a.x, y = double(line.a.y) - a.y;
        double const u = double(line.b.x) - line.a.x, v = double(line.b.y) - line.a.y;
        double const cross = dx*y - dy*x, along = dx*x + dy*y;
        if (radius && along > 0. && along < length2 && cross*cross < 164.*164.*length2) return false;
        double const d = dx*v - dy*u, t = x*v - y*u;
        if (cross * (cross+d) <= 0. && t * (t-d) < 0.) return false;
    }
    return true;
}

bool nextBend(BotState const& bot, Portal const* edge, vec3_t goal, vec3_t& waypoint, CornerTurn& turn)
{
    if (bot.bends.empty()) return false;
    if (edge && edge->passage != Passage::Leap)
    {
        if (edge->passage != Passage::Walk && edge->passage != Passage::Door) return false;
        auto const found = std::find_if(bot.outline.begin(), bot.outline.end(), [edge](Boundary const& w) {
            return w.wallNum == edge->id;
        });
        if (found == bot.outline.end()) return false;
        auto const& a = found->a;
        auto const& b = found->b;
        double const len = distance(a, b);
        if (len < NarrowPortalWidth) return false;
        goal.x = int((double(a.x) + b.x) * .5 - (double(b.y) - a.y) * 240. / len);
        goal.y = int((double(a.y) + b.y) * .5 + (double(b.x) - a.x) * 240. / len);
    }
    if (clearWalk(bot, bot.pos, goal, !bot.cliff))
    {
        waypoint = goal;
        return bot.cliff;
    }
    // Search a visibility graph over the inset corners of this sector.
    auto points = bot.bends;
    if (bot.unsupported && bot.cliff)
    {
        // A corner inset from a pit may still overlap the far wall of a
        // narrow ledge. Do not steer into a gap too small for the player.
        points.erase(std::remove_if(points.begin(), points.end(), [&](vec3_t const& p) {
            return std::any_of(bot.outline.begin(), bot.outline.end(), [&](Boundary const& wall) {
                return wall.blocking && segmentDistance(wall.a, wall.b, p.x, p.y) < 164.;
            });
        }), points.end());
    }
    points.push_back(goal);
    points.push_back(bot.pos);
    std::vector<double> cost(points.size(), Unreachable);
    std::vector<int> first(points.size(), -1), second(points.size(), -1);
    using Node = std::pair<double, int>;
    std::priority_queue<Node, std::vector<Node>, std::greater<Node>> open;
    int const start = int(points.size()) - 1;
    cost[start] = 0.;
    open.emplace(0., start);
    while (!open.empty())
    {
        auto const top = open.top();
        open.pop();
        int const i = top.second;
        if (top.first > cost[i]) continue;
        if (i == start-1)
        {
            waypoint = points[first[i]];
            if (edge && second[i] >= 0)
                turn = { waypoint, points[second[i]], bot.sector, 0 };
            return true;
        }
        for (int j = 0; j < start; ++j)
        {
            double const candidate = cost[i] + distance(points[i], points[j]);
            if (candidate >= cost[j] || !clearWalk(bot, points[i], points[j], !bot.cliff)) continue;
            cost[j] = candidate;
            first[j] = i == start ? j : first[i];
            second[j] = i == start ? -1 : first[i] == i ? j : second[i];
            open.emplace(candidate, j);
        }
    }
    return false;
}

Objective const* chooseObjective(Snapshot const& world, BotState const& bot, std::vector<Route> const& paths)
{
    Objective const* best = nullptr;
    double bestCost = Unreachable;
    bool checkedTunnels = false, needShrinker = false;
    for (auto const& obj : world.objectives)
    {
        if (obj.task == Task::Shrinker && bot.shrunk) continue;
        if (obj.task == Task::Jetpack && (bot.shrunk || bot.inventory[GET_JETPACK])) continue;
        // A high control mounted above a lift cannot be operated until
        // the platform starts up. Don't blacklist it while it is out of reach.
        if (obj.task == Task::Switch && !bot.jetpack && world.rooms[obj.sector].floorTravel < 0
            && !world.rooms[obj.sector].moving && int64_t(obj.pos.z) - obj.aim.z > (96 << 8)) continue;
        if (obj.task == Task::Card ? (obj.access & bot.accessMask) != 0 : (obj.access & ~bot.accessMask) != 0) continue;
        if (std::find(bot.avoidObjectives.begin(), bot.avoidObjectives.end(), obj.sprite) != bot.avoidObjectives.end()) continue;
        double cost = travel(paths, obj.sector, obj.pos);
        if (bot.pendingControl >= 0 && obj.sprite == bot.pendingControl && cost <= 1100.) return &obj;
        // Finish disabling a nearby forcefield before turning the platform
        // away. Once the route is clear, return via the controls on this side.
        if (obj.gate == GateUse::DisableField && (cost < 4000. || (bot.unsupported && cost != Unreachable
            && distance(bot.pos, obj.pos) < 2800.))) return &obj;
        if (obj.gate == GateUse::EnterTurntable && !world.guardedExit) continue;
        // A blocked landing must be able to call the turntable back
        // while a separate forcefield still guards the exit.
        if (obj.gate == GateUse::CallTurntable
            && (obj.sector != bot.sector || (world.guardedExit && !bot.blockedLanding))) continue;
        if (obj.gate == GateUse::LeaveTurntable && (world.guardedExit || world.rooms[obj.sector].activatorTag != obj.tag
            || paths[obj.sector].cost > 7200.)) continue;
        if (obj.gate == GateUse::AwaitExit && cost > 6000.) continue;
        if (obj.gate == GateUse::RideTrain && obj.tag == bot.lastTrain) continue;
        if (obj.gate == GateUse::Disembark && (obj.tag != bot.lastTrain || world.rooms[bot.sector].train < 0)) continue;
        if (obj.task == Task::Jetpack)
        {
            // Consider the whole trip. Two jetpacks can be equally close
            // to us but on opposite sides of a landing.
            double nearest = Unreachable;
            for (auto const& other : world.objectives)
                if (other.task == Task::Trigger && other.pos.z < obj.pos.z - JumpRise)
                    nearest = std::min(nearest, distance(obj.pos, other.pos));
            if (nearest != Unreachable) cost += nearest;
        }
        cost -= obj.priority;
        if (obj.task == Task::Exit || obj.task == Task::Button || obj.task == Task::Boss) cost -= 100000.;
        else if (obj.task == Task::Switch && obj.access) cost -= 80000.;
        else if (obj.task == Task::Card) cost -= bot.unsupported ? 85000. : 45000.;
        else if (obj.task == Task::Supply)
        {
            if (!bot.unsupported || bot.shrunk || cost > 18000.) continue;
            int const weapon = world.weaponIds[obj.tag];
            if (!(bot.ownedWeapons & BIT(weapon)) || bot.ammo[weapon] >= bot.maxAmmo[weapon]) continue;
            cost -= 100000.;
        }
        else if (obj.task == Task::Crack)
        {
            if (cost == Unreachable || bot.shrunk) continue;
            if (!bot.thrown && !bot.ammo[world.weaponIds[HANDBOMB_WEAPON__STATIC]])
            {
                // Cover a teammate handling the demolition from the supply
                // point even if weapon-stay prevents a second pickup.
                bool const cover = std::any_of(world.players.begin(), world.players.end(), [&](BotState const& ally) {
                    return ally.health > 0 && (ally.thrown || ally.ammo[world.weaponIds[HANDBOMB_WEAPON__STATIC]])
                        && distance(ally.pos, obj.aim) < 6000.;
                });
                if (std::none_of(world.pickups.begin(), world.pickups.end(), [&](Pickup const& item) {
                        return item.kind == PickupKind::Weapon && item.kindIndex == HANDBOMB_WEAPON__STATIC
                            && item.available && (cover || pickupValue(world, bot, item, false) > 0.f
                                || (bot.unsupported && distance(item.pos, obj.aim) < 1600.))
                            && paths[item.sector].cost != Unreachable && distance(item.pos, obj.aim) < 4000.;
                    })) continue;
            }
            // Conserve explosives while there are cards or accessible
            // controls. Some cracks lead only to optional supplies.
            cost += 4000.;
        }
        else if (obj.task == Task::Shrinker)
        {
            if (cost == Unreachable) continue;
            // All firing positions share the same hypothetical route search.
            if (!checkedTunnels)
            {
                BotState small = bot;
                small.shrunk = true;
                auto const tunnels = routes(world, small, false);
                needShrinker = std::any_of(world.objectives.begin(), world.objectives.end(), [&](Objective const& next) {
                    return next.task != Task::Shrinker && paths[next.sector].cost == Unreachable && tunnels[next.sector].cost != Unreachable;
                });
                checkedTunnels = true;
            }
            if (!needShrinker) continue;
            // Catch the ray near the entrance to the low passage. Crossing
            // the room after shrinking can use up most of the effect.
            double approach = Unreachable;
            for (auto const& edge : world.rooms[obj.sector].portals)
                if (edge.passage == Passage::Shrunk)
                    approach = std::min(approach, distance(edge.pos, obj.pos));
            cost += 2. * std::min(approach, 4096.) - 45000.;
        }
        else if (obj.task == Task::Trigger) cost -= 16000.;
        if (cost < bestCost)
        {
            best = &obj;
            bestCost = cost;
        }
    }
    return best;
}

// A drop from a transporter can give a single chance to reach a high
// ledge. Steer while falling and leave the final approach to normal routes.
int ledgeSupply(Snapshot const& world, BotState const& bot, vec3_t const& from)
{
    int heading = -1;
    float best = 0;
    for (auto const& item : world.pickups)
    {
        if (item.kind != PickupKind::Weapon || !item.available
            || int64_t(item.pos.z) - from.z < -(64 << 8) || int64_t(item.pos.z) - from.z > (192 << 8)
            || distance(from, item.pos) > 2800.) continue;
        float const value = pickupValue(world, bot, item, false) * (item.kindIndex == CHAINGUN_WEAPON__STATIC ? 1.5f : 1.f);
        if (value > best)
        {
            heading = direction(from, item.pos);
            best = value;
        }
    }
    return heading;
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
    // A rotating floor carries a grounded player. Remain aboard until
    // the opening on the far side is aligned with its landing.
    if (room.warpLift && room.moving)
    {
        plan.move = plan.look = bot.angle;
        plan.waitingForTransport = plan.precise = true;
        plan.approach = room.center;
        return plan;
    }
    if ((bot.unsupported && bot.riding) || (room.train >= 0 && room.moving))
    {
        plan.move = plan.look = bot.angle;
        plan.precise = true;
        plan.waitingForTransport = true;
        plan.approach = bot.pos;
        return plan;
    }
    if (world.bossEncounter && !bot.grounded && int64_t(room.center.z) - bot.pos.z > (80 << 8)
        && (room.fallArrival || (bot.enteredFrom >= 0 && world.rooms[bot.enteredFrom].fallArrival)))
    {
        int const heading = ledgeSupply(world, bot, bot.pos);
        if (heading >= 0)
        {
            plan.move = plan.look = heading;
            return plan;
        }
    }
    if (bot.jumpTo >= 0)
    {
        // The player crosses the lower room in midair. Don't route back
        // to the takeoff platform while still clearing the ledge.
        plan.jumpTo = bot.jumpTo;
        plan.duct = bot.duct;
        plan.approach = bot.landing;
        plan.look = plan.move = direction(bot.pos, bot.landing);
        plan.speed = bot.jumpSpeed;
        return plan;
    }
    plan.crouch = room.crawlspace;
    if (bot.exiting)
    {
        // Stay under cover during a timed exit. Dying can cancel it.
        plan.move = plan.look = bot.angle;
        plan.precise = true;
        plan.approach = bot.pos;
        coopCombat(world, bot, plan);
        return plan;
    }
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
    bool const canEscapePit = room.jetpackPit || (room.deepPit && bot.inventory[GET_JETPACK]);
    bool const leavingDanger = !canEscapePit && (room.severeHazard
        || (room.damaging && !bot.jetpack && bot.inventory[GET_BOOTS] == 0));
    bool const onEscapeRim = room.hazardRim
        && std::any_of(room.portals.begin(), room.portals.end(), [](Portal const& portal) { return portal.escapeOnly; })
        && std::none_of(room.portals.begin(), room.portals.end(), [&](Portal const& portal) {
            auto const& next = world.rooms[portal.destination];
            return !portal.escapeOnly && !portal.controlTag && !next.damaging && !next.severeHazard && portal.rise <= JumpRise;
        });
    bool const escaping = leavingDanger || onEscapeRim;
    bool const soloBoss = bot.unsupported && world.bossEncounter;
    bool const needRockets = soloBoss && bot.ammo[world.weaponIds[RPG_WEAPON__STATIC]] < 20;
    // When the exit or its platform control is within a short run, keep
    // advancing under fire instead of stopping to clear every enemy.
    auto const directPaths = routes(world, bot, escaping);
    auto const finishing = [&](Objective const& obj) {
        return (obj.gate == GateUse::RaiseExit || obj.gate == GateUse::AwaitExit
                || (obj.task == Task::Button && world.rooms[obj.sector].floorTravel))
            && travel(directPaths, obj.sector, obj.pos) < 8000.;
    };
    if (world.coop && !leavingDanger && !bot.shrunk && !bot.shielded)
    {
        for (auto const& enemy : bot.threats)
        {
            if (!enemy.boss) continue;
            if (needRockets && !enemy.visible) break;
            // Keep moving across the boss's line of fire. Give splash weapons
            // room to work and close back in before losing sight of it.
            int const side = (slot + world.tick / 48) & 1 ? -1 : 1;
            double const range = distance(bot.pos, enemy.pos);
            double const standOff = bot.unsupported ? 13000. : 10000.;
            int const strafe = range < standOff ? 736 : range > standOff + 3000. ? 320 : 512;
            // Keep a clear firing lane at range. Resume dodging when the
            // boss closes or its gunfire starts landing.
            if (bot.unsupported && !bot.seekCover && range > 8500. && bot.grounded && bot.health > 30)
            {
                plan.precise = true;
                plan.approach = bot.pos;
            }
            plan.look = direction(bot.pos, enemy.pos);
            plan.move = movement(world, bot, normalizeAngle(plan.look + side * strafe), false, -1, bot.seekCover);
            coopCombat(world, bot, plan);
            if (!enemy.visible || plan.weapon >= 0) return plan;
            plan.look = plan.move = -1;
            break;
        }
        // With no covering fire, deal with a visible threat before running
        // through its position into another room full of enemies.
        bool const clearPath = !world.bossEncounter || (bot.scavengeForBoss && !bot.bossNearby);
        if (bot.unsupported && clearPath && bot.grounded && !bot.underwater && !bot.surfaceWater && !room.crawlspace)
        {
            plan.prioritizeActiveThreats = std::any_of(world.objectives.begin(), world.objectives.end(), finishing);
            Plan fight = plan;
            coopCombat(world, bot, fight);
            // Against several enemies a pistol cannot clear the room in time.
            // Keep shooting while moving towards a better weapon instead.
            bool const outgunned = fight.weaponKind == PISTOL_WEAPON__STATIC
                && std::count_if(bot.threats.begin(), bot.threats.end(), [](Threat const& threat) {
                    return threat.visible && threat.health > 75;
                }) >= 2 && std::any_of(world.pickups.begin(), world.pickups.end(), [&](Pickup const& pickup) {
                    return pickup.available && pickup.kind == PickupKind::Weapon && pickup.kindIndex != PISTOL_WEAPON__STATIC
                        && std::abs(int64_t(pickup.pos.z) - bot.pos.z) < LongDrop && distance(bot.pos, pickup.pos) < 7500.;
                });
            bool const nearExit = std::any_of(world.objectives.begin(), world.objectives.end(), [&](Objective const& obj) {
                return finishing(obj) || (obj.task == Task::Button && directPaths[obj.sector].cost != Unreachable
                    && std::abs(int64_t(obj.pos.z) - bot.pos.z) < LongDrop && distance(bot.pos, obj.pos) < 4200.);
            });
            if (!nearExit && !outgunned && fight.weapon >= 0 && fight.weaponKind != KNEE_WEAPON__STATIC)
            {
                for (auto const& enemy : bot.threats)
                {
                    if (enemy.id != fight.targetId) continue;
                    double const range = distance(bot.pos, enemy.pos);
                    if (range > (enemy.miniboss && explosiveSpeed(fight.weaponKind) ? 10500. : 4200.)) break;
                    int const side = (slot + world.tick / 21) & 1 ? -1 : 1;
                    double const standOff = enemy.miniboss && explosiveSpeed(fight.weaponKind) ? 6800.
                        : bot.cautious ? 4000. : 3200.;
                    int const strafe = range < standOff ? 768 : 512;
                    fight.move = movement(world, bot, normalizeAngle(fight.look + side * strafe), false, -1);
                    fight.jump = approachingWire(world, bot, fight.move, 0.);
                    return fight;
                }
            }
        }
    }
    // An inset corner can lie across a coplanar sector seam. Follow the
    // turn through that seam instead of immediately aiming back at its midpoint.
    if (bot.turn.sector >= 0 && !escaping)
    {
        plan.turn = bot.turn;
        plan.approach = distance(bot.pos, bot.turn.first) > 84. ? bot.turn.first : bot.turn.second;
        if (distance(bot.pos, bot.turn.first) <= 84.) plan.turn.first = bot.turn.second;
        plan.followBend = plan.precise = true;
        plan.move = plan.look = direction(bot.pos, plan.approach);
        coopCombat(world, bot, plan);
        return plan;
    }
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
    plan.useSteroids = bot.shrunk && !world.coop && bot.inventory[GET_STEROIDS] == 400;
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
    double const defenderRange = bot.stuck > 8 || !recoveryNearby ? TrappedDefensiveRange : DefensiveRange;
    double defenderCost = Unreachable;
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
        if (!ready && (!threat.visible || weapon < 0 || range >= defenderRange)) continue;
        // Keep real distances for weapon safety and defensive range limits.
        // An unseen opponent still costs the full route to their position.
        double const trip = threat.visible ? range : travel(paths, threat.sector, threat.pos);
        double const cost = world.duke && !world.coop && threat.visible && weapon >= 0
            ? targetCost(world, bot, threat, range, true) : trip;
        if (!ready)
        {
            if (cost < defenderCost)
            {
                defenderCost = cost;
                defenderTarget = &threat;
                defenderWeapon = weapon;
            }
            continue;
        }
        double const score = (threat.visible ? 195. : 120.) / (1. + cost / 3000.)
            + (trip < 4000 ? 120. / (2 + threat.health) : 0.);
        if (score > best)
        {
            best = score;
            goalSector = threat.sector;
            goal = threat.pos;
            opponent = &threat;
            weaponType = weapon;
        }
    }

    int supply = -1;
    double supplyScore = 0.;
    for (size_t i = 0; i < world.pickups.size(); ++i)
    {
        auto const& pickup = world.pickups[i];
        auto const& shelf = world.rooms[pickup.sector];
        if (shelf.divided() && shelf.side(paths[pickup.sector].arrival) != shelf.side(pickup.pos)) continue;
        if (pickup.sprite == bot.avoidPickup) continue;
        // An optional ammo box isn't worth crossing a live tripwire.
        if (bot.unsupported && pickup.kind == PickupKind::Ammo && std::any_of(world.mines.begin(), world.mines.end(),
            [&](Tripwire const& mine) {
                return std::abs(int64_t(pickup.pos.z) - mine.origin.z) < (48 << 8)
                    && wireDistance(mine, pickup.pos.x, pickup.pos.y) < 1100.;
            })) continue;
        float value = pickup.available ? pickupValue(world, bot, pickup, hasGoodWeapon) : 0.f;
        if (value <= 0) continue;
        // Don't interrupt an escape or double back through a duct for ammo.
        // Items directly in the bot's path are still collected on the way.
        auto const* first = paths[pickup.sector].first;
        if (!recoveryPickup(pickup) && (bot.duct.retreat || (first && first->destination == bot.enteredFrom
            && world.rooms[first->destination].crawlspace && world.tick - bot.enteredAt < 2 * TickRate))) continue;
        double const trip = travel(paths, pickup.sector, pickup.pos);
        double const score = value / (1. + trip / 2600.) * (claimedPickups[i] && trip > 1200. ? .6 : 1.);
        // Stock up before a boss fight or when fighting without support.
        // A loaded pistol may only last through the next enemy.
        if ((world.bossEncounter || bot.unsupported) && !escaping && score > supplyScore && directPaths[pickup.sector].cost != Unreachable)
        {
            bool const gun = (pickup.kind == PickupKind::Weapon || pickup.kind == PickupKind::Ammo)
                && (pickup.kindIndex == SHOTGUN_WEAPON__STATIC || pickup.kindIndex == CHAINGUN_WEAPON__STATIC
                    || pickup.kindIndex == RPG_WEAPON__STATIC || pickup.kindIndex == DEVISTATOR_WEAPON__STATIC
                    || pickup.kindIndex == PISTOL_WEAPON__STATIC);
            // A lone player needs a full arsenal for a boss. Make longer
            // trips for weapons and collect ordinary refills along the way.
            if (soloBoss && ((recoveryPickup(pickup) && bot.health >= 85 && pickup.value < 50.f)
                || (pickup.kind == PickupKind::Ammo && trip > 1800.))) continue;
            double const gunRange = soloBoss ? 16000. : bot.unsupported ? 7500. : 4400.;
            double const recoveryRange = bot.unsupported && !soloBoss ? 3800. : 2800.;
            if ((gun && trip < gunRange) || ((recoveryPickup(pickup) || pickup.kind == PickupKind::Armor) && trip < recoveryRange))
            {
                supplyScore = score;
                supply = int(i);
            }
        }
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
        double const score = (world.coop && range < 4000. ? 1000. : 200.) / (1. + range / 1500.);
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
    Objective const* objective = nullptr;
    if (world.coop && !approachAlly && !stompTarget && (!room.severeHazard || canEscapePit))
    {
        objective = chooseObjective(world, bot, directPaths);
        // A boss may still be below the floor as the fight starts. Use
        // this window to collect rockets before circling it.
        if (needRockets && objective && objective->task == Task::Boss && distance(bot.pos, objective->pos) < 19000.)
        {
            double nearest = 14000.;
            int ammo = -1;
            for (size_t i = 0; i < world.pickups.size(); ++i)
            {
                auto const& item = world.pickups[i];
                if (!item.available || item.kind != PickupKind::Ammo || item.kindIndex != RPG_WEAPON__STATIC
                    || !pickupValue(world, bot, item, true) || item.sprite == bot.avoidPickup
                    || directPaths[item.sector].cost == Unreachable || std::abs(int64_t(item.pos.z) - bot.pos.z) > (80 << 8)) continue;
                double const trip = distance(bot.pos, item.pos);
                if (trip < nearest)
                {
                    nearest = trip;
                    ammo = int(i);
                }
            }
            if (ammo >= 0)
            {
                auto const& item = world.pickups[ammo];
                plan.pickup = ammo;
                plan.pickupSprite = item.sprite;
                plan.precise = nearest < 1350.;
                plan.approach = item.pos;
                plan.move = plan.look = movement(world, bot, direction(bot.pos, item.pos), false, -1);
                coopCombat(world, bot, plan);
                return plan;
            }
        }
        // Operate the platform before trying to collect supplies across
        // it. When healthy and close to an exit, finish the crossing.
        bool const committed = bot.unsupported && objective
            && ((!bot.threats.empty() && finishing(*objective)) || (canEscapePit && bot.inventory[GET_JETPACK] && objective->task == Task::Trigger)
                || (objective->gate == GateUse::EnterTurntable && objective->sector == bot.sector)
                || (objective->task == Task::Exit && bot.health >= 75 && distance(bot.pos, objective->pos) < 7500.));
        if (!committed && supply >= 0)
        {
            auto const& item = world.pickups[supply];
            // A loaded bot can work the controls before diverting to a
            // weapon or refill on the moving part of a turntable.
            auto const& supplyRoom = world.rooms[item.sector];
            bool const weaponSupply = item.kind == PickupKind::Weapon || item.kind == PickupKind::Ammo;
            bool const rotatingDetour = bot.unsupported && !soloBoss && objective && weaponSupply
                && item.sector != bot.sector && supplyRoom.rotating && supplyRoom.activatorTag;
            bool const combatReserve = usableAmmo(bot, world.weaponIds[PISTOL_WEAPON__STATIC]) >= 48
                || usableAmmo(bot, world.weaponIds[SHOTGUN_WEAPON__STATIC]) >= 8
                || usableAmmo(bot, world.weaponIds[CHAINGUN_WEAPON__STATIC]) >= 40;
            bool const stayOnRoute = rotatingDetour && combatReserve && (hasGoodWeapon || bot.lastLife);
            if (!stayOnRoute)
            {
                plan.pickup = supply;
                plan.pickupSprite = item.sprite;
                goal = item.pos;
                goalSector = item.sector;
                hasGoal = true;
                opponent = nullptr;
                objective = nullptr;
            }
        }
        // A nearby pickup on the street below a bridge can strand us.
        if (!committed && objective && plan.pickup >= 0 && travel(paths, goalSector, goal) < 2800.
            && (!directPaths[objective->sector].first || directPaths[objective->sector].first->passage != Passage::Bridge))
        {
            auto const& item = world.pickups[plan.pickup];
            if ((recoveryPickup(item) && bot.health < 55) || (item.kind == PickupKind::Weapon && !hasGoodWeapon
                && item.kindIndex != TRIPBOMB_WEAPON__STATIC && item.kindIndex != HANDBOMB_WEAPON__STATIC))
                objective = nullptr;
        }
        if (objective)
        {
            goal = objective->pos;
            goalSector = objective->sector;
            plan.objective = objective->sprite;
            plan.pickup = plan.pickupSprite = -1;
            opponent = nullptr;
            hasGoal = true;
        }
    }
    bool const useDucts = !objective && !world.ducts.empty() && !escaping && !stompTarget && !approachAlly;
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
    if (leavingDanger && !objective)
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

    if (objective && objective->task == Task::Crack)
    {
        int const weapon = world.weaponIds[HANDBOMB_WEAPON__STATIC];
        if (!bot.ammo[weapon] && !bot.thrown)
        {
            double cost = Unreachable;
            for (auto const& item : world.pickups)
            {
                if (item.kind != PickupKind::Weapon || item.kindIndex != HANDBOMB_WEAPON__STATIC || !item.available
                    || distance(item.pos, objective->aim) >= 4000.) continue;
                // Weapon stay can prevent a second pickup. A stationary
                // bomb near the crack can still be set off with a bullet.
                if (bot.unsupported && plan.demolitionTarget < 0 && !pickupValue(world, bot, item, false)
                    && distance(item.pos, objective->aim) <= 1600. && distance(bot.pos, item.pos) <= 5500.)
                    plan.demolitionTarget = item.sprite;
                double const price = travel(directPaths, item.sector, item.pos);
                if (price >= cost) continue;
                goal = item.pos;
                goalSector = item.sector;
                cost = price;
            }
        }
        else if (bot.thrown || distance(bot.pos, goal) < 800.)
        {
            plan.weapon = weapon;
            plan.throwBomb = true;
            plan.look = direction(bot.pos, objective->aim);
            plan.move = normalizeAngle(plan.look + 1024);
            plan.precise = !bot.thrown;
            plan.approach = goal;
            return plan;
        }
    }
    if (objective && objective->task == Task::Shrinker && distance(bot.pos, goal) < 700.)
    {
        plan.move = plan.look = direction(bot.pos, goal);
        plan.precise = true;
        plan.approach = goal;
        plan.waitingForTransport = true;
        return plan;
    }
    if (objective && objective->gate == GateUse::AwaitTrain && distance(bot.pos, goal) < 1800.)
    {
        plan.move = plan.look = bot.angle;
        plan.waitingForTransport = plan.precise = true;
        plan.approach = bot.pos;
        coopCombat(world, bot, plan);
        return plan;
    }
    if (objective && objective->gate != GateUse::Disembark
        && (objective->gate != GateUse::RideTrain || bot.sector == objective->sector)
        && (objective->task == Task::Switch || objective->task == Task::Button
        || (objective->task == Task::Card && objective->tag > 0))
        && distance(bot.pos, goal) < 500. && distance(bot.pos, objective->aim) < 1080.)
    {
        plan.open = true;
        if (objective->gate == GateUse::WallSwitch)
            plan.panelWall = objective->sprite - MAXSPRITES;
        else if (objective->task == Task::Card)
        {
            plan.doorSector = objective->tag;
            plan.crouch = objective->aim.z - bot.pos.z >= (32 << 8);
        }
        else
        {
            plan.controlSprite = objective->sprite;
            if (objective->gate == GateUse::Ordinary) plan.weapon = clearingWeapon(world, bot);
            // A shrunken player aims from below a tall room's controls.
            // Stay near the switch until we can operate it at full size.
            plan.waitingForTransport = bot.unsupported && bot.standingClearance
                && (bot.shrunk || bot.pendingControl == objective->sprite);
        }
        if (objective->gate == GateUse::LeaveTurntable || (bot.unsupported && objective->gate == GateUse::EnterTurntable))
        {
            // Step past the tagged rim so neartag can see the switch.
            goal.x = objective->aim.x + (goal.x - objective->aim.x) / 2;
            goal.y = objective->aim.y + (goal.y - objective->aim.y) / 2;
        }
        plan.controlTag = objective->tag;
        plan.move = plan.look = direction(bot.pos, objective->aim);
        plan.precise = true;
        plan.approach = goal;
        if (bot.underwater)
        {
            plan.crouch = bot.pos.z < objective->aim.z - (18 << 8);
            plan.jump = bot.pos.z > objective->aim.z - (6 << 8);
        }
        return plan;
    }
    if (hasGoal)
    {
        DoorControl const* const control = ductExit ? nullptr : paths[goalSector].activation;
        Portal const* edge = ductExit ? ductExit : control ? directPaths[control->sector].first : paths[goalSector].first;
        auto const* call = control ? directPaths[control->sector].recessedEntry : paths[goalSector].recessedEntry;
        if (call && !ductExit && call->passage == Passage::Walk && edge && distance(bot.pos, edge->pos) < 720.)
            edge = call;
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
        // A rotating barrier can temporarily obscure an otherwise
        // reachable landing. Stay on course through the next opening.
        if (edge && edge->passage == Passage::Walk && world.rooms[edge->destination].warpLift
            && std::any_of(room.portals.begin(), room.portals.end(), [&](Portal const& neighbor) {
                return world.rooms[neighbor.destination].rotating && neighbor.rise > JumpRise;
            }))
        {
            plan.portal = edge->id;
            plan.waitingForTransport = true;
            plan.move = plan.look = direction(bot.pos, world.rooms[edge->destination].center);
            plan.jump = leavingDanger && bot.grounded && distance(bot.pos, waypoint) > ProbeDistance;
            coopCombat(world, bot, plan);
            return plan;
        }
        bool const smallPool = edge && edge->passage == Passage::Walk && edge->narrow && (bot.surfaceWater || bot.underwater);
        if (smallPool
            && distance(waypoint, world.rooms[edge->destination].center) < 128.)
            waypoint = world.rooms[edge->destination].center;
        double const range = distance(bot.pos, waypoint);
        if (objective && objective->gate == GateUse::AwaitExit && !edge && range < 512.)
        {
            plan.move = plan.look = bot.angle;
            plan.precise = plan.waitingForTransport = true;
            plan.approach = waypoint;
            if (std::any_of(bot.probes.begin(), bot.probes.end(), [](auto const& p) { return p.inProjectilePath; }))
            {
                plan.precise = false;
                plan.move = movement(world, bot, bot.angle + 512, false, -1);
            }
            coopCombat(world, bot, plan);
            return plan;
        }
        if (range > 96. || edge) desired = direction(bot.pos, waypoint);
        // A supply can be close in XY while lying on the far side of a
        // raised island or partition inside the same Build sector.
        int const pistol = world.weaponIds[PISTOL_WEAPON__STATIC];
        bool const resupply = bot.scavengeForBoss || usableAmmo(bot, pistol) < bot.maxAmmo[pistol] * 3 / 4
            || (usableAmmo(bot, world.weaponIds[SHOTGUN_WEAPON__STATIC]) < 4 && bot.health < bot.maxHealth);
        bool const localBossSupply = soloBoss && resupply && plan.pickup >= 0
            && !edge && !control && room.concave && range > 164.;
        bool const seekWeapon = supply >= 0 && supply == plan.pickup && range < 8 * ProbeDistance && distance(bot.pos, goal) < 4000. && (world.pickups[plan.pickup].kind == PickupKind::Weapon
            || world.pickups[plan.pickup].kind == PickupKind::Ammo);
        bool const blockedApproach = bot.unsupported && bot.grounded && room.concave && edge && edge->passage == Passage::Walk
            && edge->blocker < 0 && edge->rise <= bot.step
            && (seekWeapon || (objective && ((objective->task == Task::Card && !objective->tag)
                || (objective->task == Task::Switch && (distance(bot.pos, goal) < 2200.
                    || (objective->access && std::abs(int64_t(goal.z) - bot.pos.z) < LongDrop))))))
            && !clearWalk(bot, bot.pos, waypoint, true, seekWeapon && !bot.cliff);
        bool const followRoomBends = blockedApproach || localBossSupply || (range > 1100. && (objective
            || (bot.unsupported && !soloBoss && (supply >= 0 || approachAlly) && !edge && room.concave)));
        if (objective && bot.surfaceWater && room.damaging && range > 1400. && !bot.jetpack && !bot.inventory[GET_BOOTS])
            plan.jump = bot.grounded;
        // A rescue or supply run across a concave room must follow the same
        // bends, or it can repeatedly lead back through the previous exit.
        else if (followRoomBends && (!edge || edge->rise >= -LongDrop) && nextBend(bot, edge, waypoint, plan.approach, plan.turn))
        {
            plan.turn.until = world.tick + TickRate;
            plan.followBend = plan.precise = true;
            // Keep rising while rounding a corner on the way out of a pit.
            if (canEscapePit && bot.inventory[GET_JETPACK] && int64_t(bot.pos.z) - goal.z > (16 << 8))
            {
                plan.climb = 1;
                plan.toggleJetpack = !bot.jetpack;
                plan.jump = true;
            }
            plan.portal = edge ? edge->id : -1;
            plan.move = plan.look = direction(bot.pos, plan.approach);
            coopCombat(world, bot, plan);
            return plan;
        }
        if (bot.lastLife && !edge && objective && range < 4 * ProbeDistance
            && (objective->gate == GateUse::EnterTurntable || objective->gate == GateUse::CallTurntable
                || objective->gate == GateUse::LeaveTurntable))
        {
            // Brake on approach so momentum cannot carry the bot across
            // the room seam before it reaches the turntable control.
            plan.precise = true;
            plan.approach = waypoint;
        }
        if (edge)
        {
            plan.portal = edge->id;
            if (objective && objective->task == Task::Jetpack && edge->destination == goalSector)
                plan.jetpackLanding = goalSector;
            if (call && call->passage == Passage::Door && !ductExit && range < 480.)
            {
                auto const& car = world.rooms[call->destination];
                plan.open = !call->moving && !car.moving;
                if (plan.open || car.warpLift) plan.look = direction(bot.pos, call->pos);
                plan.doorSector = call->operatorSector;
                plan.panelWall = call->id;
                if (car.warpLift)
                {
                    plan.move = plan.look;
                    plan.waitingForTransport = plan.precise = true;
                    plan.approach = bot.pos;
                    plan.doorSector = call->destination;
                    plan.portal = -1;
                    return plan;
                }
            }
            if (edge->glass && distance(bot.pos, edge->seam) < 800.)
            {
                // Keep facing the pane until the kick lands. Generic movement
                // would turn to whichever opening the collision probe finds.
                plan.move = plan.look = direction(bot.pos, edge->seam);
                plan.precise = plan.open = true;
                plan.approach = bot.pos;
                return plan;
            }
            if (edge->passage == Passage::WarpLift)
            {
                // Step clear of the doorway and use the car from inside.
                plan.move = plan.look = desired;
                plan.waitingForTransport = plan.precise = true;
                plan.approach = waypoint;
                plan.open = bot.grounded && range < 320. && !edge->moving;
                plan.doorSector = bot.sector;
                plan.portal = -1;
                return plan;
            }
            if (edge->passage == Passage::Crane)
            {
                plan.waitingForTransport = true;
                plan.precise = true;
                plan.approach = waypoint;
                plan.look = plan.move = desired;
                return plan;
            }
            if (edge->passage == Passage::Leap)
            {
                plan.move = plan.look = direction(bot.pos, waypoint);
                // A moving lip may never come to rest at the launch point.
                if (range < (edge->moving ? 420. : 48.) && bot.grounded)
                {
                    plan.jump = true;
                    plan.jumpTo = edge->destination;
                    plan.approach = edge->arrival;
                    plan.move = plan.look = direction(bot.pos, edge->arrival);
                }
                else
                {
                    plan.precise = true;
                    plan.approach = waypoint;
                }
                return plan;
            }
            if (edge->passage == Passage::Bridge || edge->passage == Passage::Shrunk)
            {
                plan.precise = true;
                plan.approach = waypoint;
            }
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
                    plan.speed = world.coop && distance(bot.pos, edge->arrival) > 1024. ? 80 : LedgeJumpSpeed;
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
                if (room.lift && edge->operatorSector == bot.sector)
                {
                    // Get clear of the landing before starting the ride.
                    plan.precise = true;
                    plan.approach = room.center;
                    plan.open &= distance(bot.pos, room.center) < 280.;
                }
            }
            if (edge->passage == Passage::Walk && range < 1100.)
            {
                if (bot.scavengeForBoss && room.damaging && bot.surfaceWater && !bot.shrunk && !bot.jetpack
                    && !edge->narrow && edge->blocker < 0 && edge->rise > bot.step
                    && !world.rooms[edge->destination].damaging)
                {
                    // Before reaching a raised bank, align with the landing
                    // and jump late enough to reach the lip while rising.
                    plan.jump = range < LedgeRunUp;
                    plan.approach = waypoint;
                    plan.precise = true;
                    plan.move = plan.look = desired;
                    coopCombat(world, bot, plan);
                    return plan;
                }
                plan.jump = edge->rise > bot.step && edge->blocker < 0;
                if (bot.unsupported && !bot.shrunk && !bot.underwater && !bot.jetpack)
                {
                    // A low lintel can block entry into a tall room before
                    // the player has dropped to the lower floor.
                    if (edge->lowEntry && edge->rise < -(12 << 8)) plan.crouch = true;
                    // A step at the exact limit may still catch the player's feet.
                    if (edge->rise == bot.step && edge->blocker < 0 && bot.stuck) plan.jump = true;
                }
                if (world.coop && objective && bot.grounded && !bot.shrunk && !bot.surfaceWater && !bot.underwater
                    && range < ProbeDistance && edge->blocker < 0)
                {
                    // On an uphill slope the player can still be below the
                    // seam when their collision box reaches it.
                    if (edge->rise > 0 && int64_t(bot.pos.z) - edge->pos.z > bot.step) plan.jump = true;
                    // Several shallow risers inside the collision radius can
                    // act as one tall step. Try a jump after exhausting walks.
                    if (edge->passage == Passage::Walk && edge->rise >= 0 && bot.stuck
                        && world.tick - bot.enteredAt > 40 * TickRate) plan.jump = true;
                }
                // Crouching too early prevents stepping over a raised duct lip.
                if (!plan.jump && world.rooms[edge->destination].crawlspace && edge->rise <= (world.coop ? (4 << 8) : bot.step))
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
                if (world.bossEncounter && edge->passage == Passage::Fall && !bot.grounded
                    && int64_t(edge->pos.z) - bot.pos.z < (168 << 8))
                {
                    int const heading = ledgeSupply(world, bot, edge->arrival);
                    if (heading >= 0)
                    {
                        plan.move = plan.look = heading;
                        return plan;
                    }
                }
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
        if (canEscapePit && hasGoal && goal.z < bot.pos.z - (16 << 8)) plan.climb = 1;
        // Stay airborne while over a pit even when already level with the landing.
        if (!canEscapePit || plan.climb) plan.toggleJetpack = (plan.climb != 0) != bot.jetpack;
        if (plan.climb) plan.jump = true;
    }
    if (bot.stuck > 10 && !plan.open && !plan.climb && plan.portal < 0)
    {
        desired = normalizeAngle(desired + ((bot.stuck / 10 + slot) & 1 ? 512 : -512));
        plan.jump = true;
    }

    if (world.coop)
    {
        if (bot.underwater && hasGoal)
        {
            auto const* e = paths[goalSector].first;
            bool const surface = e && e->passage == Passage::Surface;
            int depth = e ? e->pos.z : goal.z;
            // A narrow underwater step can hide a second rise within the
            // player's collision radius. Swim above the lip on approach.
            if (bot.unsupported && e && e->passage == Passage::Walk && e->rise > bot.step)
                depth -= 16 << 8;
            plan.crouch = !surface && bot.pos.z < depth - (12 << 8);
            plan.jump = surface || bot.pos.z > depth + (12 << 8);
        }
        if (bot.unsupported && !bot.jetpack && !bot.underwater && !bot.surfaceWater && bot.grounded
            && !plan.precise && !plan.open && !plan.crouch && !plan.jump && !escaping)
            plan.jump = approachingWire(world, bot, desired, ProbeDistance / 2);
        plan.move = movement(world, bot, desired, leavingDanger,
                             plan.jetpackLanding >= 0 ? plan.jetpackLanding : plan.pool);
        if (plan.look < 0) plan.look = plan.move;
        coopCombat(world, bot, plan);
        if (soloBoss && bot.grounded && bot.stuck >= 6 && !plan.crouch && !bot.shrunk
            && plan.pickup >= 0 && world.pickups[plan.pickup].kind == PickupKind::Armor)
            plan.jump = true;
        // Avoid charging into close range while trying to line up a shot.
        // Keep full speed for jumps, rescue attempts and dangerous floors.
        if (plan.targetId >= 0 && plan.weaponKind != KNEE_WEAPON__STATIC && bot.grounded
            && !plan.jump && !escaping && !approachAlly && !bot.underwater && !bot.surfaceWater
            && std::abs(angleDifference(plan.move, plan.look)) < 384)
            plan.speed = std::min(plan.speed, 26);
        return plan;
    }

    // When leaving an attacker for a healing pickup, use a ready hitscan
    // weapon before the attacker gets close enough for ordinary defense.
    int const recoveryWeapon = bot.weapon == world.weaponIds[SHOTGUN_WEAPON__STATIC] ? SHOTGUN_WEAPON__STATIC
        : bot.weapon == world.weaponIds[CHAINGUN_WEAPON__STATIC] ? CHAINGUN_WEAPON__STATIC : -1;
    if (!ready && canFight && !defenderTarget && recoveryWeapon >= 0 && armed(bot, bot.weapon)
        && plan.pickup >= 0 && recoveryPickup(world.pickups[plan.pickup]))
    {
        double const recoveryRange = recoveryWeapon == SHOTGUN_WEAPON__STATIC ? 6200. : RecoveryDefensiveRange;
        for (auto const& threat : bot.threats)
        {
            if (!threat.visible || threat.protectedTarget || int32_t(threat.attackUntil - world.tick) <= 0) continue;
            double const range = distance(bot.pos, threat.pos);
            if (range >= recoveryRange || std::abs(angleDifference(desired, direction(bot.pos, threat.pos))) < 512) continue;
            double const cost = world.duke ? targetCost(world, bot, threat, range, true) : range;
            if (cost >= defenderCost) continue;
            defenderCost = cost;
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
    bool const seekCover = bot.seekCover && !escaping && !plan.precise && !plan.jump && !plan.open
        && plan.pool < 0 && plan.duct.sector < 0 && !ductExit && !stompTarget;
    plan.move = movement(world, bot, desired, leavingDanger, plan.pool, seekCover);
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
                           HANDSWITCH, PULLSWITCH, LIGHTSWITCH, LIGHTSWITCH2, SPACELIGHTSWITCH })
        if (s.picnum == pic || s.picnum == pic + 1) return 0;
    return -1;
}

// Work backwards from the exit to tell which forcefields and selector doors
// guard the way onward. This is only used to rank controls: the route search
// still requires a traversable opening before it will enter any sector.
std::vector<int> exitDistances(Snapshot const& world)
{
    std::vector<std::vector<int>> previous(numsectors);
    std::vector<int> hops(numsectors, INT32_MAX), queue;
    for (int status : { STAT_DEFAULT, STAT_MISC })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
            if (sprite[i].picnum == NUKEBUTTON && !sprite[i].pal && validSector(sprite[i].sectnum))
                queue.push_back(sprite[i].sectnum);
    std::vector<bool> opens(numsectors);
    for (int i = headspritestat[STAT_EFFECTOR]; i >= 0; i = nextspritestat[i])
        if (sprite[i].lotag == SE_13_EXPLOSIVE && validSector(sprite[i].sectnum)) opens[sprite[i].sectnum] = true;
    for (int n = 0; n < numsectors; ++n)
    {
        auto const& sec = sector[n];
        if (sec.lotag == -1 || sec.lotag == -2) queue.push_back(n);
        for (auto const& edge : world.rooms[n].portals)
        {
            if (edge.controlTag || edge.escapeOnly || (edge.rise > (72 << 8) && edge.passage == Passage::Walk)) continue;
            previous[edge.destination].push_back(n);
        }
        if (!opens[n] && !((sec.lotag & 255) == ST_20_CEILING_DOOR && world.rooms[n].triggerOnly)) continue;
        for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
        {
            int const m = wall[w].nextsector;
            if (!validSector(m) || (wall[w].cstat & 1)) continue;
            previous[n].push_back(m);
            previous[m].push_back(n);
        }
    }
    for (int n : queue) hops[n] = 0;
    for (size_t j = 0; j < queue.size(); ++j)
        for (int n : previous[queue[j]])
            if (hops[n] == INT32_MAX)
            {
                hops[n] = hops[queue[j]] + 1;
                queue.push_back(n);
            }
    return hops;
}

int gatePriority(Snapshot const& world, spritetype const& s, std::vector<int> const& hops, GateUse& use)
{
    if (s.picnum == DIPSWITCH2 || s.picnum == DIPSWITCH2 + 1)
    {
        for (auto const& room : world.rooms)
        {
            if (!room.turntable || room.activatorTag != s.lotag) continue;
            // A switch on the divided ring faces the platform. The
            // opposite switch is reached from a stationary landing.
            bool const on = s.picnum == DIPSWITCH2 + 1;
            bool const onRing = world.rooms[s.sectnum].ringTag == s.lotag;
            if (on && !onRing)
            {
                use = GateUse::CallTurntable;
                return 71000;
            }
            if (!on && onRing)
            {
                use = GateUse::LeaveTurntable;
                return 70000;
            }
            // Let teammates already aboard finish crossing.
            if (!on)
            {
                for (int p = 0; p < MAXPLAYERS; ++p)
                {
                    if (!(world.mask & BIT(p)) || !g_player[p].ps) continue;
                    int const n = g_player[p].ps->cursectnum;
                    if (validSector(n) && (world.rooms[n].activatorTag == s.lotag || world.rooms[n].ringTag == s.lotag)) return -1;
                }
            }
            use = GateUse::EnterTurntable;
            return 72000;
        }
    }
    // Ignore small differences in sector counts between adjacent rooms.
    constexpr int MinShortcut = 8;
    if (s.picnum >= MULTISWITCH && s.picnum <= MULTISWITCH + 3)
    {
        if (hops[s.sectnum] == INT32_MAX) return -1;
        int goal = -1;
        for (int i = headspritestat[STAT_ACTIVATOR]; i >= 0; i = nextspritestat[i])
        {
            auto const& a = sprite[i];
            if (a.picnum != ACTIVATOR || !validSector(a.sectnum) || unsigned(a.lotag - s.lotag) > 3) continue;
            if (G_CheckActivatorMotion(a.lotag)) return -1;
            if ((sector[a.sectnum].lotag & 255) != ST_20_CEILING_DOOR || hops[a.sectnum] == INT32_MAX) continue;
            if (goal < 0 || hops[a.sectnum] < hops[goal]) goal = a.sectnum;
        }
        if (goal >= 0) return (sector[goal].lotag & 0x8000) || hops[s.sectnum] <= hops[goal] + MinShortcut ? -1 : 34000;
    }
    if (switchAccessMask(s) == 0)
    {
        // A pressure plate may close the door behind a teammate without
        // resetting its switch. Trust the sliding door's current state.
        for (int i = headspritestat[STAT_ACTIVATOR]; i >= 0; i = nextspritestat[i])
        {
            auto const& door = sprite[i];
            if (door.picnum != ACTIVATOR || door.lotag != s.lotag || !validSector(door.sectnum)) continue;
            int const tag = sector[door.sectnum].lotag;
            if ((tag & 255) == ST_25_SLIDING_DOOR) return tag & 0x8000 ? -1 : 1000;
        }
        for (int i = 0; i < g_animWallCnt; ++i)
        {
            int const w = animwall[i].wallnum;
            auto const& a = wall[w];
            if (a.lotag != s.lotag || !validSector(a.nextsector) || G_GetForcefieldPicnum(w) != W_FORCEFIELD) continue;
            if (!activeForcefield(w)) return -1;
            // A field may be the only route to a card or lift even when
            // the exit is in a different, currently disconnected area.
            if (hops[a.nextsector] == INT32_MAX) return 30000;
            if (hops[a.nextsector] < hops[s.sectnum] - MinShortcut)
            {
                use = GateUse::DisableField;
                return 63000;
            }
        }
    }
    return 0;
}

// Use positions on the playable side of a control. The switch itself can
// sit on a wall or in a recess too shallow to hold a player.
void addObjectives(Snapshot& world)
{
    auto const hops = exitDistances(world);
    for (auto const& item : world.pickups)
    {
        auto& pit = world.rooms[item.sector];
        if (!item.available || item.kind != PickupKind::Inventory || item.kindIndex != GET_JETPACK
            || !pit.deepPit || pit.rotating || pit.moving) continue;
        pit.jetpackPit = true;
        world.objectives.push_back({ item.pos, item.pos, item.sector, item.sprite, 0, 0, Task::Jetpack, 58000 });
    }
    for (int n = 0; n < numsectors; ++n)
    {
        if (sector[n].lotag == -1 || sector[n].lotag == -2)
            world.objectives.push_back({ world.rooms[n].center, {}, n, -1, 0, 0, Task::Exit });
    }

    for (int i = headspritestat[STAT_STANDABLE]; i >= 0; i = nextspritestat[i])
    {
        auto const& plate = sprite[i];
        if (plate.picnum >= CRACK1 && plate.picnum <= CRACK4 && plate.hitag > 0 && validSector(plate.sectnum))
        {
            for (int j = headspritestat[STAT_EFFECTOR]; j >= 0; j = nextspritestat[j])
            {
                if (sprite[j].lotag != SE_13_EXPLOSIVE || sprite[j].hitag != plate.hitag || !validSector(sprite[j].sectnum)) continue;
                // A closed gate can disconnect the exit completely. In that case
                // a breakable wall might be the only way to reach its switch.
                if (hops[plate.sectnum] != INT32_MAX && hops[sprite[j].sectnum] >= hops[plate.sectnum]) continue;
                for (int reach : { 1536, 1152, 832 })
                {
                    vec3_t pos{ plate.x + mulscale14(reach, sintable[(plate.ang + 512) & 2047]),
                                plate.y + mulscale14(reach, sintable[plate.ang & 2047]), plate.z };
                    int16_t sec = plate.sectnum;
                    updatesector(pos.x, pos.y, &sec);
                    if (!validSector(sec)) continue;
                    pos.z = getflorzofslope(sec, pos.x, pos.y) - world.height;
                    vec3_t aim = plate.xyz;
                    aim.z -= 8 << 8;
                    if (std::abs(int64_t(aim.z) - pos.z) > (64 << 8)) continue;
                    if (!visible(pos, sec, aim, plate.sectnum)) continue;
                    int const priority = hops[sprite[j].sectnum] == INT32_MAX ? 0 : 78000;
                    world.objectives.push_back({ pos, aim, sec, i, 0, 0, Task::Crack, priority });
                    break;
                }
                break;
            }
        }
        if (plate.picnum != TOUCHPLATE || !validSector(plate.sectnum)) continue;
        bool const activated = actor[i].t_data[0] || actor[i].t_data[5];
        bool trigger = false;
        for (int j = headspritestat[STAT_ACTIVATOR]; j >= 0; j = nextspritestat[j])
        {
            if (sprite[j].picnum != ACTIVATOR || sprite[j].lotag != plate.lotag || !validSector(sprite[j].sectnum)) continue;
            auto const& door = sector[sprite[j].sectnum];
            auto const& remote = world.rooms[sprite[j].sectnum];
            // Look for a plate on a high landing that opens the next door,
            // or one which moves the exit platform into reach.
            auto const& edges = world.rooms[plate.sectnum].portals;
            bool const highLanding = (door.lotag & 255) == ST_20_CEILING_DOOR && door.ceilingz == door.floorz
                && std::any_of(edges.begin(), edges.end(), [&](Portal const& edge) {
                    return edge.rise < -JumpRise && world.rooms[edge.destination].deepPit;
                });
            bool const exitPlatform = remote.floorTravel < 0 && hops[sprite[j].sectnum] == 0;
            if (exitPlatform && remote.moving)
            {
                auto pos = plate.xyz;
                pos.z = getflorzofslope(plate.sectnum, pos.x, pos.y) - world.height;
                world.objectives.push_back({ pos, {}, plate.sectnum, i, 0, 0, Task::Trigger, 60000, GateUse::AwaitExit });
                break;
            }
            if (!activated && (highLanding || exitPlatform || (remote.ceilingTravel && hops[sprite[j].sectnum] == 0)))
            {
                world.objectives.push_back({ plate.xyz, {}, plate.sectnum, i, 0, 0, Task::Trigger, 60000,
                                             highLanding ? GateUse::Ordinary : GateUse::RaiseExit });
                break;
            }
        }
        if (activated) continue;
        for (int j = headspritestat[STAT_STANDABLE]; j >= 0 && !trigger; j = nextspritestat[j])
        {
            if (sprite[j].picnum != MASTERSWITCH || sprite[j].lotag != plate.lotag || sprite[j].yvel
                || !validSector(sprite[j].sectnum)) continue;
            for (int k = headspritesect[sprite[j].sectnum]; k >= 0; k = nextspritesect[k])
                if (sprite[k].statnum == STAT_EFFECTOR && (sprite[k].lotag == SE_2_EARTHQUAKE
                    || (sprite[k].lotag == SE_31_FLOOR_RISE_FALL && world.rooms[sprite[k].sectnum].floorTravel > 0)
                    || (sprite[k].lotag == SE_32_CEILING_RISE_FALL && world.rooms[sprite[k].sectnum].ceilingTravel < 0)))
                    trigger = true;
        }
        for (int j = headspritestat[STAT_EFFECTOR]; j >= 0 && !trigger; j = nextspritestat[j])
            if (sprite[j].lotag == SE_13_EXPLOSIVE && sprite[j].hitag == plate.lotag) trigger = true;
        if (trigger) world.objectives.push_back({ plate.xyz, {}, plate.sectnum, i, 0, 0, Task::Trigger });
    }

    for (int status : { STAT_DEFAULT, STAT_MISC, STAT_ACTOR, STAT_ZOMBIEACTOR, STAT_FX })
    {
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            if (!validSector(s.sectnum)) continue;
            if ((s.picnum == RESPAWN && !s.pal && bossTile(s.hitag))
                || (bossTile(s.picnum) && s.pal == 0 && s.extra > 0 && s.xrepeat))
            {
                world.bossEncounter = true;
                world.objectives.push_back({ s.xyz, s.xyz, s.sectnum, i, 0, 0, Task::Boss });
                continue;
            }
            if (!s.xrepeat || (s.cstat & 32768)) continue;
            bool const button = s.picnum == NUKEBUTTON && !s.pal && !actor[i].t_data[0];
            int const access = switchAccessMask(s);
            bool const puzzle = s.picnum == DIPSWITCH || s.picnum == DIPSWITCH + 1
                || s.picnum == TECHSWITCH || s.picnum == TECHSWITCH + 1 || s.picnum == ALIENSWITCH || s.picnum == ALIENSWITCH + 1;
            int priority = 0;
            GateUse gate = GateUse::Ordinary;
            if (!button)
            {
                if (status != STAT_DEFAULT || s.lotag <= 0) continue;
                if (access == 0)
                    for (auto const& car : world.rooms)
                    {
                        if (car.train < 0 || car.activatorTag != s.lotag) continue;
                        auto const& train = sprite[car.train];
                        if (train.sectnum == s.sectnum)
                            gate = GateUse::RideTrain;
                        else if (E_SpriteIsValid(train.owner))
                        {
                            // The locomotive targets the opposite terminus while at rest.
                            bool const near = distance(s.xyz, train.xyz) < 4500.;
                            bool const incoming = distance(s.xyz, sprite[train.owner].xyz) < 4500.;
                            if (car.moving && incoming) gate = GateUse::AwaitTrain;
                            else if (!car.moving && near) gate = GateUse::Disembark;
                            else if (!car.moving && incoming) gate = GateUse::CallTrain;
                        }
                        break;
                    }
                if (gate != GateUse::AwaitTrain && G_CheckActivatorMotion(s.lotag)) continue;
                if (gate == GateUse::Ordinary) priority = gatePriority(world, s, hops, gate);
                else priority = gate == GateUse::AwaitTrain ? 60000 : 18000;
                if (priority < 0) continue;
                if (puzzle)
                {
                    bool const on = s.picnum == DIPSWITCH + 1 || s.picnum == TECHSWITCH + 1 || s.picnum == ALIENSWITCH + 1;
                    if (s.hitag == 0 || s.hitag == 1)
                    {
                        if (on == (s.hitag == 1)) continue;
                    }
                    else
                    {
                        // A lone dip switch may use its hitag for sound.
                        // Operate it when it opens a passage towards the exit.
                        bool const gateClosed = std::any_of(world.rooms.begin(), world.rooms.end(), [&](Room const& room) {
                            return std::any_of(room.portals.begin(), room.portals.end(), [&](Portal const& edge) {
                                return edge.controlTag == s.lotag && hops[edge.destination] < hops[s.sectnum];
                            });
                        });
                        if (!gateClosed) continue;
                        priority = 60000;
                    }
                }
                else if (!priority && (s.picnum == LIGHTSWITCH || s.picnum == LIGHTSWITCH2 || s.picnum == SPACELIGHTSWITCH))
                {
                    bool const operates = std::any_of(world.rooms.begin(), world.rooms.end(), [&](Room const& room) {
                        return room.activatorTag == s.lotag && (room.floorTravel || room.ceilingTravel);
                    });
                    if (!operates) continue;
                    priority = 20000;
                }
                else if (!priority && access <= 0 && s.picnum != DIPSWITCH2 && s.picnum != DIPSWITCH3 && s.picnum != SLOTDOOR
                         && s.picnum != SPACEDOORSWITCH && s.picnum != HANDSWITCH && s.picnum != PULLSWITCH
                         && s.picnum != FRANKENSTINESWITCH && s.picnum != POWERSWITCH1 && s.picnum != POWERSWITCH2
                         && s.picnum != LOCKSWITCH1 && s.picnum != MULTISWITCH) continue;
            }
            vec3_t pos = s.xyz;
            int16_t sec = s.sectnum;
            for (int reach : { 512, 320, 192, -512, -320, -192 })
            {
                int const x = s.x + mulscale14(reach, sintable[(s.ang + 512) & 2047]);
                int const y = s.y + mulscale14(reach, sintable[s.ang & 2047]);
                int16_t dest = s.sectnum;
                updatesector(x, y, &dest);
                int const z = s.z - 1;
                if (!validSector(dest) || !cansee(x, y, z, dest, s.x, s.y, z, s.sectnum)) continue;
                sec = dest;
                pos = { x, y, getflorzofslope(sec, x, y) - world.height };
                break;
            }
            if (!priority && !button && access <= 0)
            {
                // Raising several steps can open a whole route at once.
                for (auto const& room : world.rooms)
                    if (room.activatorTag == s.lotag && room.floorTravel < -JumpRise)
                        priority = std::min(priority + 6000, 38000);
            }
            if (gate == GateUse::EnterTurntable && s.picnum == DIPSWITCH2 + 1 && world.rooms[sec].activatorTag != s.lotag)
                continue;
            world.guardedExit |= gate == GateUse::DisableField;
            world.objectives.push_back({ pos, s.xyz, sec, i, s.lotag, std::max(0, access),
                                         button ? Task::Button : Task::Switch, priority, gate });
        }
    }
    for (auto const& item : world.pickups)
        if (item.kind == PickupKind::AccessCard && item.available)
        {
            world.objectives.push_back({ item.pos, item.pos, item.sector, item.sprite, 0, item.kindIndex, Task::Card });
            // Wall cabinets are often too shallow to enter. Find which side
            // of the door can be reached within the pickup radius.
            auto const& shelf = sector[item.sector];
            for (int w = shelf.wallptr; w < shelf.wallptr + shelf.wallnum; ++w)
            {
                auto const& edge = wall[w];
                if (!validSector(edge.nextsector)) continue;
                int const door = sector[edge.nextsector].lotag & 0x80ff;
                bool const sliding = door == ST_25_SLIDING_DOOR;
                bool const cabinet = sliding || (door & 255) == ST_20_CEILING_DOOR;
                // Low shelves can be reached from the aisle even when a
                // blocking seam keeps the player's center outside the shelf.
                bool const lowShelf = world.coop && !shelf.lotag && int64_t(shelf.floorz) - shelf.ceilingz < world.height;
                if (!cabinet && !lowShelf && (!world.coop || shelf.lotag || !world.rooms[item.sector].portals.empty())) continue;
                auto const& b = wall[edge.point2];
                double const span = std::hypot(double(b.x)-edge.x, double(b.y)-edge.y);
                if (span < 1.) continue;
                vec3_t pos = item.pos;
                if (!cabinet)
                {
                    vec3_t aim = item.pos;
                    aim.z += world.height - (8 << 8);
                    pos.x = int((double(edge.x) + b.x) * .5 + 224. * (b.y - edge.y) / span);
                    pos.y = int((double(edge.y) + b.y) * .5 - 224. * (b.x - edge.x) / span);
                    if (!inside_p(pos.x, pos.y, edge.nextsector) || distance(pos, item.pos) > 640.) continue;
                    pos.z = getflorzofslope(edge.nextsector, pos.x, pos.y) - world.height;
                    if (visible(pos, edge.nextsector, aim, item.sector))
                        world.objectives.push_back({ pos, item.pos, edge.nextsector, item.sprite, 0, item.kindIndex, Task::Card });
                    continue;
                }
                double const offset = sliding ? 800. : 528.;
                pos.x += int(offset * (b.y-edge.y) / span);
                pos.y -= int(offset * (b.x-edge.x) / span);
                int16_t sec = item.sector;
                updatesector(pos.x, pos.y, &sec);
                if (validSector(sec) && sec != item.sector && sec != edge.nextsector)
                    world.objectives.push_back({ pos, item.pos, sec, item.sprite, edge.nextsector, item.kindIndex, Task::Card });
            }
        }

    if (!world.bossEncounter || (world.mask & (world.mask - 1))) return;
    // A pressure plate can open a supply closet. Route to the plate while
    // the door is shut, then to the ammunition once there is clearance.
    for (int i = headspritestat[STAT_STANDABLE]; i >= 0; i = nextspritestat[i])
    {
        auto const& plate = sprite[i];
        if (plate.picnum != TOUCHPLATE || !validSector(plate.sectnum)) continue;
        for (int j = headspritestat[STAT_ACTIVATOR]; j >= 0; j = nextspritestat[j])
        {
            auto const& door = sprite[j];
            if (door.picnum != ACTIVATOR || door.lotag != plate.lotag || !validSector(door.sectnum)
                || (sector[door.sectnum].lotag & 255) != ST_20_CEILING_DOOR) continue;
            auto const& sec = sector[door.sectnum];
            bool const shut = int64_t(sec.floorz) - sec.ceilingz < world.height;
            if (shut && actor[i].t_data[5] && !world.rooms[door.sectnum].moving) continue;
            for (auto const& item : world.pickups)
            {
                if (item.kind != PickupKind::Ammo || !item.available || distance(item.pos, door.xyz) >= 1600.) continue;
                world.objectives.push_back({ shut ? plate.xyz : item.pos, {}, shut ? plate.sectnum : item.sector,
                    shut ? i : item.sprite, item.kindIndex, 0, Task::Supply });
            }
        }
    }
}

bool liftTag(int tag)
{
    return (tag & 0x40ff) >= ST_16_PLATFORM_DOWN && (tag & 0x40ff) <= ST_19_ELEVATOR_UP;
}

int horizontalDoorAtPortal(int from, int wallNum, int width, vec3_t& seam, bool sliding, bool coop)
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
        bool const split = (tag & 0x80ff) == ST_22_SPLITTING_DOOR && nearWall >= 0
            && wall[nearWall].lotag > 0 && CheckDoorTile(wall[nearWall].picnum);
        if (sliding ? nearSector != a.nextsector || (tag & 0x40ff) != ST_9_SLIDING_ST_DOOR
                    : (tag & 0x80ff) != ST_23_SWINGING_DOOR
                        && !(coop && ((tag & 0x80ff) == ST_25_SLIDING_DOOR || liftTag(tag) || split
                            || (tag & 0x80ff) == ST_20_CEILING_DOOR))) continue;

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

// Floor sprites can carry a walkway across a sector whose own floor is far
// below it. Probe the projected end of each plank along the wall.
void addSpriteBridges(Snapshot& world)
{
    struct Landing { vec3_t deck, point; int sector, wallNum; };
    std::vector<Landing> ends;
    for (int n = 0; n < numsectors; ++n)
    {
        ends.clear();
        auto const& sec = sector[n];
        for (int i = headspritesect[n]; i >= 0 && ends.size() < 64; i = nextspritesect[i])
        {
            auto const& s = sprite[i];
            if (!(s.cstat & CSTAT_SPRITE_BLOCK) || (s.cstat & CSTAT_SPRITE_ALIGNMENT_MASK) != CSTAT_SPRITE_ALIGNMENT_FLOOR
                || !s.xrepeat || !s.yrepeat
                || int64_t(getflorzofslope(n, s.x, s.y)) - s.z < DangerousDrop) continue;
            for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
            {
                auto const& a = wall[w];
                if (ends.size() >= 64) break;
                if (!validSector(a.nextsector) || a.nextwall < 0 || (a.cstat & 1) || (wall[a.nextwall].cstat & 1)) continue;
                auto const& b = wall[a.point2];
                double const x = double(b.x) - a.x, y = double(b.y) - a.y;
                double const length = std::hypot(x, y);
                if (length < NarrowPortalWidth) continue;
                double const t = ((double(s.x) - a.x) * x + (double(s.y) - a.y) * y) / (length * length);
                if (t * length < 164. || (1. - t) * length < 164.) continue;
                auto const point = [&](int offset) -> vec3_t {
                    return { int(a.x + x * t + y * offset / length), int(a.y + y * t - x * offset / length), s.z - world.height };
                };
                vec3_t const deck = point(-192);
                if (!inside_p(deck.x, deck.y, n)) continue;
                int32_t cz, ch, fz, fh;
                getzrange(&deck, n, &cz, &ch, &fz, &fh, 4, CLIPMASK0);
                if (fh != (0xc000 | i) || cz > deck.z - (4 << 8)) continue;
                // A thin lip below the plank may separate it from the landing.
                for (int offset : { 24, 64, 128, 160 })
                {
                    vec3_t const landing = point(offset);
                    int16_t landingSector = a.nextsector;
                    updatesector(landing.x, landing.y, &landingSector);
                    if (!validSector(landingSector) || landingSector == n || world.rooms[landingSector].mirror
                        || std::abs(int64_t(getflorzofslope(landingSector, landing.x, landing.y)) - s.z) > (16 << 8)
                        || !visible(deck, n, landing, landingSector)) continue;
                    ends.push_back({ deck, landing, landingSector, w });
                    break;
                }
            }
        }
        // Keep a through route even if the sector under the walkway was
        // already visited on the way here. Only join continuous spans.
        for (auto const& a : ends)
        {
            world.rooms[n].portals.push_back({ a.point, a.point, a.sector, 0, a.wallNum, -1, Passage::Bridge, false, false });
            for (auto const& b : ends)
            {
                if (&a == &b) break;
                if (b.sector == a.sector || a.deck.z != b.deck.z) continue;
                double const span = distance(a.deck, b.deck);
                if (span > 8192. || !visible(a.deck, n, b.deck, n)) continue;
                int const steps = int(span / 160.) + 1;
                bool supported = true;
                for (int step = 1; step < steps; ++step)
                {
                    vec3_t pos{ a.deck.x + (b.deck.x - a.deck.x) * step / steps,
                                a.deck.y + (b.deck.y - a.deck.y) * step / steps, a.deck.z };
                    int32_t cz, ch, fz, fh;
                    getzrange(&pos, n, &cz, &ch, &fz, &fh, 4, CLIPMASK0);
                    if (fz != pos.z + world.height || cz > pos.z - (4 << 8))
                    {
                        supported = false;
                        break;
                    }
                }
                if (!supported) continue;
                world.rooms[a.sector].portals.push_back({ a.deck, b.point, b.sector, 0,
                    wall[a.wallNum].nextwall, -1, Passage::Bridge, false, false });
                world.rooms[b.sector].portals.push_back({ b.deck, a.point, a.sector, 0,
                    wall[b.wallNum].nextwall, -1, Passage::Bridge, false, false });
            }
        }
    }
}

// Build jump links between the lips of a pit, including moving platforms.
// The floor at the bottom is neither a waypoint nor a safe landing.
void addGapJumps(Snapshot& world)
{
    struct Lip { vec3_t pos; int room, wall; bool across; };
    std::vector<Lip> lips;
    for (int n = 0; n < numsectors; ++n)
    {
        bool const water = sector[n].lotag == ST_1_ABOVE_WATER;
        if (!world.rooms[n].severeHazard && !water) continue;
        auto const& pit = sector[n];
        bool rotating = false;
        for (int w = pit.wallptr, end = w + pit.wallnum; w < end; ++w)
            if (validSector(wall[w].nextsector) && world.rooms[wall[w].nextsector].rotating)
                rotating = true;
        lips.clear();
        auto const collect = [&](int below) {
            auto const& sec = sector[below];
            for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
            {
                auto const& a = wall[w];
                if (a.nextwall < 0 || !validSector(a.nextsector) || (a.cstat & 1) || (wall[a.nextwall].cstat & 1)) continue;
                auto const& room = world.rooms[a.nextsector];
                if (room.mirror || room.severeHazard || room.damaging) continue;
                auto const& b = wall[a.point2];
                double const dx = double(b.x) - a.x, dy = double(b.y) - a.y;
                double const length = std::hypot(dx, dy);
                // A curved rotating platform can be made of many short
                // seams. Aim further inside to stay clear of its rim.
                if (length < (rotating ? 128 : NarrowPortalWidth)) continue;
                int const inset = rotating ? 288 : 84;
                // Wide or angled ledges may only be close enough at one end.
                for (double t : { .5, 196. / length, 1. - 196. / length })
                {
                    if (lips.size() >= 192) return;
                    int const x = rotating ? a.x + int(dx * t + dy * inset / length) : int(a.x + dx * t + dy * inset / length);
                    int const y = rotating ? a.y + int(dy * t - dx * inset / length) : int(a.y + dy * t - dx * inset / length);
                    if (!inside_p(x, y, a.nextsector)) continue;
                    int const z = getflorzofslope(a.nextsector, x, y);
                    if (int64_t(z) - getceilzofslope(a.nextsector, x, y) < world.height
                        || int64_t(getflorzofslope(below, x, y)) - z < LongDrop) continue;
                    vec3_t pos { x, y, z - world.height };
                    int16_t dest = a.nextsector;
                    if (!rotating && (pushmove(&pos, &dest, 164, 4 << 8, 20 << 8, CLIPMASK0 & 0xffff) < 0
                        || dest != a.nextsector || pos.x != x || pos.y != y)) continue;
                    lips.push_back({ pos, a.nextsector, a.nextwall, below != n });
                    if (length < 640. || rotating) break;
                }
            }
        };
        collect(n);
        if (lips.empty()) continue;
        // A river can run along the floor of a wider canyon. A single
        // jump can clear both the water and the low ground beside it.
        if (water)
        {
            int last = -1;
            for (auto const& edge : world.rooms[n].portals)
            {
                if (edge.passage != Passage::Walk || edge.destination == last || world.rooms[edge.destination].damaging) continue;
                last = edge.destination;
                collect(last);
            }
        }
        for (auto const& a : lips)
            for (auto const& b : lips)
            {
                if (a.room == b.room || (water && a.across == b.across)) continue;
                double const d = distance(a.pos, b.pos);
                if (d > (rotating ? 2000. : 2480.) || d < 550.) continue;
                int const rise = a.pos.z - b.pos.z;
                if (rise > (72 << 8) || rise < -LongDrop) continue;
                auto& ports = world.rooms[a.room].portals;
                auto const existing = std::find_if(ports.begin(), ports.end(), [&](Portal const& p) {
                    return p.passage == Passage::Leap && p.destination == b.room;
                });
                if (existing != ports.end() && d >= distance(existing->pos, existing->arrival)) continue;
                if (!visible(a.pos, a.room, b.pos, b.room)) continue;
                Portal jump{ a.pos, b.pos, b.room, rise, a.wall, -1, Passage::Leap, rotating, false };
                if (existing == ports.end()) ports.push_back(jump);
                else *existing = jump;
            }
    }
}

// Jump to a high opening from a nearby bank or a switch-operated platform.
void addBankJumps(Snapshot& world)
{
    for (int n = 0; n < numsectors; ++n)
    {
        bool const water = sector[n].lotag == ST_1_ABOVE_WATER;
        for (auto& landing : world.rooms[n].portals)
        {
            if (landing.passage != Passage::Walk || landing.rise <= (72 << 8) || landing.narrow
                || world.rooms[landing.destination].water || world.rooms[landing.destination].moving) continue;
            auto const& a = wall[landing.id];
            auto const& b = wall[a.point2];
            // Check the approach up to the face. A one-way texture can
            // obscure the landing without blocking movement through it.
            vec3_t const face{ int(int64_t(a.x) + b.x - landing.pos.x),
                               int(int64_t(a.y) + b.y - landing.pos.y), landing.pos.z };
            if (!inside_p(face.x, face.y, n)) continue;
            auto const consider = [&](int pool) {
                for (auto const& bank : world.rooms[pool].portals)
                {
                    if (bank.passage != Passage::Walk || bank.narrow || bank.destination == landing.destination
                        || bank.destination == n || sector[bank.destination].lotag == ST_1_ABOVE_WATER) continue;
                    auto& source = world.rooms[bank.destination];
                    if (!water)
                    {
                        // A lone player cannot use a teammate as a step. Keep
                        // the high exit out of reach until the floor is raised.
                        if (!source.activatorTag || !source.floorTravel || distance(bank.pos, landing.pos) > 2400.) continue;
                        // Adjacent floors on the same switch form a staircase.
                        // Leave its individual risers to the walking routes.
                        if (std::any_of(source.portals.begin(), source.portals.end(), [&](Portal const& edge) {
                                return world.rooms[edge.destination].activatorTag == source.activatorTag;
                            })) continue;
                        int64_t const height = bank.rise - std::min<int64_t>(0, source.floorTravel);
                        if (height < (24 << 8) || height > LongDrop || landing.rise - height > JumpRise) continue;
                        landing.needsPlatform = true;
                        if (source.moving || source.floorTravel < 0 || !visible(bank.pos, bank.destination, face, n)) continue;
                        source.portals.push_back({ bank.pos, landing.pos, landing.destination, bank.pos.z - landing.pos.z,
                                                   wall[bank.id].nextwall, -1, Passage::Leap, false, false });
                        continue;
                    }
                    if (bank.rise < (24 << 8)) continue;
                    int const rise = bank.pos.z - landing.pos.z;
                    if (source.moving || source.water || source.damaging || rise < 0 || rise > (64 << 8)
                        || distance(bank.pos, landing.pos) > 1680. || !visible(bank.pos, bank.destination, face, n)) continue;
                    source.portals.push_back({ bank.pos, landing.pos, landing.destination, rise, wall[bank.id].nextwall, -1,
                                               Passage::LedgeJump, false, false });
                }
            };
            consider(n);
            if (!water) continue;
            // Adjacent water sectors can have separate dive destinations.
            int previous = -1;
            for (auto const& gap : world.rooms[n].portals)
                if (gap.passage == Passage::Walk && gap.destination != previous
                    && sector[gap.destination].lotag == ST_1_ABOVE_WATER)
                {
                    consider(gap.destination);
                    previous = gap.destination;
                }
        }
    }
}

bool clearLanding(Snapshot const& world, int from, Portal const& portal)
{
    auto const& a = wall[portal.id];
    auto const& b = wall[a.point2];
    double const width = distance({ a.x, a.y, 0 }, { b.x, b.y, 0 });
    if (width < NarrowPortalWidth) return false;
    int const dx = int((double(b.y) - a.y) * 256. / width);
    int const dy = int((double(a.x) - b.x) * 256. / width);
    for (double fraction : { .5, .25, .75 })
    {
        int const x = a.x + int((double(b.x) - a.x) * fraction) - dx;
        int const y = a.y + int((double(b.y) - a.y) * fraction) - dy;
        if (!inside_p(x, y, from)) continue;
        vec3_t pos{ x, y, getflorzofslope(from, x, y) - world.height };
        vec3_t const destination{ x + 3 * dx, y + 3 * dy, pos.z };
        int16_t end = from;
        clipmove(&pos, &end, 3 * dx * 16384, 3 * dy * 16384, 164, 4 << 8, 20 << 8, CLIPMASK0 & 0xffff);
        if (validSector(end) && (end == portal.destination || world.rooms[end].rotating)
            && !world.rooms[end].severeHazard && distance(pos, destination) < 192.) return true;
    }
    return false;
}

// A ceiling too low to crawl under can pinch off a corridor against a
// solid wall. Do not route through a gap narrower than the player.
void checkPinchedPassage(Room& room, int n)
{
    auto const& sec = sector[n];
    int const end = sec.wallptr + sec.wallnum;
    int budget = 8192;
    for (int w = sec.wallptr; w < end; ++w)
    {
        auto const& edge = wall[w];
        if (!validSector(edge.nextsector)) continue;
        auto const& other = sector[edge.nextsector];
        if (other.lotag || ((other.floorstat | other.ceilingstat) & 2)
            || int64_t(other.floorz) - other.ceilingz >= (12 << 8)) continue;
        if ((budget -= sec.wallnum) < 0) return;
        auto const& a = wall[edge.point2];
        for (int j = sec.wallptr; j < end; ++j)
        {
            auto const& b = wall[j];
            if (validSector(b.nextsector)) continue;
            auto const& c = wall[b.point2];
            double const dx = double(c.x) - b.x, dy = double(c.y) - b.y;
            double const span = dx*dx + dy*dy;
            if (span < 1.) continue;
            double const k = ((double(a.x) - b.x)*dx + (double(a.y) - b.y)*dy) / span;
            if (k <= 0. || k >= 1.) continue;
            vec2_t axis{ int(b.x + k*dx - a.x), int(b.y + k*dy - a.y) };
            if (!(axis.x || axis.y) || std::hypot(axis.x, axis.y) >= 2 * 164.
                || !inside_p(a.x + axis.x / 2, a.y + axis.y / 2, n)) continue;
            room.divider = a.xy;
            room.axis = axis;
            return;
        }
    }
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
        room.water = world.coop && sec.lotag == ST_2_UNDERWATER;
        room.mirror = sec.ceilingpicnum == MIRROR || sec.floorpicnum == MIRROR;
        room.damaging = sec.floorpicnum == FLOORSLIME || sec.floorpicnum == HURTRAIL
            || sec.floorpicnum == FLOORPLASMA || sec.floorpicnum == PURPLELAVA || sec.ceilingpicnum == PURPLELAVA;
        room.flatSlime = world.duke && sec.floorpicnum == FLOORSLIME && sec.ceilingpicnum != PURPLELAVA
            && !(sec.floorstat & 2) && sec.lotag == 0;
        room.externalOperator = (sec.lotag & 16384) != 0;
        room.lift = world.coop && liftTag(sec.lotag);
        if (world.duke)
            for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
                if (activeForcefield(w))
                {
                    room.activeForcefield = true;
                    break;
                }
        // Exposure to vacuum kills the player immediately.
        if (world.coop && (G_CheckForSpaceFloor(n) || G_CheckForSpaceCeiling(n)))
        {
            room.severeHazard = true;
            hazardRegions[n] = HazardRegion::Inside;
            continue;
        }
        if (!room.damaging || sec.wallnum <= 0 || (world.coop && sec.lotag == ST_1_ABOVE_WATER)) continue;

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
        // A flat electrified floor can have tall columns as well as a low bank.
        // Measure the drop to a usable bank, ignoring the tops of columns.
        if (world.coop && sec.floorpicnum == HURTRAIL && !(sec.floorstat & 2)
            && sec.ceilingpicnum != PURPLELAVA && int64_t(deepestFloor) - lowestNeighbor <= (20 << 8))
            room.severeHazard = false;
        room.deepPit = world.coop && room.severeHazard && sec.ceilingpicnum != PURPLELAVA;
        if (room.severeHazard) hazardRegions[n] = HazardRegion::Inside;
    }
    for (int i = headspritestat[STAT_EFFECTOR]; i >= 0; i = nextspritestat[i])
    {
        auto const& effect = sprite[i];
        if (!validSector(effect.sectnum)) continue;
        if (world.coop && effect.lotag == SE_36_PROJ_SHOOTER && actor[i].t_data[0] && sector[effect.sectnum].extra == SHRINKER)
        {
            hitdata_t hit{};
            hitscan(&effect.xyz, effect.sectnum, sintable[(effect.ang + 512) & 2047], sintable[effect.ang & 2047], 0, &hit, CLIPMASK1 & 0xffff);
            if (validSector(hit.sect))
            {
                vec3_t pos{ hit.x - mulscale14(512, sintable[(effect.ang + 512) & 2047]), hit.y - mulscale14(512, sintable[effect.ang & 2047]), effect.z };
                int16_t sec = hit.sect;
                updatesector(pos.x, pos.y, &sec);
                if (validSector(sec) && sector[sec].floorz - sector[sec].ceilingz >= world.height)
                    world.objectives.push_back({ pos, effect.xyz, sec, i, 0, 0, Task::Shrinker });
            }
            for (int reach : { 1280, 1536, 2048 })
            {
                vec3_t pos = { effect.x + mulscale14(reach, sintable[(effect.ang + 512) & 2047]),
                               effect.y + mulscale14(reach, sintable[effect.ang & 2047]), effect.z };
                int16_t sec = effect.sectnum;
                updatesector(pos.x, pos.y, &sec);
                if (!validSector(sec) || sector[sec].floorz - sector[sec].ceilingz < world.height) continue;
                world.objectives.push_back({ pos, effect.xyz, sec, i, 0, 0, Task::Shrinker });
                break;
            }
        }
        if (effect.lotag == SE_25_PISTON && actor[i].t_data[4])
        {
            world.rooms[effect.sectnum].deepPit = false;
            world.rooms[effect.sectnum].flatSlime = false;
            world.rooms[effect.sectnum].severeHazard = true;
            hazardRegions[effect.sectnum] = HazardRegion::Inside;
        }
        auto& effectRoom = world.rooms[effect.sectnum];
        auto const& effectSector = sector[effect.sectnum];
        if (world.coop && effect.lotag == SE_30_TWO_WAY_TRAIN)
        {
            effectRoom.train = i;
            effectRoom.moving = actor[i].t_data[4] != 0;
        }
        if (effect.lotag == SE_0_ROTATING_SECTOR) effectRoom.rotating = true;
        if (world.duke && effect.lotag == SE_0_ROTATING_SECTOR && effectSector.lotag == ST_30_ROTATE_RISE_BRIDGE
            && int64_t(effectSector.floorz) - effectSector.ceilingz < (18 << 8))
        {
            // A solid rotating panel is controlled by player use but is
            // never a room that a player can safely stand inside.
            effectRoom.rotatingPanel = i;
            effectRoom.severeHazard = true;
            hazardRegions[effect.sectnum] = HazardRegion::Inside;
        }
        if ((world.duke && effect.lotag == SE_11_SWINGING_DOOR) || (world.coop && effect.lotag == SE_15_SLIDING_DOOR))
        {
            auto const& sec = sector[effect.sectnum];
            world.rooms[effect.sectnum].moving = actor[i].t_data[4] != 0;
            if ((sec.lotag & 0x80ff) == ST_23_SWINGING_DOOR || (sec.lotag & 0x80ff) == ST_25_SLIDING_DOOR)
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
            else
            {
                room.floorTravel = int64_t(target) - sec.floorz;
                if (world.coop && data[0] == 1) room.moving = true;
            }
        }
    }
    // A lift can stop behind a landing narrower than the player's radius.
    // Probe the approach as well as the actual entrance, as for moving leaves.
    for (int n = 0; n < numsectors; ++n)
        if (world.rooms[n].lift || (world.coop && ((sector[n].lotag & 255) == ST_20_CEILING_DOOR
            || (sector[n].lotag & 255) == ST_22_SPLITTING_DOOR)))
            for (int w = sector[n].wallptr, end = w + sector[n].wallnum; w < end; ++w)
                if (validSector(wall[w].nextsector)) besideSwingDoor[wall[w].nextsector] = true;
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
                if (world.duke && ((tag & 0xff) == ST_20_CEILING_DOOR || (tag & 0xff) == ST_23_SWINGING_DOOR
                    || (world.coop && ((tag & 0xff) == ST_25_SLIDING_DOOR || (tag & 0xff) == ST_22_SPLITTING_DOOR)))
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
        if (world.coop && (sec.lotag & 0xff) == ST_22_SPLITTING_DOOR) continue;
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
            bool const glass = world.coop && (a.cstat & 17) == 17 && a.overpicnum == GLASS;
            if ((a.cstat & 1) && !useWall && !glass) continue;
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
            if (world.coop && (tag & 0x80ff) == ST_27_STRETCH_BRIDGE && opening <= 0 && width > 512)
            {
                room.divider = { mx, my };
                room.axis = { b.x - a.x, b.y - a.y };
            }
            vec3_t seam{ mx, my, fromFz - world.height };
            // A sliding door can keep full vertical clearance even when its
            // wall leaves close the route. Trust the same collision probe.
            bool const sliding = world.duke && (tag & 0x40ff) == ST_9_SLIDING_ST_DOOR && !next.externalOperator;
            bool const nearSwing = oper < 0 && width <= (world.coop ? 3072 : 1536) && swingDoorNeighborhood[a.nextsector];
            // A tagged water sector hides a closed swinging leaf from neartag.
            // Avoid a shortcut through a remote-controlled gate overlapping the seam.
            if (room.water && next.water && nearSwing)
            {
                bool closed = false;
                for (int j = sector[a.nextsector].wallptr, end = j + sector[a.nextsector].wallnum; j < end; ++j)
                {
                    int const leaf = wall[j].nextsector;
                    if (!validSector(leaf) || (sector[leaf].lotag & 0x80ff) != ST_23_SWINGING_DOOR
                        || !world.rooms[leaf].externalOperator) continue;
                    auto const& finish = wall[wall[j].point2];
                    if (wall[j].x == a.x && wall[j].y == a.y && finish.x == b.x && finish.y == b.y) closed = true;
                }
                if (closed) continue;
            }
            bool const horizontalBlocked = !obstructed && width >= NarrowPortalWidth && (sliding || nearSwing)
                && (oper = horizontalDoorAtPortal(n, w, width, seam, sliding, world.coop)) >= 0;
            int const horizontalLock = horizontalBlocked && (sector[oper].lotag & 16384) ? world.rooms[oper].lockTag : 0;
            bool const horizontalDoor = horizontalBlocked && (!world.rooms[oper].externalOperator || horizontalLock
                || (world.coop && (sector[oper].lotag & 0x40ff) == ST_22_SPLITTING_DOOR));
            if (world.coop && horizontalBlocked && !horizontalDoor && (sector[oper].lotag & 0x80ff) == ST_23_SWINGING_DOOR)
            {
                // A tagged face operates the swing door directly. Untagged
                // leaves controlled remotely stay closed until activated.
                bool local = false;
                for (int j = sector[oper].wallptr, end = j + sector[oper].wallnum; j < end; ++j)
                {
                    int const face = wall[j].nextwall;
                    if (face >= 0 && wall[face].lotag > 0 && CheckDoorTile(wall[face].picnum)) local = true;
                }
                if (!local) continue;
            }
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
                    // A door tile on the outside can directly fire this
                    // activator even if the inside wall has no tag.
                    if (world.coop && a.nextwall >= 0 && wall[a.nextwall].lotag == candidate
                        && CheckDoorTile(wall[a.nextwall].picnum)) oper = n;
                    else controlTag = candidate;
                    fromFz = int32_t(fromFloor);
                    toFz = int32_t(toFloor);
                    fromCz = int32_t(fromCeil);
                    toCz = int32_t(toCeil);
                    break;
                }
            }
            // A platform must be called from either landing, even when the
            // shaft is open and the distant floor would look like a drop.
            bool const lift = oper >= 0 && world.rooms[oper].lift && std::abs(int64_t(fromFz) - toFz) > (16 << 8);
            bool const subway = world.coop && (tag & 0x80ff) == ST_25_SLIDING_DOOR && (!next.externalOperator || toLock);
            // Tagged walls operate a split door from outside. Keep its reverse
            // seam in the graph too, including a separate access interlock.
            bool const split = world.coop && obstructed && ((useWall && (tag & 0xff) == ST_22_SPLITTING_DOOR)
                || ((sec.lotag & 0xff) == ST_22_SPLITTING_DOOR && a.nextwall >= 0
                    && wall[a.nextwall].lotag > 0 && CheckDoorTile(wall[a.nextwall].picnum)));
            // A remotely operated leaf keeps full vertical clearance even
            // when shut. Route to its switch until it opens.
            if (world.coop && (tag & 0x80ff) == ST_25_SLIDING_DOOR && next.externalOperator) continue;
            if (subway) oper = a.nextsector;
            if (subway || split) controlTag = toLock ? toLock : fromLock;
            bool const door = glass || horizontalDoor || lift || subway || split || (obstructed && (useWall || oper >= 0 || controlTag > 0));
            if (world.coop && !(room.water && next.water) && !door && opening < (38 << 8) && fromFz - toFz > (16 << 8) && fromFz - toFz <= JumpRise) continue;
            bool const tiny = opening < (30 << 8) && !door;
            if (glass && (opening < (30 << 8) || fromFz - toFz > JumpRise)) continue;
            if (tiny && (!world.coop || opening < (12 << 8))) continue;
            bool const narrow = width < NarrowPortalWidth;
            // Normal directed to the neighbor. Move beyond the seam before choosing a new goal.
            vec3_t point{ seam.x, seam.y, toFz - world.height };
            bool const slopeCrossing = world.coop && !door && narrow && width >= 256 && !sec.lotag && !tag
                && ((sec.floorstat | sector[a.nextsector].floorstat) & 2) && fromFz == toFz
                && probeNarrowPortal(n, w, width, world.height, point);
            // The edge of a circular platform may consist of several
            // short seams. Once the floor aligns, test actual clearance.
            bool const levelPlatform = world.coop && opening >= world.height && fromFz == toFz && !door
                && next.activatorTag && !next.moving;
            // Keep a curved elevator entrance connected both while
            // the shaft is empty and when a low sill leads into the car.
            bool const warpDoor = world.coop && (tag == ST_15_WARP_ELEVATOR || sec.lotag == ST_15_WARP_ELEVATOR)
                && (door || (opening >= world.height && std::abs(int64_t(fromFz) - toFz) <= (20 << 8)));
            bool const escapeOnly = !room.water && narrow && !slopeCrossing && !levelPlatform && !warpDoor
                && (fromFz != toFz || fromCz != toCz);
            if (escapeOnly)
            {
                if (door || (!room.damaging && !room.hazardRim) || next.damaging || next.severeHazard || width < 256
                    || !probeNarrowPortal(n, w, width, world.height, point)) continue;
            }
            else if (!slopeCrossing)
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
                                    tiny ? Passage::Shrunk : door ? Passage::Door : Passage::Walk, moving, narrow, escapeOnly, controlTag });
            room.portals.back().seam = seam;
            room.portals.back().glass = glass;
            room.portals.back().lowEntry = opening <= world.height + (4 << 8);
            // A switch can lower a blocking wall sprite into the floor.
            // Compare the panel to the opening, including its current height.
            if (world.coop && !door && next.activatorTag && next.floorTravel > 0)
                for (int i = headspritesect[a.nextsector]; i >= 0; i = nextspritesect[i])
                {
                    auto const& panel = sprite[i];
                    if (!(panel.cstat & CSTAT_SPRITE_BLOCK)
                        || (panel.cstat & CSTAT_SPRITE_ALIGNMENT_MASK) != CSTAT_SPRITE_ALIGNMENT_WALL
                        || panel.lotag == next.activatorTag || distance(point, panel.xyz) > 256.) continue;
                    int32_t height;
                    int const base = panel.z + spriteheightofs(i, &height, 1);
                    if (base > seam.z && base - height < fromFz - (20 << 8))
                        room.portals.back().controlTag = controlTag = next.activatorTag;
                }
            if (controlTag && std::find(controlTags.begin(), controlTags.end(), controlTag) == controlTags.end())
                controlTags.push_back(controlTag);
            if (controlTag && (controlTag == fromLock || controlTag == toLock || controlTag == horizontalLock)
                && std::find(unlockTags.begin(), unlockTags.end(), controlTag) == unlockTags.end())
                unlockTags.push_back(controlTag);
        }
        room.concave = clockwise && counterclockwise;
        if (world.coop && room.concave && !room.divided() && !sec.lotag)
            checkPinchedPassage(room, n);

        int const count = std::max(1, int(sec.wallnum));
        room.center = { int(x / count), int(y / count), sec.floorz - world.height };
        if (world.duke && (!sec.lotag || (world.coop && sec.lotag == 32767))
            && !room.moving && !room.damaging && !room.severeHazard)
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

    if (world.coop)
    {
        // Opposed leaves of a turntable divide the surrounding ring.
        // Routes may cross the turntable through its own open sectors.
        for (int n = 0; n < numsectors; ++n)
        {
            auto& room = world.rooms[n];
            if (!room.concave || sector[n].lotag == ST_30_ROTATE_RISE_BRIDGE) continue;
            auto const& sec = sector[n];
            int panel = -1;
            for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
            {
                int const m = wall[w].nextsector;
                if (!validSector(m) || world.rooms[m].rotatingPanel < 0 || !world.rooms[m].activatorTag) continue;
                if (panel >= 0 && panel != m && world.rooms[panel].activatorTag == world.rooms[m].activatorTag)
                {
                    auto const a = world.rooms[panel].center;
                    auto const b = world.rooms[m].center;
                    // Paired doors can share a switch without dividing the
                    // room along their axis. Only opposed leaves on a common
                    // pivot behave like a turntable.
                    auto const& first = sprite[world.rooms[panel].rotatingPanel];
                    auto const& second = sprite[world.rooms[m].rotatingPanel];
                    if (!E_SpriteIsValid(first.owner) || first.owner != second.owner) continue;
                    auto const& pivot = sprite[first.owner];
                    if ((double(a.x) - pivot.x) * (double(b.x) - pivot.x)
                        + (double(a.y) - pivot.y) * (double(b.y) - pivot.y) >= 0.)
                    {
                        room.doubleDoor = true;
                        break;
                    }
                    world.rooms[panel].turntable = world.rooms[m].turntable = true;
                    room.ringTag = world.rooms[m].activatorTag;
                    room.divider = a.xy;
                    room.axis = { b.x - a.x, b.y - a.y };
                    break;
                }
                panel = m;
            }
        }
        for (int n = 0; n < numsectors; ++n)
        {
            auto& portals = world.rooms[n].portals;
            portals.erase(std::remove_if(portals.begin(), portals.end(), [&](Portal const& portal) {
                return portal.passage == Passage::Walk && world.rooms[portal.destination].doubleDoor
                    && portal.id >= 0 && portal.id < numwalls && !clearLanding(world, n, portal);
            }), portals.end());
        }
        addSpriteBridges(world);
        addBankJumps(world);
        addGapJumps(world);
        // A crane collects a grounded player anywhere in the pole sector,
        // then returns to its original position before setting them down.
        for (int i = headspritestat[STAT_STANDABLE]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            if (s.picnum < CRANE || s.picnum > CRANE + 3) continue;
            int const pickup = actor[i].t_data[1], index = actor[i].t_data[4];
            if (!validSector(pickup) || unsigned(index) >= MAXANIMPOINTS - 2) continue;
            auto const& dest = g_origins[index];
            auto const& src = g_origins[index + 1];
            if (!inside_p(src.x, src.y, pickup)) continue;
            int16_t end = s.sectnum;
            updatesector(dest.x, dest.y, &end);
            if (!validSector(end) || end == pickup) continue;
            vec3_t const entry{ src.x, src.y, sector[pickup].floorz - world.height };
            vec3_t const exit{ dest.x, dest.y, sector[end].floorz - world.height };
            world.rooms[pickup].portals.push_back({ entry, exit, end, 0, MAXWALLS + i, -1, Passage::Crane, false, false });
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

    if (world.coop)
    {
        // A switch can be painted directly on a wall. Only approach
        // controls linked to a passage that is currently closed.
        for (int n = 0; n < numsectors && !controlTags.empty(); ++n)
        {
            auto const& sec = sector[n];
            for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
            {
                auto const& a = wall[w];
                if (a.lotag <= 0 || (a.picnum != DIPSWITCH2 && a.picnum != DIPSWITCH3 && a.picnum != HANDSWITCH)
                    || std::find(controlTags.begin(), controlTags.end(), a.lotag) == controlTags.end()
                    || G_CheckActivatorMotion(a.lotag)) continue;
                auto const& b = wall[a.point2];
                vec3_t aim{ int((int64_t(a.x) + b.x) / 2), int((int64_t(a.y) + b.y) / 2), sec.floorz - world.height };
                double const width = std::hypot(double(a.x) - b.x, double(a.y) - b.y);
                if (width < 1.) continue;
                vec3_t pos{ aim.x + int((double(a.y) - b.y) * 256 / width),
                            aim.y + int((double(b.x) - a.x) * 256 / width), aim.z };
                if (inside_p(pos.x, pos.y, n))
                    world.objectives.push_back({ pos, aim, n, MAXSPRITES + w, a.lotag, 0,
                                                 Task::Switch, 30000, GateUse::WallSwitch });
            }
        }
        // Warp elevators have separate cars in disconnected sectors. The
        // engine pairs effectors by channel and consecutive landing numbers.
        std::vector<int> lifts;
        for (int i = headspritestat[STAT_EFFECTOR]; i >= 0; i = nextspritestat[i])
        {
            auto const& src = sprite[i];
            if (src.lotag != SE_17_WARP_ELEVATOR || !validSector(src.sectnum)
                || sector[src.sectnum].lotag != ST_15_WARP_ELEVATOR) continue;
            auto& car = world.rooms[src.sectnum];
            car.warpLift = true;
            car.moving = actor[i].t_data[0] != 0;
            for (int j : lifts)
            {
                auto const& dst = sprite[j];
                if (dst.hitag != src.hitag || std::abs(sector[src.sectnum].hitag - sector[dst.sectnum].hitag) != 1) continue;
                auto& other = world.rooms[dst.sectnum];
                car.portals.push_back({car.center, other.center, dst.sectnum, 0, MAXWALLS + i, -1,
                                       Passage::WarpLift, car.moving, false});
                other.portals.push_back({other.center, car.center, src.sectnum, 0, MAXWALLS + j, -1,
                                         Passage::WarpLift, other.moving, false});
            }
            lifts.push_back(i);
        }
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
        world.rooms[dst.sectnum].fallArrival = true;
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
            int x = int((int64_t(a.x) + b.x) / 2), y = int((int64_t(a.y) + b.y) / 2);
            // A thin sill can be split into several seams. Line up with
            // the actual opening just behind the lip.
            int openingSector = -1;
            if (world.coop)
                for (auto const& opening : duct.portals)
                {
                    if (opening.destination == exit.destination || opening.rise || opening.narrow
                        || !world.rooms[opening.destination].crawlspace || opening.passage != Passage::Walk) continue;
                    auto const& seam = opening.seam;
                    double const depth = dx * (x - seam.x) + dy * (y - seam.y);
                    if (depth < 0. || depth > 164. || distance(seam, { x, y, 0 }) > width) continue;
                    openingSector = opening.destination;
                    x = int(seam.x + dx * depth);
                    y = int(seam.y + dy * depth);
                    break;
                }
            // Stand back far enough to aim up at the grate, and run straight
            // into the opening as the jump reaches its apex.
            int const runUp = world.coop && exit.rise < -(80 << 8) ? 840 : LedgeRunUp;
            vec3_t launch{ x + int(dx * runUp), y + int(dy * runUp), 0 };
            int16_t source = exit.destination;
            updatesector(launch.x, launch.y, &source);
            bool const direct = source == exit.destination;
            if (!validSector(source) || source == n || (direct && openingSector < 0)) continue;
            auto& platform = world.rooms[source];
            if (platform.damaging || platform.severeHazard || platform.moving || platform.mirror
                || platform.crawlspace || sector[source].lotag) continue;
            int const floor = getflorzofslope(source, launch.x, launch.y);
            int const rise = floor - getflorzofslope(n, x, y);
            // The eye rises about 104 units. Allow a 20-unit step and some
            // margin for the short window in which the player clears the lip.
            if (rise <= 0 || rise > (80 << 8) || (!direct && rise >= -exit.rise)
                || floor - getceilzofslope(source, launch.x, launch.y) < rise + (28 << 8))
                continue;
            launch.z = floor - world.height;
            vec3_t const face{ x + int(dx * 16), y + int(dy * 16), floor - rise - (16 << 8) };
            if (!inside_p(face.x, face.y, exit.destination) || !visible(launch, source, face, exit.destination)) continue;
            vec3_t const landing{ x - int(dx * 256), y - int(dy * 256), face.z };
            int16_t end = n;
            updatesector(landing.x, landing.y, &end);
            if (!validSector(end) || (end != n && !direct)) continue;
            int blocker = exit.blocker;
            if (direct)
            {
                // A short vent may be only a sill between two rooms.
                // Aim through it from the takeoff point to find a recessed grate.
                if (end == source || world.rooms[end].severeHazard || world.rooms[end].damaging
                    || !visible(face, exit.destination, landing, end)) continue;
                hitdata_t hit{};
                hitscan(&launch, source, x - launch.x, y - launch.y, face.z - launch.z, &hit, CLIPMASK1);
                if (breakableBlocker(hit.sprite) && distance(launch, sprite[hit.sprite].xyz) <= runUp + 512.)
                    blocker = hit.sprite;
            }
            platform.portals.push_back({ launch, landing, n, rise, a.nextwall, -1, Passage::LedgeJump,
                                         false, false, false, 0, blocker });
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

// Copy the active room only. The worker must not query live Build geometry.
void observeBends(BotState& bot, bool repeatedCrossing)
{
    auto const& sec = sector[bot.sector];
    if (sec.wallnum > 160) return;
    for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
    {
        auto const& a = wall[w];
        auto const& b = wall[a.point2];
        auto const& c = wall[b.point2];
        bool blocking = !validSector(a.nextsector) || (a.cstat & 1);
        if (!blocking)
        {
            int const mx = int((int64_t(a.x) + b.x) / 2), my = int((int64_t(a.y) + b.y) / 2);
            int64_t const drop = int64_t(getflorzofslope(a.nextsector, mx, my)) - getflorzofslope(bot.sector, mx, my);
            auto const& adjacent = sector[a.nextsector];
            blocking = drop < -JumpRise || drop > LongDrop
                || (repeatedCrossing && drop < -bot.step && !(sec.floorstat & 2) && (adjacent.floorstat & 2));
            if (drop > LongDrop) bot.cliff = true;
        }
        bot.outline.push_back({ {a.x,a.y,0}, {b.x,b.y,0}, w, blocking });
        // Only inward corners require a turn. Inset from both adjoining walls.
        double const x = double(b.x) - a.x, y = double(b.y) - a.y;
        double const u = double(c.x) - b.x, v = double(c.y) - b.y;
        if (x*v >= y*u || bot.bends.size() >= 48) continue;
        double const first = std::hypot(x,y), second = std::hypot(u,v);
        double scale = first * second + x*u + y*v;
        if (scale < first * second * .1)
        {
            // At a sharp point on the edge of a pit the two offset lines
            // intersect well outside the sector. Round the tip instead.
            if (!blocking || !validSector(a.nextsector) || !bot.cliff) continue;
            scale = std::hypot(y*second + v*first, x*second + u*first);
            if (scale < 1.) continue;
        }
        for (int inset : { 264, 196 })
        {
            int const px = int(b.x - inset * (y*second + v*first) / scale);
            int const py = int(b.y + inset * (x*second + u*first) / scale);
            if (!inside_p(px, py, bot.sector))
            {
                int16_t sec = bot.sector;
                updatesector(px, py, &sec);
                if (!validSector(sec) || sector[sec].lotag != 0
                    || sector[sec].floorpicnum != sector[bot.sector].floorpicnum
                    || sector[sec].floorz != sector[bot.sector].floorz) continue;
            }
            bot.bends.push_back({px, py, bot.pos.z});
            break;
        }
    }
}

// The sector graph can still show a passage across a rotating ring when
// its divider blocks the landing. Test several player-width approaches.
bool blockedTurntableLanding(Snapshot const& world, int from)
{
    bool hasLanding = false;
    for (auto const& portal : world.rooms[from].portals)
    {
        if (!world.rooms[portal.destination].ringTag || portal.id < 0 || portal.id >= numwalls) continue;
        hasLanding = true;
        if (clearLanding(world, from, portal)) return false;
    }
    return hasLanding;
}

bool tookGunfire(int victim)
{
    auto const& hit = actor[victim];
    if (hit.picnum != SHOTSPARK1) return false;
    if (rules::coop()) return true;

    // Falls and damaging floors can leave the previous shooter's ID on
    // the victim. Check that the player is still firing a hitscan weapon.
    if (!E_SpriteIsValid(hit.owner) || sprite[hit.owner].picnum != APLAYER) return false;
    auto const* shooter = g_player[P_Get(hit.owner)].ps;
    if (!shooter || shooter->i != hit.owner || !shooter->kickback_pic) return false;
    return shooter->curr_weapon == PISTOL_WEAPON || shooter->curr_weapon == SHOTGUN_WEAPON
        || shooter->curr_weapon == CHAINGUN_WEAPON;
}

void observeCover(BotState& bot, vec3_t const& source, int sectorNum)
{
    bot.seekCover = true;
    for (auto& probe : bot.probes)
        probe.cover = validSector(probe.sector) && !probe.deepDrop && !visible(source, sectorNum, probe.pos, probe.sector);
}

void observeProjectiles(BotState& bot, int slot)
{
    for (int i = headspritestat[STAT_PROJECTILE]; i >= 0; i = nextspritestat[i])
    {
        auto const& shot = sprite[i];
        if (bot.unsupported && !bot.scavengeForBoss && shot.picnum != RPG) continue;
        if (shot.xvel <= 0 || !validSector(shot.sectnum)) continue;
        // A co-op route may deliberately pass through a shrink ray.
        if (shot.picnum != FIRELASER && shot.picnum != RPG && shot.picnum != FREEZEBLAST
            && (shot.picnum != SHRINKSPARK || rules::coop())) continue;
        if (unsigned(shot.owner) < MAXSPRITES && sprite[shot.owner].picnum == APLAYER)
        {
            if (!rules::damageAllowed(slot, P_Get(shot.owner))) continue;
            if (shot.owner == bot.sprite && !(shot.picnum == FREEZEBLAST && g_freezerSelfDamage)) continue;
        }
        double const dx = sintable[(shot.ang + 512) & 2047] / 16384.;
        double const dy = sintable[shot.ang & 2047] / 16384.;
        auto const along = [&](vec3_t const& pos) { return (double(pos.x) - shot.x) * dx + (double(pos.y) - shot.y) * dy; };
        auto const sideways = [&](vec3_t const& pos) { return std::abs((double(pos.x) - shot.x) * dy - (double(pos.y) - shot.y) * dx); };
        double const remaining = along(bot.pos);
        if (remaining <= 0. || remaining > 4000. || sideways(bot.pos) > 400.
            || std::abs(double(bot.pos.z) - shot.z - remaining * shot.zvel / shot.xvel) > (48 << 8)
            || !visible(bot.pos, bot.sector, shot.xyz, shot.sectnum)) continue;
        // Leave the flight path of an actual approaching shot,
        // including when the enemy already moved behind cover.
        for (auto& probe : bot.probes)
            if (validSector(probe.sector) && along(probe.pos) > 0. && sideways(probe.pos) < 280.)
                probe.inProjectilePath = true;
    }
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
    bot.thrown = p.hbomb_on != 0;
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
    bot.exiting = world.coop && (p.timebeforeexit || p.fist_incs);
    auto const& state = slotStates[slot];
    if (world.rooms[bot.sector].train >= 0 && world.rooms[bot.sector].moving)
    {
        auto& current = slotStates[slot];
        current.lastTrain = world.rooms[bot.sector].activatorTag;
        current.trainAccess = bot.accessMask;
        current.trainTick = world.tick;
    }
    if (world.tick - state.trainTick < 45 * TickRate && state.trainAccess == bot.accessMask)
        bot.lastTrain = state.lastTrain;
    auto const& turn = state.plan.turn;
    if (bot.sector != turn.sector && validSector(turn.sector) && !world.rooms[turn.sector].divided()
        && int32_t(turn.until - world.tick) > 0
        && p.on_ground && world.coop && sector[bot.sector].floorz == sector[turn.sector].floorz
        && distance(bot.pos, turn.first) < 2 * ProbeDistance && distance(bot.pos, turn.second) > 84.)
        bot.turn = turn;
    bot.cautious = state.cautious;
    bot.firstLife = state.firstLife;
    bot.engagedTarget = state.plan.targetId;
    bot.enteredFrom = state.enteredFrom;
    bot.enteredAt = state.enteredAt;
    bool const underFire = int32_t(state.hitscanFireUntil - world.tick) > 0;
    for (auto const& failed : state.failedObjectives)
        if (int32_t(failed.second - world.tick) > 0) bot.avoidObjectives.push_back(failed.first);
    auto const& duct = state.plan.duct;
    if (validSector(duct.sector) && world.rooms[duct.sector].crawlspace && state.enteredFrom != duct.sector
        && world.tick - state.plan.tick <= PlanLifetime && (world.rooms[bot.sector].crawlspace || int32_t(duct.until - world.tick) > 0))
        bot.duct = duct;
    if (world.duke && validSector(state.plan.patrol) && state.plan.tick / (3 * TickRate) == world.tick / (3 * TickRate))
        bot.patrol = state.plan.patrol;
    bot.grounded = p.on_ground && !p.jumping_counter && !p.jumping_toggle;
    bot.standingClearance = int64_t(p.truefz) - p.truecz >= world.height;
    bool const justUsedControl = state.plan.controlSprite == state.lastUsedControl
        && world.tick - state.usedDoorAt < TickRate / 2;
    if (state.plan.waitingForTransport && state.plan.controlSprite >= 0 && !justUsedControl
        && world.tick - state.plan.tick <= PlanLifetime) bot.pendingControl = state.plan.controlSprite;
    if (state.plan.jumpTo >= 0 && state.plan.jumpTo != bot.sector && !p.on_ground
        && !(distance(bot.pos, state.plan.approach) < 164. && inside_p(state.plan.approach.x, state.plan.approach.y, bot.sector))
        && world.tick - state.plan.tick <= PlanLifetime)
    {
        bot.jumpTo = state.plan.jumpTo;
        bot.jumpSpeed = state.plan.speed;
        bot.landing = state.plan.approach;
    }
    if (state.plan.pool == bot.sector && world.rooms[bot.sector].flatSlime && !world.rooms[bot.sector].moving
        && world.tick - state.enteredAt < 2 * TickRate && world.tick - state.plan.tick <= PlanLifetime)
        bot.shore = state.plan.shore;
    if (world.coop && world.rooms[bot.sector].concave && !bot.underwater && (!bot.jetpack || world.rooms[bot.sector].deepPit))
        observeBends(bot, state.immediateReturns >= 4);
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
        if (world.duke && !world.coop)
        {
            if (underFire && id == state.hitscanAttacker) return state.hitscanFireUntil;
        }
        else if (bot.health >= bot.maxHealth) return 0;
        if (id == pendingAttacker || firingAtBot) return world.tick + TickRate / 2;
        if (state.plan.targetId == id) return state.plan.recoveryFireUntil;
        return 0;
    };
    bool const canStomp = DUKE && sprite[p.i].yrepeat > StompRepeatThreshold && !bot.shielded;
    bot.unsupported = world.coop && !(world.mask & ~BIT(slot));
    if (bot.unsupported && sector[bot.sector].lotag == ST_30_ROTATE_RISE_BRIDGE && (sector[bot.sector].floorstat & 64))
    {
        int const i = sector[bot.sector].hitag;
        bot.riding = E_SpriteIsValid(i) && sprite[i].sectnum == bot.sector && sprite[i].lotag == SE_0_ROTATING_SECTOR
            && actor[i].tempang > 0 && actor[i].tempang < 256;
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
            if (int32_t(slotStates[enemy].activeUntil - world.tick) > 0 && !rules::downed(enemy))
                bot.unsupported = false;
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
        bool const protectedTarget = rules::spawnProtected(enemy);
        bot.threats.push_back({ aim, velocity(other), other.i, other.cursectnum, sprite[other.i].extra,
                                seen, protectedTarget, attackUntil(other.i, firingAtBot), stompable });
        if (underFire && other.i == state.hitscanAttacker && seen && !bot.shielded && !protectedTarget)
            observeCover(bot, other.pos, other.cursectnum);
    }
    if (rules::coop())
    {
        bot.lastLife = bot.unsupported && rules::lives(slot) == 1;
        if (bot.lastLife && world.guardedExit && std::any_of(world.objectives.begin(), world.objectives.end(),
                [&](Objective const& obj) { return obj.sector == bot.sector && obj.gate == GateUse::CallTurntable; }))
            bot.blockedLanding = blockedTurntableLanding(world, bot.sector);

        bot.scavengeForBoss = bot.unsupported && world.bossEncounter && state.shortOnAmmo;
        for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR })
        {
            for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
            {
                auto const& s = sprite[i];
                if (s.extra <= 0 || !s.xrepeat || !s.yrepeat || (world.coop && (s.cstat & 33024) != 256) || !A_CheckEnemySprite(&s) || !validSector(s.sectnum)) continue;
                auto const aim = spriteCenter(i);
                if (distance(bot.pos, aim) > (bot.unsupported && bossTile(s.picnum) ? 25000. : 16000.)) continue;
                bool seen = visible(bot.pos, bot.sector, aim, s.sectnum);
                // Windows on a passing car are transparent but can block bullets.
                if (seen && world.rooms[s.sectnum].train >= 0 && bot.sector != s.sectnum)
                {
                    hitdata_t hit{};
                    hitscan(&bot.pos, bot.sector, aim.x - bot.pos.x, aim.y - bot.pos.y, aim.z - bot.pos.z, &hit, CLIPMASK1);
                    seen = hit.sprite == i;
                }
                // A boss can rise into the arena on a lift. Keep clear of the pit
                // while it comes up, but wait for an actual line of fire to shoot.
                bool const boss = !s.pal && bossTile(s.picnum)
                    && (seen || visible(bot.pos, bot.sector, { aim.x, aim.y, bot.pos.z }, s.sectnum));
                bot.threats.push_back({ aim, velocity(s), i, s.sectnum, s.extra, seen, false, attackUntil(i, false), false, boss, s.picnum == EGG,
                                        s.pal && (bossTile(s.picnum) || s.picnum == BOSS1STAYPUT) });
                if (!bot.bossNearby && boss && seen && bot.unsupported && underFire)
                    observeCover(bot, aim, s.sectnum);
                bot.bossNearby |= boss;
            }
        }
    }
    bool const nearExit = world.coop && bot.unsupported && std::any_of(world.objectives.begin(), world.objectives.end(),
        [&](Objective const& obj) {
            return obj.gate == GateUse::AwaitExit && distance(obj.pos, bot.pos) < 1200.
                && std::abs(int64_t(obj.pos.z) - bot.pos.z) < LongDrop;
        });
    bool const nearMiniboss = bot.unsupported && std::any_of(bot.threats.begin(), bot.threats.end(),
        [](Threat const& enemy) { return enemy.miniboss && enemy.visible; });
    if (world.duke && !bot.shielded && (!world.coop || nearExit || nearMiniboss || (bot.scavengeForBoss && !bot.bossNearby)))
        observeProjectiles(bot, slot);
}

bool reachableDoor(DukePlayer_t const& p, int wallNum, int doorSector, int controlSprite, int controlTag)
{
    // Another player may have started opening the door since we planned.
    // A second use would immediately reverse its travel.
    if (DUKE && rules::coop() && validSector(doorSector))
    {
        auto& door = sector[doorSector];
        if ((liftTag(door.lotag) || (door.lotag & 255) == ST_22_SPLITTING_DOOR)
            && GetAnimationGoal(&door.floorz) >= 0) return false;
        if (uint16_t(door.lotag & 0x80ff) == (0x8000 | ST_25_SLIDING_DOOR)) return false;
        if (wallNum < 0 && (door.lotag & 32768)) return false;
    }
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
        if (control.lotag != controlTag) return false;
        if (DUKE && rules::coop() && control.picnum == NUKEBUTTON)
        {
            if (!rules::canExitLevel() || actor[controlSprite].t_data[0]) return false;
        }
        else if ((access < 0 && !(DUKE && rules::coop())) || (access > 0 && (access & ~p.got_access))
                 || G_CheckActivatorMotion(controlTag)) return false;
    }
    else if ((wallNum < 0 || wallNum >= numwalls) && !(DUKE && rules::coop() && validSector(doorSector))) return false;
    int const angle = normalizeAngle(fix16_to_int(p.q16ang));
    for (int height : { 0, ZOFFSET3, ZOFFSET2 })
    {
        int16_t hitSector = -1, hitWall = -1, hitSprite = -1;
        int32_t nearDistance = 0;
        neartag(p.pos.x, p.pos.y, p.pos.z + height, p.cursectnum, angle,
                &hitSector, &hitWall, &hitSprite, &nearDistance, 1280, 1, nullptr);
        if (DUKE && rules::coop() && controlSprite >= 0 && hitWall < 0 && hitSprite < 0
            && (hitSector >= 0 || height == ZOFFSET2) && sector[p.cursectnum].lotag == ST_2_UNDERWATER)
            return A_CheckHitSprite(p.i, &hitSprite) <= 1280 && hitSprite == controlSprite;
        if (hitSprite >= 0) return hitSprite == controlSprite;
        if (hitWall >= 0 || hitSector >= 0)
            return controlSprite < 0 && ((hitWall >= 0 && hitWall == wallNum && wall[wallNum].lotag > 0
                && (CheckDoorTile(wall[wallNum].picnum) || (controlTag == wall[wallNum].lotag && !G_CheckActivatorMotion(controlTag))))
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

// In player duels and direct boss fights, delay firing while dropping
// over a lip. The muzzle may be below it by the time a rocket launches.
bool delayExplosiveShot(DukePlayer_t const& player, Plan const& plan, int splash)
{
    return DUKE && splash && (plan.directAim || sprite[plan.targetId].picnum == APLAYER)
        && int64_t(player.pos.z) - player.opos.z >= (2 << 8);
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

int16_t preciseMovement(int32_t position, int32_t target, int32_t velocity, bool hurry = false)
{
    // Duke's world-space velocity has 14 fractional bits. Brake proportionally
    // to the remaining distance so the bot can settle on the destination.
    double const maxSpeed = hurry ? 46. : 36.;
    double const limit = hurry ? 2048. : 1600.;
    double const wantedSpeed = clamp((double(target) - position) / 3., -maxSpeed, maxSpeed);
    return int16_t(clamp(wantedSpeed * 92. - (velocity / 16384.) * 64., -limit, limit));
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

void brakeAtHazard(DukePlayer_t const& p, input_t& command, int pool, int jetpackLanding)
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
    auto const drop = int64_t(getflorzofslope(end, pos.x, pos.y)) - p.truefz;
    if ((end == pool && drop <= LongDrop) || (end == jetpackLanding && drop <= JetpackDrop)) return;

    command.fvel = clamp(-p.vel.x / (64 * TICSPERFRAME), -BotRunInput, BotRunInput);
    command.svel = clamp(-p.vel.y / (64 * TICSPERFRAME), -BotRunInput, BotRunInput);
}

void retryPortalLater(SlotState& state, int portal, uint32_t tick)
{
    auto oldest = std::min_element(state.failedPortals.begin(), state.failedPortals.end(),
        [](auto const& a, auto const& b) { return int32_t(a.second - b.second) < 0; });
    // A long detour (e.g. up a staircase) can outlast the normal cooldown.
    // Give it time to finish before routing back to the same blocked door.
    constexpr int RetryLimit = 6;
    state.consecutiveFailures = portal == state.lastFailure ? std::min(state.consecutiveFailures + 1, RetryLimit) : 0;
    state.lastFailure = portal;
    bool const loop = DUKE && rules::coop() && state.consecutiveFailures == RetryLimit;
    *oldest = { portal, tick + (loop ? 3 : 1) * NavigationRetryDelay };
}

// Recheck the explosive and line of fire on the game thread. A switch
// of weapons can take several ticks, during which either may change.
void aimAtPipebomb(DukePlayer_t const& p, Plan& plan)
{
    int const i = plan.demolitionTarget;
    if (!E_SpriteIsValid(i) || sprite[i].picnum != HEAVYHBOMB) return;

    auto const point = spriteCenter(i);
    for (int n = connecthead; n >= 0; n = connectpoint2[n])
    {
        if (!playing(n) || !g_player[n].ps) continue;
        auto const& pos = g_player[n].ps->pos;
        if (std::hypot(distance(pos, point), (double(point.z) - pos.z) / 16.) <= g_pipebombRadius) return;
    }
    hitdata_t hit{};
    hitscan(&p.pos, p.cursectnum, point.x - p.pos.x, point.y - p.pos.y, point.z - p.pos.z, &hit, CLIPMASK1);
    if (hit.sprite != i) return;
    for (int weapon : { PISTOL_WEAPON, SHOTGUN_WEAPON, CHAINGUN_WEAPON })
    {
        if (!(p.gotweapon & BIT(weapon)) || !p.ammo_amount[weapon]) continue;
        plan.blocker = i;
        plan.weapon = weapon;
        plan.precise = true;
        plan.approach = p.pos;
        return;
    }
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

    if (sectorNum == state.enteredFrom && tick - state.enteredAt < TickRate)
        state.immediateReturns = std::min(state.immediateReturns + 1, 4u);
    else state.immediateReturns = 0;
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
            {
                // Time spent waiting for the crane or shrink ray does not
                // count against the next movement's progress deadline.
                if (slotStates[p].plan.waitingForTransport && !result[p].waitingForTransport)
                    slotStates[p].lastProgress = tick;
                slotStates[p].plan = result[p];
            }
    }
    bool urgent = false;
    for (int p = 0; p < MAXPLAYERS; ++p)
    {
        if (!(botMask & BIT(p)))
        {
            // A human who is standing idle at spawn cannot provide cover.
            auto const* input = g_player[p].inputBits;
            if (DUKE && rules::coop() && playing(p) && input && (input->fvel || input->svel || (input->bits & BIT(SK_FIRE))))
                slotStates[p].activeUntil = tick + 5 * TickRate;
            continue;
        }
        if (!g_player[p].ps) continue;
        auto& state = slotStates[p];
        auto const& player = *g_player[p].ps;
        vec3_t const pos = player.pos;
        state.stuck = distance(pos, state.lastPos) < 12. ? std::min(39, state.stuck + 1) : 0;
        state.lastPos = pos;
        if (E_SpriteIsValid(player.i))
        {
            int const health = sprite[player.i].extra;
            // Carried equipment is restored after the first simulation tick.
            // If we start wounded with a good ammo reserve, fight from
            // farther away until healed. With little ammo, close for a better shot.
            if (state.checkLoadout)
            {
                auto const ammo = [&](int weapon) {
                    return (player.gotweapon & BIT(weapon)) ? player.ammo_amount[weapon] : 0;
                };
                state.cautious = health + player.inv_amount[GET_SHIELD] < player.max_player_health * 3 / 2
                    && ammo(PISTOL_WEAPON) > player.max_ammo_amount[PISTOL_WEAPON] / 2;
                // Choose whether to clear threats on supply runs from the
                // carried arsenal, before a respawn resets it to a pistol.
                if (state.firstLife == FirstLife::Active)
                    state.shortOnAmmo = !ammo(RPG_WEAPON) && !ammo(DEVISTATOR_WEAPON)
                        && ammo(PISTOL_WEAPON) < player.max_ammo_amount[PISTOL_WEAPON] / 2
                        && ammo(SHOTGUN_WEAPON) < player.max_ammo_amount[SHOTGUN_WEAPON] / 2
                        && ammo(CHAINGUN_WEAPON) < 40;
                state.checkLoadout = false;
            }
            if (DUKE && rules::coop() && health <= 0 && state.health > 0 && state.firstLife == FirstLife::Active)
                state.firstLife = player.inv_amount[GET_SHIELD] ? FirstLife::DiedWithArmor : FirstLife::DiedWithoutArmor;
            if (health >= player.max_player_health || health <= 0) state.cautious = false;
            if (DUKE && rules::coop() && health > 0 && state.health <= 0) state.checkLoadout = true;
            if (DUKE && health > 0 && health < state.health && !rules::downed(p) && tookGunfire(player.i))
            {
                state.hitscanFireUntil = tick + TickRate;
                state.hitscanAttacker = actor[player.i].owner;
            }
            else if (health <= 0)
            {
                state.hitscanFireUntil = 0;
                state.hitscanAttacker = -1;
            }
            urgent |= health < state.health && (health <= 0 || player.inv_amount[GET_FIRSTAID] > 0);
            if (health > 0 && state.health > 0 && validSector(player.cursectnum))
                trackPortalEntry(state, player.cursectnum, tick);
            else
            {
                state.immediateReturns = 0;
                state.lastSector = state.enteredFrom = state.enteredBy = state.entryPickup = -1;
            }
            state.health = health;
        }
        // Running round a blocked pickup can look like progress when
        // measuring displacement alone. Check the remaining distance too.
        int const pickup = state.plan.pickupSprite;
        if (state.plan.jump || state.plan.targetId >= 0) state.nearbyPickup = -1;
        if (DUKE && rules::coop() && !state.plan.jump && pickup >= 0 && E_SpriteIsValid(pickup)
            && (state.plan.walkTo >= 0 || state.plan.followBend)
            && !state.plan.waitingForTransport && !player.jetpack_on && state.plan.targetId < 0
            && std::abs(int64_t(sprite[pickup].z) - PHEIGHT - pos.z) <= player.autostep && distance(pos, sprite[pickup].xyz) < 2048.)
        {
            double const range = distance(pos, sprite[pickup].xyz);
            if (state.nearbyPickup != pickup || range + 128. < state.pickupRange)
            {
                state.nearbyPickup = pickup;
                state.pickupRange = range;
                state.pickupProgress = tick;
            }
            else if (tick - state.pickupProgress >= 3 * TickRate && state.lastProgress > state.pickupProgress
                && tick - state.lastProgress < TickRate)
            {
                state.avoidPickup = pickup;
                state.retryAt = tick + 3 * NavigationRetryDelay;
            }
        }
        else if (tick - state.pickupProgress > NavigationRetryDelay) state.nearbyPickup = -1;
        if ((DUKE && rules::coop() && player.on_crane >= 0)
            || distance(pos, state.progressPos) >= 768.
            || ((player.jetpack_on || (DUKE && rules::coop() && (state.plan.open || (validSector(player.cursectnum) && liftTag(sector[player.cursectnum].lotag)))))
                && std::abs(double(pos.z) - state.progressPos.z) >= (20 << 8)))
        {
            state.lastProgress = tick;
            state.progressPos = pos;
        }
        // Wait through multiple firing or crane cycles, but eventually
        // reconsider a blocked pickup point or a ray that keeps missing.
        else if (tick - state.lastProgress >= (state.plan.waitingForTransport ? 12 : 2) * TickRate)
        {
            if (state.plan.portal >= 0)
                retryPortalLater(state, state.plan.portal, tick);
            else if (state.plan.objective >= 0)
            {
                auto& failed = state.failedObjectives;
                failed.erase(std::remove_if(failed.begin(), failed.end(), [tick](auto const& f) {
                    return int32_t(f.second - tick) <= 0;
                }), failed.end());
                failed.emplace_back(state.plan.objective, tick + 12 * TickRate);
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
    snapshot.coop = snapshot.duke && rules::coop();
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
    if (snapshot.coop) addObjectives(snapshot);
    for (int p = 0; p < MAXPLAYERS; ++p)
        if ((botMask & BIT(p)) && g_player[p].ps) observe(snapshot, p);
    worker.submit(std::move(snapshot));
}

input_t input(int slot)
{
    input_t command{};
    auto& state = slotStates[slot];
    auto plan = state.plan;
    auto const* p = g_player[slot].ps;
    if (!p || !E_SpriteIsValid(p->i)) return command;
    bool const freshPlan = plan.token == state.token && currentTick - plan.tick <= PlanLifetime;
    if (sprite[p->i].extra <= 0 || rules::downed(slot) || rules::spectating(slot))
    {
        if (freshPlan && plan.respawn && !rules::spectating(slot) && (rules::downed(slot) || (currentTick & 1)))
            command.bits = BIT(SK_OPEN);
        return command;
    }
    if (!validSector(p->cursectnum) || (DUKE && rules::coop() && p->on_crane >= 0)) return command;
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
    if (!canAttack && plan.demolitionTarget >= 0)
        aimAtPipebomb(*p, plan);
    bool shootSwitch = false;
    if (DUKE && rules::coop() && p->on_ground && distance(p->pos, plan.approach) < 164.
        && plan.open && plan.weapon >= 0 && E_SpriteIsValid(plan.controlSprite)
        && std::abs(angleDifference(plan.look, fix16_to_int(p->q16ang))) < 64
        && currentTick - state.usedDoorAt >= TickRate / 2)
    {
        auto const& s = sprite[plan.controlSprite];
        for (int tile : { DIPSWITCH, DIPSWITCH2, DIPSWITCH3, HANDSWITCH })
            if ((s.picnum == tile || s.picnum == tile + 1) && s.lotag == plan.controlTag
                && !G_CheckActivatorMotion(plan.controlTag)
                && !reachableDoor(*p, -1, -1, plan.controlSprite, plan.controlTag))
            {
                plan.blocker = plan.controlSprite;
                shootSwitch = true;
                break;
            }
    }
    bool const clearBlocker = plan.targetId < 0 && !plan.placeMine && !rules::spawnProtected(slot)
        && sprite[p->i].xrepeat >= 32 && plan.weapon >= 0 && p->ammo_amount[plan.weapon] > 0
        && (shootSwitch || breakableBlocker(plan.blocker) || (plan.demolitionTarget >= 0 && plan.blocker == plan.demolitionTarget));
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
        if (DUKE && speed && !plan.directAim)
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
        auto approach = closeStomp ? stomp->pos : plan.approach;
        if (plan.followBend && !closeStomp)
        {
            // Preserve the path's angle instead of saturating both axes.
            double const len = distance(approach, p->pos);
            if (len > 108.)
            {
                approach.x = p->pos.x + int((double(approach.x) - p->pos.x) * 108. / len);
                approach.y = p->pos.y + int((double(approach.y) - p->pos.y) * 108. / len);
            }
        }
        // Shrinking limits both running speed and time to get through a duct.
        bool const hurry = DUKE && rules::coop() && sprite[p->i].xrepeat < 32;
        command.fvel = preciseMovement(p->pos.x, approach.x, p->vel.x, hurry) + p->fric.x;
        command.svel = preciseMovement(p->pos.y, approach.y, p->vel.y, hurry) + p->fric.y;
    }
    if (plan.jumpTo < 0 || !DUKE || !rules::coop())
        brakeAtHazard(*p, command, plan.portal == plan.shore ? -1 : plan.pool, plan.jetpackLanding);
    command.extbits = 1;
    command.bits = BIT(SK_RUN) | BIT(SK_AIMMODE);
    int const doorWall = plan.panelWall >= 0 ? plan.panelWall : plan.portal;
    bool const useDoor = doorWall >= 0 || plan.controlSprite >= 0 || plan.doorSector >= 0;
    bool panelClosed = plan.panel < 0;
    if (E_SpriteIsValid(plan.panel) && sprite[plan.panel].lotag == SE_0_ROTATING_SECTOR)
    {
        auto const& mover = sprite[plan.panel];
        panelClosed = mover.extra != 1 && actor[plan.panel].tempang == 0 && validSector(mover.sectnum)
            && (mover.extra != 3 || sector[mover.sectnum].floorz == actor[plan.panel].t_data[3]);
    }
    if (DUKE && rules::coop() && plan.open && std::abs(turn) <= 64)
    {
        hitdata_t hit{};
        hitscan(&p->pos, p->cursectnum, sintable[(look + 512) & 2047], sintable[look], 0, &hit, CLIPMASK1);
        if (hit.wall >= 0 && wall[hit.wall].overpicnum == GLASS && distance(p->pos, { hit.x, hit.y, hit.z }) < 800.)
            command.bits |= BIT(SK_QUICK_KICK);
    }
    bool const wallSwitch = plan.panelWall >= 0 && plan.controlTag > 0;
    if (plan.open && (plan.controlSprite >= 0 || wallSwitch) && DUKE && rules::coop())
        for (auto const& other : slotStates)
            if ((wallSwitch ? other.plan.panelWall == plan.panelWall : other.plan.controlSprite == plan.controlSprite)
                && currentTick - other.usedDoorAt < TickRate / 2)
                panelClosed = false;
    if (plan.open && panelClosed && !p->toggle_key_flag && (!useDoor || (currentTick - state.usedDoorAt >= TickRate / 2
        && std::abs(turn) <= 64 && reachableDoor(*p, doorWall, plan.doorSector, plan.controlSprite, plan.controlTag))))
    {
        command.bits |= BIT(SK_OPEN);
        state.usedDoorAt = currentTick;
        state.lastUsedControl = plan.controlSprite;
    }
    if (plan.jump && (p->jetpack_on || plan.jumpTo >= 0 || (currentTick & 7) > 2
        || (DUKE && rules::coop() && sector[p->cursectnum].lotag == ST_2_UNDERWATER))) command.bits |= BIT(SK_JUMP);
    if (plan.crouch || crouchForStomp) command.bits |= BIT(SK_CROUCH);
    // A slime attached to the player is no longer an ordinary visible target.
    if (DUKE && rules::coop() && ((!canAttack && p->somethingonplayer >= 0)
        || (canAttack && std::abs(turn) <= 96 && distance(p->pos, target) < 768.)))
        command.bits |= BIT(SK_QUICK_KICK);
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
    else if (plan.throwBomb)
    {
        if (p->curr_weapon == HANDREMOTE_WEAPON)
        {
            if (p->hbomb_on) command.bits |= BIT(SK_FIRE);
        }
        else if (!p->hbomb_on && p->curr_weapon != HANDBOMB_WEAPON)
        {
            if (!p->interface_toggle_flag) command.bits |= uint32_t(HANDBOMB_WEAPON + 1) << SK_WEAPON_BITS;
        }
        else if (!p->hbomb_on && p->kickback_pic < 5 && std::abs(turn) <= 24
                 && distance(p->pos, plan.approach) < 256.)
            command.bits |= BIT(SK_FIRE);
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
        if (hit.sprite == plan.blocker)
        {
            command.bits |= BIT(SK_FIRE);
            if (shootSwitch)
            {
                state.usedDoorAt = currentTick;
                state.lastUsedControl = plan.controlSprite;
            }
        }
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
        if ((aligned || canFinishAim) && !delayExplosiveShot(*p, plan, splash)
            && visible(p->pos, p->cursectnum, target, targetSector)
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
