// SPDX-License-Identifier: GPL-2.0-only
#include "compat.h"
#include "build.h"
#include "common_game.h"
#include "actor.h"
#include "config.h"
#include "db.h"
#include "gameutil.h"
#include "globals.h"
#include "mirrors.h"
#include "mmulti.h"
#include "netbot.h"
#include "netbotaim.h"
#include "netbotworker.h"
#include "network.h"
#include "player.h"
#include "tile.h"
#include "trig.h"
#include "triggers.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <queue>
#include <vector>

namespace
{
constexpr int DirectionCount = 16;
constexpr int ProbeDistance = 1152;
constexpr int DecisionInterval = 2 * kTicsPerFrame;
constexpr int FullHealth = 100 << 4;
constexpr int TrapClearance = 1728;
constexpr int TrapHeight = 96 << 8;
constexpr int MaxNormalJump = 14848;
constexpr int MaxBootJump = 46080;
constexpr int DangerousDrop = 65536;
constexpr int NapalmClearance = 2800;
constexpr int NapalmMissile = kMissileFireballNapalm - kMissileBase;
constexpr int64_t Unreachable = std::numeric_limits<int64_t>::max();
constexpr int DoorUseInterval = kTicsPerFrame * 12;
constexpr double RadiansPerAngle = 3.14159265358979323846 / 1024;
constexpr std::array<int, kWeaponMax> WeaponAmmo = {{-1, -1, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, -1}};

struct Point
{
    int x = 0, y = 0, z = 0, sector = -1;
};

int distance(int dx, int dy)
{
    int const x = std::abs(dx), y = std::abs(dy);
    return std::max(x, y) + std::min(x, y) * 3 / 8;
}

int distance(const Point &a, const Point &b)
{
    return distance(a.x - b.x, a.y - b.y);
}

int angle(double dx, double dy)
{
    return int(std::lround(std::atan2(dy, dx) / RadiansPerAngle)) & 2047;
}

int angleDelta(int desired, int current)
{
    return ((desired - current + 1024) & 2047) - 1024;
}

int aimLook(double range, double dz)
{
    // Blood's aim slope uses a 16:1 world Z scale and a 100/128 horizon basis.
    return int(std::lround(std::atan2(-dz, std::max(1., 12.5 * range)) / RadiansPerAngle));
}

Point location(const spritetype &sprite)
{
    return {sprite.x, sprite.y, sprite.z, sprite.sectnum};
}

struct Passage
{
    Point midpoint, exit;
    int step = 0, clearance = 0;
    unsigned key = 0;
    bool closed = false, usable = false, hazardous = false, link = false, moving = false, swimLink = false;
};

struct Room
{
    size_t firstPassage = 0, endPassage = 0;
    int clearance = 0;
    bool hazardous = false, moving = false, waterLanding = false, hasMirror = false, submerged = false;
    bool horizontalMover = false;
};

struct Pickup
{
    Point position;
    int sprite = -1, type = 0, amount = 0, limit = 0;
    int ammo = -1, weapon = 0, pack = -1;
    bool respawning = false, weaponsStay = false;
};

struct Target
{
    Point position;
    int sprite = -1, player = -1, team = -1;
    int vx = 0, vy = 0, vz = 0;
    unsigned visible = 0;
    bool downed = false, reflectsShots = false;
};

struct Mine
{
    Point position;
    int owner = -1;
    unsigned visible = 0;
};

struct DoorRetreat
{
    int bearing = 0, duration = 0;
};

struct DoorAction
{
    DoorRetreat retreat;
    int clock = 0;
};

struct Memory
{
    Point anchor;
    int clock = 0, goal = -1, avoidGoal = -1, avoidUntil = 0;
    int escapeUntil = 0, lastTrap = -15 * kTicRate, trapAmmo = 0;
    int lastSector = -1, previousSector = -1, repeatedCrossings = 0;
    int roomEntered = 0;
    int recoverySector = -1, recoveryUntil = 0;
    int lastHealth = 0, underFireUntil = 0;
    int approachFrom = -1, approachTo = -1, approachRange = 0, approachClock = 0;
    int blockedFrom = -1, blockedTo = -1, blockedUntil = 0;
};

struct Bot
{
    Point position;
    int sprite = -1, team = -1, health = 0, angle = 0, zWeapon = 0;
    int height = 0, feetOffset = 0, weapon = 0, nextWeapon = 0, trapAmmo = 0;
    int usableDoorBearing = -1;
    DoorRetreat retreatAfterUse;
    DoorAction recentDoorAction;
    unsigned weapons = 0, keys = 0;
    std::array<int, 12> ammo = {};
    std::array<int, 3> armor = {};
    std::array<int, kPackMax> packs = {};
    std::array<int, DirectionCount> mobility = {};
    std::array<int, DirectionCount> mobilitySector = {};
    std::array<bool, DirectionCount> hazardousMobility = {};
    bool underwater = false, shrink = false, spectator = false;
    bool nearSolidMover = false;
    Memory memory;
};

struct Snapshot
{
    int clock = 0, gameType = 0;
    bool modern = false;
    std::array<int, kWeaponMax> projectileSpeeds = {};
    std::array<Bot, kMaxPlayers> bots;
    std::vector<Room> rooms;
    std::vector<Passage> passages;
    std::vector<Pickup> pickups;
    std::vector<Target> targets;
    std::vector<Mine> mines;
};

struct Decision
{
    int sprite = -1, move = 0, face = 0, look = 0, weapon = 0, target = -1;
    int targetSector = -1;
    int probeDoorBearing = -1;
    DoorRetreat retreatAfterUse;
    bool jump = false, boots = false, crouch = false, action = false, medkit = false;
    bool fire = false, defensiveFire = false, recoveryFire = false, doubleBarrel = false, dropMine = false, revive = false;
    Memory memory;
};

struct Decisions
{
    int clock = 0;
    std::array<Decision, kMaxPlayers> bots;
};

bool hasWeapon(const Bot &bot, int weapon)
{
    if (!(bot.weapons & (1u << weapon)))
        return false;
    int const ammo = WeaponAmmo[weapon];
    return ammo < 0 || bot.ammo[ammo] > 0;
}

int weaponPreference(int weapon)
{
    switch (weapon)
    {
    case kWeaponShotgun: return 18;
    case kWeaponNapalm: return 17;
    case kWeaponTommy: return 14;
    case kWeaponTesla: return 12;
    case kWeaponLifeLeech: return 10;
    case kWeaponFlare: return 8;
    case kWeaponSprayCan: return 6;
    case kWeaponProxyTNT: return 5;
    default: return 0;
    }
}

bool reflectedWeapon(int weapon)
{
    return weapon == kWeaponShotgun || weapon == kWeaponTommy;
}

int attackWeapon(const Bot &bot, int range, bool reflectsShots = false)
{
    std::array<int, 7> const preference = range < 6000
        ? std::array<int, 7>{{kWeaponShotgun, kWeaponTommy, kWeaponTesla, kWeaponLifeLeech, kWeaponFlare, kWeaponSprayCan, kWeaponNapalm}}
        : std::array<int, 7>{{kWeaponNapalm, kWeaponTesla, kWeaponTommy, kWeaponLifeLeech, kWeaponFlare, kWeaponShotgun, kWeaponSprayCan}};
    for (int const weapon : preference)
        if (hasWeapon(bot, weapon) && (!reflectsShots || !reflectedWeapon(weapon))
            && (weapon != kWeaponNapalm || range > NapalmClearance)
            && (weapon != kWeaponSprayCan || range < 2800))
            return weapon;
    return kWeaponNone;
}

int combatWeapon(const Bot &bot, int range, bool reflectsShots)
{
    // Let a useful gun finish raising, and keep it through small range changes.
    for (int const weapon : {bot.nextWeapon, bot.weapon})
        if (((!reflectsShots && weapon == kWeaponShotgun && range < 7100) || (weapon == kWeaponNapalm && range > 5000))
            && hasWeapon(bot, weapon))
            return weapon;
    return attackWeapon(bot, range, reflectsShots);
}

int pickupPriority(const Snapshot &world, const Bot &bot, const Pickup &item, bool armed)
{
    if (item.type == kItemHealthDoctorBag)
        return bot.packs[kPackMedKit] < 100 ? (bot.health < FullHealth ? 115 : 34) : 0;
    if (item.type == kItemHealthLifeSeed && item.limit > FullHealth && bot.health < item.limit)
    {
        // Overhealing keeps a combatant above full health through chip damage.
        int const gain = std::min(item.amount, (item.limit - bot.health + 15) >> 4);
        return (bot.health < FullHealth ? 90 : 54) + gain;
    }
    if (item.type >= kItemHealthMedPouch && item.type <= kItemHealthRedPotion)
    {
        if (bot.health < FullHealth && bot.health < item.limit)
            return 82 + std::min(item.amount, 55);
        return 0;
    }
    if (item.type >= kItemArmorBasic && item.type <= kItemArmorSuper)
    {
        if (item.type == kItemArmorSuper)
        {
            int const leastArmor = *std::min_element(bot.armor.begin(), bot.armor.end());
            if (item.respawning) return armed ? 26 : 0;
            return leastArmor < 3200 ? 49 + (3200 - leastArmor) / 80 : 0;
        }
        if (item.type == kItemArmorBasic)
            return *std::min_element(bot.armor.begin(), bot.armor.end()) < 1600 ? 45 : 0;
        return bot.armor[item.type - kItemArmorBody] < 1600 ? 42 : 0;
    }
    if (item.weapon || item.ammo >= 0)
    {
        if (item.weaponsStay && (bot.weapons & (1u << item.weapon)))
            return 0;
        int const priority = weaponPreference(item.weapon);
        if (priority && !hasWeapon(bot, item.weapon))
            return (armed ? 19 : 64) + priority * 3;
        if (item.ammo >= 0 && !item.weaponsStay && item.amount > 0
            && bot.ammo[item.ammo] < item.limit)
            return bot.ammo[item.ammo] < item.amount * 2 ? 33 + priority : 11;
        return 0;
    }
    if (item.pack >= 0)
        return bot.packs[item.pack] < 100 ? (item.pack == kPackJumpBoots ? 41 : 23) : 0;
    if (item.type >= kItemKeyBase && item.type < kItemKeyMax)
        return !(bot.keys & (1u << (1 + item.type - kItemKeyBase))) ? 40 : 0;
    if (item.type == kItemBase + kPwUpGrowShroom)
        return world.modern && bot.shrink ? 112 : 0;
    switch (item.type)
    {
    case kItemDeathMask: return 62;
    case kItemTwoGuns: return armed ? 50 : 23;
    case kItemArmorAsbest:
    case kItemShadowCloak:
    case kItemReflectShots: return 36;
    case kItemFeatherFall:
    case kItemGasMask: return 14;
    default: return 0;
    }
}

// Estimate closest horizontal distance to a point along a prospective movement segment.
int segmentDistance(const Point &start, const Point &end, const Point &point)
{
    double const dx = end.x - start.x, dy = end.y - start.y;
    double const lengthSquared = dx * dx + dy * dy;
    if (lengthSquared == 0)
        return distance(start, point);
    double const fraction = std::max(0., std::min(1.,
        ((point.x - start.x) * dx + (point.y - start.y) * dy) / lengthSquared));
    return distance(int(start.x + dx * fraction) - point.x, int(start.y + dy * fraction) - point.y);
}

bool nearMine(const Mine &mine, const Point &position)
{
    return std::abs(position.z - mine.position.z) < TrapHeight
        && distance(position, mine.position) < TrapClearance;
}

struct Route
{
    int64_t cost = Unreachable;
    int firstPassage = -1;
    Point entry;
};

int requiredJump(const Bot &bot, const Passage &passage)
{
    // A ceiling link transfers once the actor's origin, rather than its feet, reaches the seam.
    return passage.link ? passage.step - bot.feetOffset : passage.step;
}

bool passable(const Bot &bot, const Passage &passage, bool swimming)
{
    if (passage.closed && (!passage.usable || (passage.key && !(bot.keys & (1u << passage.key)))))
        return false;
    if (passage.swimLink || passage.closed || (swimming && !passage.link))
        return true;
    int const jump = bot.packs[kPackJumpBoots] ? MaxBootJump : MaxNormalJump;
    return requiredJump(bot, passage) <= jump && passage.clearance >= std::min(bot.height, 9216) / 2;
}

bool recentlyBlocked(const Snapshot &world, const Bot &bot, int from, int to)
{
    auto const &memory = bot.memory;
    return world.clock < memory.blockedUntil && from == memory.blockedFrom && to == memory.blockedTo;
}

std::vector<Route> buildRoutes(const Snapshot &world, const Bot &bot, unsigned playerBit)
{
    using QueueEntry = std::pair<int64_t, int>;
    std::priority_queue<QueueEntry, std::vector<QueueEntry>, std::greater<QueueEntry>> frontier;
    std::vector<Route> routes(world.rooms.size());
    int const start = bot.position.sector;
    routes[start] = {0, -1, bot.position};
    frontier.emplace(0, start);
    while (!frontier.empty())
    {
        auto const entry = frontier.top();
        frontier.pop();
        int const room = entry.second;
        auto const &route = routes[room];
        if (entry.first != route.cost)
            continue;
        for (size_t id = world.rooms[room].firstPassage; id < world.rooms[room].endPassage; ++id)
        {
            auto const &passage = world.passages[id];
            if (recentlyBlocked(world, bot, room, passage.exit.sector)
                || !passable(bot, passage, room == start ? bot.underwater : world.rooms[room].submerged))
                continue;
            int64_t cost = route.cost + 512 + distance(route.entry, passage.midpoint);
            if (passage.closed) cost += 2048;
            if (passage.hazardous) cost += 18000;
            if (requiredJump(bot, passage) > MaxNormalJump) cost += 3072;
            for (auto const &mine : world.mines)
                if ((mine.position.sector == room || mine.position.sector == passage.exit.sector
                        || (room == start && (mine.visible & playerBit)))
                    && (nearMine(mine, passage.midpoint) || nearMine(mine, passage.exit)))
                    cost += (mine.owner == bot.sprite ? 45000 : 16000);
            auto &next = routes[passage.exit.sector];
            if (cost < next.cost)
            {
                next = {cost, room == start ? int(id) : route.firstPassage, passage.exit};
                frontier.emplace(cost, passage.exit.sector);
            }
        }
    }
    return routes;
}

int64_t routeCost(const std::vector<Route> &routes, const Point &position)
{
    auto const &route = routes[position.sector];
    return route.cost == Unreachable ? Unreachable : route.cost + distance(route.entry, position);
}

int recoveryDestination(const Snapshot &world, const Bot &bot, const std::vector<Route> &routes,
                        bool ready, Memory &memory)
{
    int const room = bot.position.sector;
    if (room != memory.lastSector)
    {
        memory.repeatedCrossings = room == memory.previousSector ? memory.repeatedCrossings + 1 : 0;
        memory.previousSector = memory.lastSector;
        memory.lastSector = room;
        memory.roomEntered = world.clock;
    }
    if (ready || memory.recoverySector == room || world.clock >= memory.recoveryUntil
        || (memory.recoverySector >= 0 && routes[memory.recoverySector].firstPassage < 0))
        memory.recoverySector = -1;
    if (ready || memory.recoverySector >= 0 || memory.repeatedCrossings < 4)
        return memory.recoverySector;
    memory.repeatedCrossings = 0;

    // Both rooms in a portal loop can look passable to a short collision probe.
    // Commit to a route beyond the loop so the next update does not reverse it.
    int const back = memory.previousSector;
    int64_t best = Unreachable;
    for (auto const &item : world.pickups)
    {
        if (item.position.sector == room || item.position.sector == back || bot.health >= FullHealth
            || item.type < kItemHealthDoctorBag || item.type > kItemHealthRedPotion
            || !pickupPriority(world, bot, item, false))
            continue;
        int64_t const cost = routeCost(routes, item.position);
        if (cost < best)
        {
            best = cost;
            memory.recoverySector = item.position.sector;
        }
    }
    if (memory.recoverySector < 0)
    {
        for (size_t s = 0; s < routes.size(); ++s)
        {
            auto const &route = routes[s];
            if (int(s) == room || int(s) == back || route.firstPassage < 0)
                continue;
            auto const &first = world.passages[route.firstPassage];
            if (first.hazardous)
                continue;
            // Favor a room across a different corridor over the next doorway.
            int64_t const cost = std::abs(route.cost - 9000);
            if (cost < best)
            {
                best = cost;
                memory.recoverySector = int(s);
            }
        }
    }
    memory.recoveryUntil = world.clock + 5 * kTicRate;
    return memory.recoverySector;
}

const Target *selectEnemy(const Snapshot &world, const Bot &bot, int slot,
                          const std::vector<Route> &routes, bool visibleOnly)
{
    int64_t bestCost = Unreachable;
    const Target *best = nullptr;
    for (auto const &target : world.targets)
    {
        if (target.sprite == bot.sprite || target.downed || (world.gameType == kGameTypeCoop && target.player >= 0)
            || (world.gameType == kGameTypeTeams && target.player >= 0 && target.team == bot.team))
            continue;
        bool const visible = (target.visible & (1u << slot)) != 0;
        if (visibleOnly && !visible)
            continue;
        int64_t const cost = visible ? distance(bot.position, target.position) : routeCost(routes, target.position);
        if (cost < bestCost)
        {
            bestCost = cost;
            best = &target;
        }
    }
    return best;
}

const Target *selectReviveTarget(const Snapshot &world, const Bot &bot, const std::vector<Route> &routes)
{
    const Target *closest = nullptr;
    int64_t best = 7000;
    for (auto const &target : world.targets)
    {
        if (!target.downed || target.sprite == bot.sprite)
            continue;
        int64_t const path = routeCost(routes, target.position);
        if (path < best)
        {
            best = path;
            closest = &target;
        }
    }
    return closest;
}

void aimAt(const Snapshot &world, const Bot &bot, const Target &enemy, unsigned playerBit, Decision &decision)
{
    int const speed = world.projectileSpeeds[decision.weapon];
    double dx = enemy.position.x - bot.position.x;
    double dy = enemy.position.y - bot.position.y;
    double dz = enemy.position.z - bot.zWeapon;
    if (speed > 0)
    {
        double const time = netBotInterceptTime(dx, dy, enemy.vx, enemy.vy, speed, kTicsPerSec);
        dx += enemy.vx * time;
        dy += enemy.vy * time;
        dz += enemy.vz * time;
    }
    decision.face = angle(dx, dy);
    decision.look = aimLook(std::hypot(dx, dy), dz);
    decision.target = enemy.sprite;
    decision.targetSector = enemy.position.sector;
    decision.fire = true;
    // The main simulation checks the napalm trajectory and blast at the chosen impact point.
    if (decision.weapon == kWeaponNapalm)
        return;
    Point const aimPoint {bot.position.x + int(dx), bot.position.y + int(dy), bot.zWeapon + int(dz), enemy.position.sector};
    for (auto const &target : world.targets)
    {
        if (target.sprite == bot.sprite || target.player < 0 || !(target.visible & playerBit)
            || (world.gameType != kGameTypeCoop && !(world.gameType == kGameTypeTeams && target.team == bot.team)))
            continue;
        if (distance(bot.position, target.position) < distance(bot.position, aimPoint)
            && segmentDistance(bot.position, aimPoint, target.position) < 400)
            decision.fire = false;
    }
}

int chooseDirection(const Snapshot &world, const Bot &bot, int desired, unsigned playerBit, int plannedSector)
{
    int best = desired, high = std::numeric_limits<int>::min();
    for (int i = 0; i < DirectionCount; ++i)
    {
        int const direction = i * 2048 / DirectionCount;
        int const progress = bot.mobility[i];
        int score = progress - std::abs(angleDelta(desired, direction)) * 2;
        if (progress < 160) score -= 1900;
        if (bot.hazardousMobility[i]) score -= 7200;
        bool const wrongPortal = plannedSector >= 0 && bot.mobilitySector[i] != bot.position.sector
            && bot.mobilitySector[i] != plannedSector;
        if (wrongPortal) score -= 3600;
        double const radians = direction * RadiansPerAngle;
        Point const endpoint {bot.position.x + int(progress * std::cos(radians)),
            bot.position.y + int(progress * std::sin(radians)), bot.position.z, bot.position.sector};
        for (auto const &mine : world.mines)
        {
            if (!(mine.visible & playerBit) || std::abs(mine.position.z - bot.position.z) >= TrapHeight)
                continue;
            int const previous = distance(bot.position, mine.position);
            if (segmentDistance(bot.position, endpoint, mine.position) < std::min(TrapClearance, previous - 64))
                score -= (mine.owner == bot.sprite ? 7000 : 3600);
        }
        if (score > high)
        {
            high = score;
            best = plannedSector < 0 && !world.rooms[bot.position.sector].hasMirror && !bot.nearSolidMover
                && !bot.hazardousMobility[i] && std::abs(angleDelta(desired, direction)) < 64
                ? desired : direction;
        }
    }
    return best;
}

bool retreatBlocked(const Bot &bot, const Target &enemy)
{
    int const away = angle(bot.position.x - enemy.position.x, bot.position.y - enemy.position.y);
    for (int i = 0; i < DirectionCount; ++i)
        if (std::abs(angleDelta(away, i * 2048 / DirectionCount)) <= 384
            && bot.mobility[i] >= ProbeDistance * 2 / 3)
            return false;
    return true;
}

Decision decideBot(const Snapshot &world, int slot)
{
    auto const &bot = world.bots[slot];
    Decision decision;
    if (bot.sprite < 0 || bot.spectator)
        return decision;
    decision.sprite = bot.sprite;
    decision.memory = bot.memory;
    if (bot.health <= 0)
    {
        decision.memory = {};
        return decision;
    }

    auto &memory = decision.memory;
    unsigned const playerBit = 1u << slot;
    decision.medkit = bot.health < FullHealth && bot.packs[kPackMedKit] > 0;
    bool const armed = attackWeapon(bot, 3600) != kWeaponNone || attackWeapon(bot, 8000) != kWeaponNone;
    bool const ready = armed && bot.health >= FullHealth;
    auto const routes = buildRoutes(world, bot, playerBit);
    int const recoverySector = recoveryDestination(world, bot, routes, ready, memory);
    auto const enemy = selectEnemy(world, bot, slot, routes, false);
    auto const visibleEnemy = selectEnemy(world, bot, slot, routes, true);
    auto const reviveTarget = selectReviveTarget(world, bot, routes);
    if (bot.health < memory.lastHealth) memory.underFireUntil = world.clock + kTicRate;
    memory.lastHealth = bot.health;

    if (memory.anchor.sector < 0 || distance(bot.position, memory.anchor) > 1024)
    {
        memory.anchor = bot.position;
        memory.clock = world.clock;
    }
    else if (world.clock - memory.clock > 2 * kTicRate)
    {
        if (memory.goal >= 0)
        {
            memory.avoidGoal = memory.goal;
            memory.avoidUntil = world.clock + 4 * kTicRate;
        }
        memory.escapeUntil = world.clock + kTicRate / 2;
        memory.anchor = bot.position;
        memory.clock = world.clock;
    }

    double bestPriority = 0;
    const Pickup *goalItem = nullptr;
    for (auto const &item : world.pickups)
    {
        if (item.sprite == memory.avoidGoal && world.clock < memory.avoidUntil)
            continue;
        int const priority = pickupPriority(world, bot, item, armed);
        if (!priority)
            continue;
        int64_t const cost = routeCost(routes, item.position);
        if (cost == Unreachable)
            continue;
        // Nearby pickups win ties, but a needed weapon or health can justify a long trip.
        double score = double(priority) / (3500 + cost);
        if (item.sprite == memory.goal) score *= 1.12;
        if (score > bestPriority)
        {
            bestPriority = score;
            goalItem = &item;
        }
    }
    memory.goal = goalItem ? goalItem->sprite : -1;

    Point destination;
    int const enemyRange = visibleEnemy ? distance(bot.position, visibleEnemy->position) : 0;
    int const enemyWeapon = visibleEnemy ? combatWeapon(bot, enemyRange, visibleEnemy->reflectsShots) : kWeaponNone;
    bool const avoidingReflection = visibleEnemy && visibleEnemy->reflectsShots && enemyWeapon == kWeaponNone;
    bool const fighting = ready && enemyWeapon != kWeaponNone;
    bool const contestingLifeSeed = fighting && goalItem && goalItem->type == kItemHealthLifeSeed
        && goalItem->position.sector == bot.position.sector && distance(bot.position, goalItem->position) < 2800
        && enemyRange > 1800;
    if (contestingLifeSeed)
        destination = goalItem->position;
    else if (fighting)
        destination = visibleEnemy->position;
    else if (reviveTarget && !visibleEnemy)
    {
        destination = reviveTarget->position;
        decision.revive = (reviveTarget->visible & playerBit) && distance(bot.position, destination) < 900;
    }
    else if (goalItem && (!ready || !enemy || avoidingReflection || goalItem->type == kItemArmorSuper
              || bestPriority > 60. / (3500.0 + routeCost(routes, enemy->position))))
        destination = goalItem->position;
    else if (ready && enemy && !avoidingReflection)
        destination = enemy->position;
    else if (goalItem)
        destination = goalItem->position;
    bool const selectedHealth = goalItem && goalItem->type >= kItemHealthDoctorBag && goalItem->type <= kItemHealthRedPotion
        && destination.x == goalItem->position.x && destination.y == goalItem->position.y;
    bool const committingToHealth = selectedHealth && bot.health <= FullHealth / 4
        && world.clock - memory.roomEntered > 6 * kTicRate && world.clock - memory.underFireUntil > 4 * kTicRate;
    if (recoverySector >= 0 && routes[recoverySector].firstPassage >= 0)
        destination = routes[recoverySector].entry;

    int const phase = world.clock / (2 * kTicRate) + slot;
    int const strafe = phase & 1 ? -1 : 1;
    int desired = (bot.angle + strafe * (64 + ((world.clock / kTicRate + slot * 3) & 3) * 32)) & 2047;
    int passageIndex = -1, waypointBearing = -1;
    if (destination.sector >= 0)
    {
        passageIndex = routes[destination.sector].firstPassage;
        if (passageIndex >= 0)
        {
            auto const &passage = world.passages[passageIndex];
            int const range = distance(bot.position, passage.midpoint);
            destination = range > 1100 || passage.closed || passage.link ? passage.midpoint : passage.exit;
            decision.action = passage.closed && !passage.moving && range < 1100;
            decision.jump = range < 1550 && (passage.step > 2048 || (passage.link && passage.step > 0));
            decision.boots = decision.jump && !passage.swimLink && requiredJump(bot, passage) > MaxNormalJump
                && bot.packs[kPackJumpBoots] > 0;
            decision.crouch = !passage.closed && range < 1200 && passage.clearance < bot.height;
        }
        if (distance(bot.position, destination) > 64)
            desired = waypointBearing = angle(destination.x - bot.position.x, destination.y - bot.position.y);
        if (bot.underwater)
        {
            decision.jump = destination.z < bot.position.z - 512;
            decision.crouch = destination.z > bot.position.z + 512;
        }
        else if (passageIndex < 0 && destination.z + bot.height < bot.position.z
                 && distance(bot.position, destination) < 1200)
        {
            decision.jump = true;
            decision.boots = bot.position.z - destination.z > MaxNormalJump && bot.packs[kPackJumpBoots] > 0;
        }
        if (!fighting && goalItem && goalItem->respawning && passageIndex < 0
            && distance(bot.position, destination) < 2600)
            desired = (desired + strafe * 512) & 2047;
    }
    else if (world.rooms[bot.position.sector].firstPassage != world.rooms[bot.position.sector].endPassage)
    {
        auto const &room = world.rooms[bot.position.sector];
        size_t const count = room.endPassage - room.firstPassage;
        for (size_t i = 0; i < count; ++i)
        {
            size_t const index = room.firstPassage + (i + phase) % count;
            auto const &passage = world.passages[index];
            if (recentlyBlocked(world, bot, bot.position.sector, passage.exit.sector)
                || !passable(bot, passage, bot.underwater) || passage.hazardous)
                continue;
            auto const &waypoint = distance(bot.position, passage.midpoint) > 1024 ? passage.midpoint : passage.exit;
            desired = angle(waypoint.x - bot.position.x, waypoint.y - bot.position.y);
            break;
        }
    }

    bool const viableCounterattack = bot.health >= FullHealth / 2 &&
        (enemyWeapon == kWeaponNapalm ? enemyRange < 9000
            : (enemyWeapon == kWeaponShotgun || enemyWeapon == kWeaponTommy || enemyWeapon == kWeaponTesla) && enemyRange < 6500);
    bool const defending = !ready && enemyWeapon != kWeaponNone && !decision.action && !decision.revive
        && (enemyRange < 2400 || (enemyRange < 9600 && world.clock < memory.underFireUntil)
            || viableCounterattack || (enemyRange < 6000 && retreatBlocked(bot, *visibleEnemy)));
    if (fighting || defending)
    {
        decision.weapon = enemyWeapon;
        aimAt(world, bot, *visibleEnemy, playerBit, decision);
        decision.defensiveFire = defending;
        decision.doubleBarrel = enemyWeapon == kWeaponShotgun && enemyRange < 2300;
        if (fighting && !contestingLifeSeed)
        {
            if (enemyRange < 1600 || (enemyWeapon == kWeaponNapalm && enemyRange < 5000))
                desired = (decision.face + strafe * 800) & 2047;
            else if (enemyRange < 5000 || (enemyWeapon == kWeaponNapalm && enemyRange < 14000))
                desired = (decision.face + strafe * 512) & 2047;
        }
    }
    if (ready && visibleEnemy && !enemyWeapon && enemyRange <= (avoidingReflection ? 5300 : NapalmClearance))
        desired = (angle(bot.position.x - visibleEnemy->position.x, bot.position.y - visibleEnemy->position.y)
            + strafe * 192) & 2047;
    else if (!ready && visibleEnemy && enemyRange < (recoverySector < 0 ? 5200 : 1800)
             && (!committingToHealth || enemyRange < 1800 || world.clock < memory.underFireUntil))
    {
        int const away = angle(bot.position.x - visibleEnemy->position.x, bot.position.y - visibleEnemy->position.y);
        if (std::abs(angleDelta(away, desired)) > 512 || destination.sector < 0)
            desired = (away + strafe * 192) & 2047;
    }

    if (!fighting && !defending && (bot.weapon <= kWeaponPitchfork || !hasWeapon(bot, bot.weapon)))
    {
        decision.weapon = attackWeapon(bot, 3600);
        if (!decision.weapon) decision.weapon = attackWeapon(bot, 8000);
    }

    // Players from identical map spawn markers need a chance to separate.
    for (int other = 0; other < kMaxPlayers; ++other)
    {
        auto const &teammate = world.bots[other];
        if (other != slot && teammate.health > 0 && teammate.position.sector == bot.position.sector
            && distance(bot.position, teammate.position) < 190)
        {
            desired = (desired + slot * 377) & 2047;
            break;
        }
    }

    if (bot.trapAmmo < memory.trapAmmo && world.clock - memory.lastTrap < 3 * kTicRate)
    {
        memory.escapeUntil = world.clock + kTicRate;
        memory.trapAmmo = 0;
    }
    bool const settingTrap = !fighting && !defending && hasWeapon(bot, kWeaponProxyTNT)
        && world.clock - memory.lastTrap < 2 * kTicRate && memory.trapAmmo > 0;
    bool haveNearbyMine = false;
    for (auto const &mine : world.mines)
        if ((mine.visible & playerBit) && distance(bot.position, mine.position) < 3500)
            haveNearbyMine = true;
    bool const chokePoint = passageIndex >= 0 && distance(bot.position, world.passages[passageIndex].midpoint) < 1700;
    bool const armorArea = goalItem && goalItem->type == kItemArmorSuper && distance(bot.position, goalItem->position) < 2200;
    if (settingTrap || (ready && !visibleEnemy && (chokePoint || armorArea) && !haveNearbyMine
                       && hasWeapon(bot, kWeaponProxyTNT) && world.clock - memory.lastTrap > 11 * kTicRate))
    {
        if (!settingTrap)
        {
            memory.lastTrap = world.clock;
            memory.trapAmmo = bot.trapAmmo;
        }
        decision.weapon = kWeaponProxyTNT;
        decision.dropMine = true;
    }
    if (world.clock < memory.escapeUntil && recoverySector < 0)
    {
        desired = (bot.angle + strafe * 448) & 2047;
        decision.jump = true;
    }
    if (!visibleEnemy && !decision.revive && passageIndex >= 0)
    {
        int const from = bot.position.sector;
        auto const &passage = world.passages[passageIndex];
        int const to = passage.exit.sector, range = distance(bot.position, passage.midpoint);
        bool const newApproach = memory.approachFrom != from || memory.approachTo != to || range + 256 < memory.approachRange;
        if (newApproach || passage.moving || range > 2500 || decision.action)
        {
            memory.approachFrom = from;
            memory.approachTo = to;
            memory.approachRange = range;
            memory.approachClock = world.clock;
        }
        else if (world.clock - memory.approachClock > 4 * kTicRate)
        {
            auto const &room = world.rooms[from];
            for (size_t i = room.firstPassage; i < room.endPassage; ++i)
            {
                auto const &alternative = world.passages[i];
                if (alternative.exit.sector == to || alternative.hazardous || !passable(bot, alternative, bot.underwater))
                    continue;
                // There is another exit. Replan without this approach for long enough to leave the bottleneck.
                memory.blockedFrom = from;
                memory.blockedTo = to;
                memory.blockedUntil = world.clock + 10 * kTicRate;
                break;
            }
            memory.approachClock = world.clock;
        }
    }
    else
        memory.approachFrom = -1;
    if (!fighting && !defending && passageIndex >= 0 && desired == waypointBearing)
    {
        auto const &passage = world.passages[passageIndex];
        int const probe = ((desired + 64) & 2047) / (2048 / DirectionCount);
        bool const blockedOpening = !passage.closed && !passage.link && bot.mobility[probe] < 720;
        if ((decision.action || blockedOpening) && distance(bot.position, passage.midpoint) < 1260)
        {
            // A thin door just beyond an open portal can block the actor before it reaches its own sector.
            decision.probeDoorBearing = desired;
            if (bot.usableDoorBearing >= 0 && std::abs(angleDelta(desired, bot.usableDoorBearing)) < 64)
            {
                decision.action = true;
                decision.retreatAfterUse = bot.retreatAfterUse;
            }
        }
    }
    if (world.clock < bot.recentDoorAction.clock + bot.recentDoorAction.retreat.duration)
    {
        desired = bot.recentDoorAction.retreat.bearing;
        decision.action = false;
        decision.jump = false;
        decision.boots = false;
    }
    int plannedSector = -1;
    if (!ready && passageIndex >= 0 && desired == waypointBearing)
    {
        auto const &passage = world.passages[passageIndex];
        if (distance(bot.position, passage.midpoint) > 1600) plannedSector = passage.exit.sector;
    }
    decision.move = chooseDirection(world, bot, desired, playerBit, plannedSector);
    if (!fighting && !defending)
        decision.face = decision.action ? desired : decision.move;
    if (!ready && !defending && selectedHealth && recoverySector < 0 && waypointBearing == desired
        && !decision.action && !decision.revive && decision.probeDoorBearing < 0 && !decision.dropMine
        && visibleEnemy && enemyRange < 6500 && memory.underFireUntil > 0 && world.clock < memory.underFireUntil + kTicRate
        && hasWeapon(bot, bot.weapon) && (bot.weapon == kWeaponTesla || (bot.weapon == kWeaponTommy && !visibleEnemy->reflectsShots)))
    {
        int const probe = ((decision.move + 64) & 2047) / (2048 / DirectionCount);
        int const away = angle(bot.position.x - visibleEnemy->position.x, bot.position.y - visibleEnemy->position.y);
        if (std::abs(angleDelta(decision.move, waypointBearing)) <= 256 && std::abs(angleDelta(decision.move, away)) <= 512
            && bot.mobility[probe] >= 320 && !bot.hazardousMobility[probe])
        {
            // Hold the existing retreat and use the gun already in hand as the attacker falls behind.
            auto counterattack = decision;
            counterattack.weapon = bot.weapon;
            aimAt(world, bot, *visibleEnemy, playerBit, counterattack);
            if (counterattack.fire)
            {
                counterattack.defensiveFire = counterattack.recoveryFire = true;
                decision = counterattack;
            }
        }
    }
    return decision;
}

Decisions decide(const Snapshot &world)
{
    Decisions result;
    result.clock = world.clock;
    for (int slot = 0; slot < kMaxPlayers; ++slot)
        result.bots[slot] = decideBot(world, slot);
    return result;
}

NetBotWorker<Snapshot, Decisions> worker(decide);
Decisions lastDecisions;
std::array<DoorAction, kMaxPlayers> recentDoorActions;
uint16_t activeMask = 0;
int nextDecisionClock = 0;

bool isMirrorBoundary(const walltype &edge)
{
    int const mirrorTile = edge.type == kWallStack ? edge.overpicnum : edge.picnum;
    return (edge.cstat & CSTAT_WALL_1WAY) && mirrorTile >= mirrorPicStart && mirrorTile < mirrorPicEnd;
}

bool solidMoverFor(const Room &room, const Bot &bot)
{
    // A rotating or translating panel remains an obstruction when its opening is smaller than the actor.
    return room.horizontalMover && room.clearance < bot.height;
}

bool sharesOpening(int wallId, int next)
{
    if (unsigned(wallId) >= unsigned(numwalls)) return false;
    auto const &edge = wall[wallId];
    return edge.nextsector == next && !(edge.cstat & CSTAT_WALL_BLOCK) && !isMirrorBoundary(edge);
}

int openingWidth(int wallId, int next, int width)
{
    constexpr int MinimumWidth = 256;
    if (width >= MinimumWidth || !sharesOpening(wallId, next)) return width;
    // Map editors may split an open curve into individual segments narrower than an actor.
    int edge = wall[wallId].point2;
    for (int count = 0; count < 16 && edge != wallId && sharesOpening(edge, next) && width < MinimumWidth; ++count)
    {
        auto const &start = wall[edge];
        if (unsigned(start.point2) >= unsigned(numwalls)) break;
        auto const &end = wall[start.point2];
        width += distance(end.x - start.x, end.y - start.y);
        edge = start.point2;
    }
    if (edge == wallId || width >= MinimumWidth) return width;
    int const forwardLimit = edge;
    edge = lastwall(wallId);
    for (int count = 0; count < 16 && edge != wallId && edge != forwardLimit && sharesOpening(edge, next) && width < MinimumWidth; ++count)
    {
        auto const &start = wall[edge];
        if (unsigned(start.point2) >= unsigned(numwalls)) break;
        auto const &end = wall[start.point2];
        width += distance(end.x - start.x, end.y - start.y);
        edge = lastwall(edge);
    }
    return width;
}

void addPassage(Snapshot &world, int sectorId, int wallId)
{
    auto const &edge = wall[wallId];
    int const next = edge.nextsector;
    if (unsigned(next) >= unsigned(numsectors) || unsigned(edge.point2) >= unsigned(numwalls))
        return;
    if (isMirrorBoundary(edge))
    {
        world.rooms[sectorId].hasMirror = true;
        return;
    }
    auto const &end = wall[edge.point2];
    int const dx = end.x - edge.x, dy = end.y - edge.y;
    int const width = distance(dx, dy);
    if (!width || openingWidth(wallId, next, width) < 256)
        return;
    int const x = edge.x + dx / 2, y = edge.y + dy / 2;
    int const hereFloor = getflorzofslope(sectorId, x, y);
    int const thereFloor = getflorzofslope(next, x, y);
    int const ceiling = std::max(getceilzofslope(sectorId, x, y), getceilzofslope(next, x, y));
    int const clearance = std::min(hereFloor, thereFloor) - ceiling;
    int const offset = width < 256 ? 128 : std::min(400, width / 4);
    int exitX = x + dy * offset / width, exitY = y - dx * offset / width;
    if (inside(exitX, exitY, next) != 1)
    {
        exitX = 2 * x - exitX;
        exitY = 2 * y - exitY;
    }
    if (inside(exitX, exitY, next) != 1)
    {
        exitX = x;
        exitY = y;
    }
    Passage passage;
    passage.midpoint = {x, y, hereFloor, sectorId};
    passage.exit = {exitX, exitY, thereFloor, next};
    passage.step = hereFloor - thereFloor;
    passage.clearance = clearance;
    passage.closed = (edge.cstat & CSTAT_WALL_BLOCK) || clearance < 2304;
    passage.hazardous = world.rooms[next].hazardous
        || (!world.rooms[next].waterLanding && passage.step < -DangerousDrop);
    bool wallOperator = false;
    if (edge.extra > 0 && edge.extra < kMaxXWalls)
    {
        auto const &trigger = xwall[edge.extra];
        if (trigger.triggerPush)
        {
            wallOperator = true;
            passage.usable = !trigger.locked;
            passage.key = trigger.key;
        }
    }
    // Use checks the wall, then the sector across it, then the current sector.
    for (int const side : {next, sectorId})
    {
        if (wallOperator) break;
        int const extra = sector[side].extra;
        if (extra <= 0 || extra >= kMaxXSectors)
            continue;
        auto const &trigger = xsector[extra];
        if (!(side == sectorId ? trigger.Push : trigger.Wallpush)) continue;
        passage.usable = !trigger.locked;
        passage.key = trigger.Key;
        passage.moving = world.rooms[side].moving;
        if (passage.usable && sector[side].type == kSectorZMotion && passage.step > MaxNormalJump)
            passage.closed = true;
        break;
    }
    if (passage.usable && passage.step > MaxBootJump)
        passage.closed = true;
    world.passages.push_back(passage);
}

void addSectorLink(Snapshot &world, int sectorId, int marker, bool up)
{
    if (unsigned(marker) >= kMaxSprites)
        return;
    auto const &link = sprite[marker];
    int const destination = link.owner;
    if (unsigned(destination) >= kMaxSprites)
        return;
    auto const &exit = sprite[destination];
    if (unsigned(exit.sectnum) >= unsigned(numsectors) || exit.sectnum == sectorId)
        return;
    Passage passage;
    passage.midpoint = location(link);
    passage.exit = location(exit);
    passage.clearance = MaxBootJump;
    passage.step = -4096;
    if (up)
    {
        int const seam = link.type == kMarkerLowLink ? link.z : getceilzofslope(sectorId, link.x, link.y);
        passage.midpoint.z = seam;
        passage.step = std::max(1, getflorzofslope(sectorId, link.x, link.y) - seam);
        passage.swimLink = world.rooms[sectorId].submerged || link.type == kMarkerLowWater || link.type == kMarkerLowGoo;
    }
    passage.link = true;
    passage.hazardous = world.rooms[exit.sectnum].hazardous;
    world.passages.push_back(passage);
}

void captureMap(Snapshot &world)
{
    world.rooms.resize(numsectors);
    world.passages.reserve(numwalls / 2);
    for (int i = 0; i < gBusyCount; ++i)
    {
        auto const &motion = gBusy[i];
        int const s = motion.at0;
        if (unsigned(s) >= unsigned(numsectors) || !motion.at4) continue;
        int const extra = sector[s].extra;
        if (world.modern && extra > 0 && extra < kMaxXSectors && xsector[extra].unused1) continue;
        world.rooms[s].moving = true;
    }
    for (int s = 0; s < numsectors; ++s)
    {
        int const extra = sector[s].extra;
        auto &room = world.rooms[s];
        room.hazardous = tileGetSurfType(s, 0x4000) == kSurfLava;
        room.horizontalMover = sector[s].type >= kSectorPath && sector[s].type <= kSectorRotate;
        room.clearance = sector[s].floorz - sector[s].ceilingz;
        int const link = gUpperLink[s];
        room.waterLanding = unsigned(link) < kMaxSprites
            && (sprite[link].type == kMarkerUpWater || sprite[link].type == kMarkerUpGoo);
        if (extra <= 0 || extra >= kMaxXSectors) continue;
        auto const &properties = xsector[extra];
        bool const damage = sector[s].type == kSectorDamage || properties.damageType > 0;
        bool const disabled = world.modern && sector[s].type == kSectorDamage && !properties.state;
        room.hazardous |= damage && !disabled;
        room.submerged = properties.Underwater;
        room.waterLanding |= room.submerged;
    }
    for (int s = 0; s < numsectors; ++s)
    {
        auto &room = world.rooms[s];
        room.firstPassage = world.passages.size();
        for (int w = sector[s].wallptr, end = w + sector[s].wallnum; w < end; ++w)
            addPassage(world, s, w);
        addSectorLink(world, s, gUpperLink[s], false);
        addSectorLink(world, s, gLowerLink[s], true);
        room.endPassage = world.passages.size();
    }
}

void capturePickup(Snapshot &world, int index, bool respawning)
{
    auto const &item = sprite[index];
    if (unsigned(item.sectnum) >= unsigned(numsectors) || (!respawning && (item.flags & 32)))
        return;
    Pickup pickup;
    pickup.position = location(item);
    pickup.sprite = index;
    pickup.type = item.type;
    pickup.respawning = respawning;
    if (item.type >= kItemWeaponBase && item.type < kItemWeaponMax)
    {
        auto const &info = gWeaponItemData[item.type - kItemWeaponBase];
        if (info.type <= kWeaponPitchfork || info.type >= kWeaponMax)
            return;
        pickup.weapon = info.type;
        pickup.ammo = info.ammoType;
        pickup.amount = info.count;
        pickup.weaponsStay = actGetRespawnTime(&sprite[index]) == 0;
    }
    else if (item.type >= kItemAmmoBase && item.type < kItemAmmoMax)
    {
        auto const &info = gAmmoItemData[item.type - kItemAmmoBase];
        if (!info.count)
            return;
        pickup.weapon = info.weaponType;
        pickup.ammo = info.type;
        pickup.amount = info.count;
    }
    else if (item.type >= kItemBase && item.type < kItemMax)
    {
        int const type = item.type - kItemBase;
        pickup.pack = gItemData[type].packSlot;
        pickup.limit = gPowerUpInfo[type].maxTime << 4;
        pickup.amount = gPowerUpInfo[type].bonusTime;
    }
    else return;
    if (pickup.ammo >= 0)
        pickup.limit = gAmmoInfo[pickup.ammo].max;
    world.pickups.push_back(pickup);
}

bool crossesMirror(const spritetype &actor, int x, int y)
{
    auto const &room = sector[actor.sectnum];
    double const dx = double(x) - actor.x, dy = double(y) - actor.y;
    for (int w = room.wallptr, end = w + room.wallnum; w < end; ++w)
    {
        auto const &edge = wall[w];
        if (!isMirrorBoundary(edge) || unsigned(edge.point2) >= unsigned(numwalls)) continue;
        auto const &other = wall[edge.point2];
        double const wx = double(other.x) - edge.x, wy = double(other.y) - edge.y;
        double const denom = dx * wy - dy * wx;
        if (!denom) continue;
        double const ax = double(edge.x) - actor.x, ay = double(edge.y) - actor.y;
        double const alongMove = (ax * wy - ay * wx) / denom;
        double const alongWall = (ax * dy - ay * dx) / denom;
        if (alongMove >= 0 && alongMove <= 1 && alongWall >= 0 && alongWall <= 1) return true;
    }
    return false;
}

void captureMobility(const Snapshot &world, Bot &bot, spritetype &actor, int top, int bottom)
{
    auto const cstat = actor.cstat;
    actor.cstat &= ~(CSTAT_SPRITE_BLOCK | CSTAT_SPRITE_BLOCK_HITSCAN);
    int const floor = getflorzofslope(actor.sectnum, actor.x, actor.y);
    auto const &currentRoom = world.rooms[actor.sectnum];
    bool const roomHasMirror = currentRoom.hasMirror;
    for (size_t i = currentRoom.firstPassage; i < currentRoom.endPassage; ++i)
    {
        auto const &passage = world.passages[i];
        bot.nearSolidMover |= solidMoverFor(world.rooms[passage.exit.sector], bot) && distance(bot.position, passage.midpoint) < 2250;
    }
    int const clipWidth = actor.clipdist << 2, ceilingSpace = (actor.z - top) / 4, floorSpace = (bottom - actor.z) / 4;
    for (int i = 0; i < DirectionCount; ++i)
    {
        int const direction = i * 2048 / DirectionCount;
        int const dx = mulscale30(ProbeDistance, Cos(direction));
        int const dy = mulscale30(ProbeDistance, Sin(direction));
        int x = actor.x, y = actor.y, z = actor.z, sect = actor.sectnum;
        ClipMove(&x, &y, &z, &sect, dx, dy, clipWidth, ceilingSpace, floorSpace, CLIPMASK0);
        bot.mobility[i] = std::max(0, ((x - actor.x) * dx + (y - actor.y) * dy) / ProbeDistance);
        bot.mobilitySector[i] = sect;
        if (unsigned(sect) < world.rooms.size())
        {
            auto const &room = world.rooms[sect];
            bool const dryDrop = sect != actor.sectnum && !room.waterLanding && getflorzofslope(sect, x, y) - floor > DangerousDrop;
            bot.hazardousMobility[i] = room.hazardous || dryDrop || (roomHasMirror && crossesMirror(actor, x, y));
        }
        if (!bot.nearSolidMover || bot.hazardousMobility[i]) continue;
        // The native player applies a second clearance check even in an ordinary room.
        // Sample along the step near a solid mover so a long ray cannot overstep a pinch point.
        for (int const step : {160, 320, 640, ProbeDistance})
        {
            int sampleX = actor.x, sampleY = actor.y, sampleZ = actor.z, sampleSector = actor.sectnum;
            ClipMove(&sampleX, &sampleY, &sampleZ, &sampleSector, dx * step / ProbeDistance, dy * step / ProbeDistance,
                clipWidth, ceilingSpace, floorSpace, CLIPMASK0);
            int16_t pushedSector = sampleSector;
            if (sampleSector < 0 || pushmove_old(&sampleX, &sampleY, &sampleZ, &pushedSector, clipWidth,
                                                   ceilingSpace, floorSpace, CLIPMASK0) == -1)
            {
                bot.hazardousMobility[i] = true;
                break;
            }
        }
    }
    actor.cstat = cstat;
}

bool usableDoorAhead(const Snapshot &world, const PLAYER &player, const Bot &bot, int bearing, DoorRetreat &retreat)
{
    // Sample the same wall and sector operators as the ordinary use ray. Executing ActionScan
    // here could push another actor, so leave the actual interaction to normal player input.
    HITINFO const saved = gHitInfo;
    int const result = HitScan(player.pSprite, player.zView, Cos(bearing) >> 16, Sin(bearing) >> 16,
                               player.slope, 0x10000040, 0);
    HITINFO const hit = gHitInfo;
    gHitInfo = saved;
    if ((result != 0 && result != 4) || unsigned(hit.hitwall) >= unsigned(numwalls)
        || distance(bot.position.x - hit.hitx, bot.position.y - hit.hity) >= 1024)
        return false;
    auto const &edge = wall[hit.hitwall];
    if (edge.extra > 0 && edge.extra < kMaxXWalls && xwall[edge.extra].triggerPush)
    {
        auto const &control = xwall[edge.extra];
        return !control.locked && !control.isTriggered && (!control.key || (bot.keys & (1u << control.key)));
    }
    int const next = edge.nextsector;
    if (unsigned(next) >= world.rooms.size() || world.rooms[next].moving)
        return false;
    int const extra = sector[next].extra;
    if (extra <= 0 || extra >= kMaxXSectors)
        return false;
    auto const &control = xsector[extra];
    if (!control.Wallpush || control.locked || control.isTriggered || (control.Key && !(bot.keys & (1u << control.Key))))
        return false;
    if (solidMoverFor(world.rooms[next], bot) && unsigned(edge.point2) < unsigned(numwalls))
    {
        auto const &end = wall[edge.point2];
        int const dx = end.x - edge.x, dy = end.y - edge.y;
        int64_t const side = int64_t(dx) * (bot.position.y - edge.y) - int64_t(dy) * (bot.position.x - edge.x);
        // Back away across the panel's normal so in-plane motion cannot take the player into its hinge.
        retreat.bearing = side > 0 ? angle(-dy, dx) : side < 0 ? angle(dy, -dx) : (bearing + 1024) & 2047;
        int const tenths = control.state ? control.busyTimeB : control.busyTimeA;
        retreat.duration = std::max(3, std::min(12, tenths)) * kTicRate / 10 + kTicsPerFrame * 2;
    }
    return true;
}

void captureBot(const Snapshot &world, Bot &bot, int slot)
{
    auto const &player = gPlayer[slot];
    if (!player.pSprite || !player.pXSprite || unsigned(player.nSprite) >= kMaxSprites
        || unsigned(player.pSprite->sectnum) >= unsigned(numsectors))
        return;
    auto &actor = *player.pSprite;
    bot.position = location(actor);
    bot.sprite = player.nSprite;
    bot.health = player.pXSprite->health;
    bot.spectator = netCoopPlayerIsSpectator(slot) || netCoopPlayerIsDowned(slot);
    if (bot.health <= 0 || bot.spectator)
        return;
    bot.team = player.teamId & 3;
    bot.weapon = player.curWeapon;
    bot.nextWeapon = player.nextWeapon;
    bot.angle = actor.ang;
    bot.zWeapon = player.zWeapon;
    bot.underwater = player.isUnderwater;
    bot.shrink = player.lifeMode == kModeHumanShrink;
    bot.recentDoorAction = recentDoorActions[slot];
    std::copy(std::begin(player.armor), std::end(player.armor), bot.armor.begin());
    std::copy(std::begin(player.ammoCount), std::end(player.ammoCount), bot.ammo.begin());
    if (gInfiniteAmmo) bot.ammo.fill(1000);
    for (int i = 0; i < kPackMax; ++i)
        bot.packs[i] = player.packSlots[i].curAmount;
    for (int i = 0; i < kWeaponMax; ++i)
        if (player.hasWeapon[i]) bot.weapons |= 1u << i;
    for (size_t i = 0; i < ARRAY_SIZE(player.hasKey); ++i)
        if (player.hasKey[i]) bot.keys |= 1u << i;
    bot.trapAmmo = player.ammoCount[WeaponAmmo[kWeaponProxyTNT]];
    int top, bottom;
    GetSpriteExtents(&actor, &top, &bottom);
    bot.height = bottom - top;
    bot.feetOffset = bottom - actor.z;
    auto const &previous = lastDecisions.bots[slot];
    if (previous.sprite == bot.sprite)
    {
        bot.memory = previous.memory;
        if (previous.probeDoorBearing >= 0 && usableDoorAhead(world, player, bot, previous.probeDoorBearing, bot.retreatAfterUse))
            bot.usableDoorBearing = previous.probeDoorBearing;
    }
    captureMobility(world, bot, actor, top, bottom);
}

unsigned captureVisibility(const Snapshot &world, const Point &position, int spriteId)
{
    unsigned result = 0;
    for (int slot = 0; slot < kMaxPlayers; ++slot)
    {
        auto const &bot = world.bots[slot];
        if (bot.sprite < 0 || bot.sprite == spriteId || bot.health <= 0 || bot.spectator
            || distance(bot.position, position) > 40000)
            continue;
        if (cansee(bot.position.x, bot.position.y, bot.zWeapon, bot.position.sector,
                   position.x, position.y, position.z, position.sector))
            result |= 1u << slot;
    }
    return result;
}

Point targetCenter(const spritetype &target)
{
    int top, bottom;
    GetSpriteExtents(&target, &top, &bottom);
    return {target.x, target.y, top + (bottom - top) / 2, target.sectnum};
}

void captureTargets(Snapshot &world)
{
    for (int index = headspritestat[kStatDude]; index >= 0; index = nextspritestat[index])
    {
        auto const &actor = sprite[index];
        if ((actor.flags & 32) || actor.extra <= 0 || actor.extra >= kMaxXSprites
            || unsigned(actor.sectnum) >= unsigned(numsectors))
            continue;
        int const slot = playerSlotFromSpriteType(actor.type);
        if (slot < 0 && world.gameType != kGameTypeCoop)
            continue;
        bool const downed = slot >= 0 && netCoopPlayerIsDowned(slot);
        if ((!downed && xsprite[actor.extra].health <= 0) || (slot >= 0 && netCoopPlayerIsSpectator(slot)))
            continue;
        Target target;
        target.position = targetCenter(actor);
        target.sprite = index;
        target.player = slot;
        target.team = slot >= 0 ? gPlayer[slot].teamId & 3 : -1;
        target.downed = downed;
        target.reflectsShots = slot >= 0 && powerupCheck(&gPlayer[slot], kPwUpReflectShots);
        target.vx = xvel[index] >> 12;
        target.vy = yvel[index] >> 12;
        target.vz = zvel[index] >> 8;
        target.visible = captureVisibility(world, target.position, index);
        world.targets.push_back(target);
    }
    for (int index = headspritestat[kStatThing]; index >= 0; index = nextspritestat[index])
    {
        auto const &actor = sprite[index];
        if (actor.type != kThingArmedProxBomb || (actor.flags & 32)
            || unsigned(actor.sectnum) >= unsigned(numsectors))
            continue;
        Mine mine;
        mine.position = location(actor);
        mine.owner = actOwnerIdToSpriteId(actor.owner);
        mine.visible = captureVisibility(world, mine.position, index);
        world.mines.push_back(mine);
    }
}

Snapshot captureWorld(int clock, uint16_t mask)
{
    Snapshot snapshot;
    snapshot.clock = clock;
    snapshot.gameType = gGameOptions.nGameType;
#ifdef NOONE_EXTENSIONS
    snapshot.modern = gModernMap;
#endif
    snapshot.projectileSpeeds[kWeaponFlare] = missileInfo[kMissileFlareRegular - kMissileBase].velocity >> 12;
    snapshot.projectileSpeeds[kWeaponNapalm] = missileInfo[NapalmMissile].velocity >> 12;
    snapshot.projectileSpeeds[kWeaponTesla] = missileInfo[kMissileTeslaRegular - kMissileBase].velocity >> 12;
    snapshot.projectileSpeeds[kWeaponLifeLeech] = missileInfo[kMissileLifeLeechRegular - kMissileBase].velocity >> 12;
    captureMap(snapshot);
    for (int slot = 0; slot < kMaxPlayers; ++slot)
        if (mask & (1u << slot)) captureBot(snapshot, snapshot.bots[slot], slot);
    for (int index = headspritestat[kStatItem]; index >= 0; index = nextspritestat[index])
        capturePickup(snapshot, index, false);
    for (int index = headspritestat[kStatRespawn]; index >= 0; index = nextspritestat[index])
        if (sprite[index].type == kItemArmorSuper)
            capturePickup(snapshot, index, true);
    captureTargets(snapshot);
    return snapshot;
}

bool napalmPathClear(const Point &start, const Point &end)
{
    return cansee(start.x, start.y, start.z, start.sector, end.x, end.y, end.z, end.sector, CLIPMASK0 & 0xffff);
}

bool findNapalmFloorAim(const Point &muzzle, const Point &target, const Point &lead, Point &impact)
{
    int sectorId = target.sector;
    if (!FindSector(lead.x, lead.y, target.z, &sectorId) || (sector[sectorId].floorstat & 1)
        || gUpperLink[sectorId] >= 0)
        return false;

    int32_t ceilingZ, floorZ;
    getzsofslope(sectorId, lead.x, lead.y, &ceilingZ, &floorZ);
    if (floorZ - ceilingZ < 2)
        return false;
    Point const predicted {lead.x, lead.y, ClipRange(lead.z, ceilingZ + 1, floorZ - 1), sectorId};
    int const splashHeight = explodeInfo[kExplosionNapalm].radius << 8;
    if (floorZ - predicted.z >= splashHeight || !napalmPathClear(target, predicted))
        return false;

    // Test a point just above the floor so the surface itself cannot block the sight check.
    Point const floor {lead.x, lead.y, floorZ - 1, sectorId};
    if (!napalmPathClear(muzzle, floor))
        return false;
    impact = {floor.x, floor.y, floorZ, floor.sector};
    return true;
}

bool napalmTrajectory(spritetype &actor, const Point &muzzle, const Point &aim, Point &impact, int &hitSprite)
{
    int const dx = aim.x - muzzle.x, dy = aim.y - muzzle.y;
    if (distance(dx, dy) <= NapalmClearance)
        return false;

    // Include blocking sprites as well as geometry, as the moving fireball does.
    auto const cstat = actor.cstat;
    actor.cstat &= ~(CSTAT_SPRITE_BLOCK | CSTAT_SPRITE_BLOCK_HITSCAN);
    vec3_t const origin {muzzle.x, muzzle.y, muzzle.z};
    hitdata_t hit {};
    int const result = hitscan(&origin, muzzle.sector, dx, dy, aim.z - muzzle.z, &hit, CLIPMASK0);
    actor.cstat = cstat;
    if (result < 0)
        return false;

    impact = aim;
    hitSprite = -1;
    if (unsigned(hit.sect) < unsigned(numsectors))
    {
        Point const contact {hit.xyz.x, hit.xyz.y, hit.xyz.z, hit.sect};
        if (distance(muzzle, contact) <= distance(dx, dy))
        {
            impact = contact;
            hitSprite = hit.sprite;
        }
    }
    return distance(muzzle, impact) > NapalmClearance
        && CheckProximityPoint(impact.x, impact.y, impact.z, aim.x, aim.y, aim.z, explodeInfo[kExplosionNapalm].radius);
}

bool liveNapalmAim(const PLAYER &player, const spritetype &target, int &face, int &look)
{
    auto &actor = *player.pSprite;
    if (unsigned(actor.sectnum) >= unsigned(numsectors) || unsigned(target.sectnum) >= unsigned(numsectors)
        || (target.flags & 32) || target.extra <= 0 || target.extra >= kMaxXSprites || xsprite[target.extra].health <= 0)
        return false;

    Point const muzzle {actor.x, actor.y, player.zWeapon, actor.sectnum};
    Point const center = targetCenter(target);
    int const index = target.index;
    double const vx = xvel[index] / 4096., vy = yvel[index] / 4096., vz = zvel[index] / 256.;
    double const speed = missileInfo[NapalmMissile].velocity / 4096.;
    double const time = netBotInterceptTime(center.x - muzzle.x, center.y - muzzle.y, vx, vy, speed, kTicsPerSec);
    Point lead {center.x + int(std::lround(vx * time)), center.y + int(std::lround(vy * time)),
        center.z + int(std::lround(vz * time)), center.sector};
    Point aim, impact;
    int hitSprite;
    bool const floorShot = findNapalmFloorAim(muzzle, center, lead, aim)
        && napalmTrajectory(actor, muzzle, aim, impact, hitSprite);
    if (!floorShot)
    {
        if (!FindSector(lead.x, lead.y, lead.z, &lead.sector) || !napalmPathClear(center, lead))
            lead = center;
        aim = napalmPathClear(muzzle, lead) ? lead : center;
        if (!napalmPathClear(muzzle, aim) || !napalmTrajectory(actor, muzzle, aim, impact, hitSprite))
            return false;
    }

    int const impactRange = distance(muzzle, impact);
    if (gGameOptions.nGameType == kGameTypeCoop || gGameOptions.nGameType == kGameTypeTeams)
    {
        for (int p = connecthead; p >= 0; p = connectpoint2[p])
        {
            auto const &ally = gPlayer[p];
            if (p == player.nPlayer || !ally.pSprite || !ally.pXSprite || (ally.pSprite->flags & 32)
                || unsigned(ally.pSprite->sectnum) >= unsigned(numsectors)
                || netCoopPlayerIsSpectator(p) || (ally.pXSprite->health <= 0 && !netCoopPlayerIsDowned(p))
                || (gGameOptions.nGameType == kGameTypeTeams && (ally.teamId & 3) != (player.teamId & 3)))
                continue;
            Point const allyCenter = targetCenter(*ally.pSprite);
            if (hitSprite == ally.nSprite
                || CheckProximity(ally.pSprite, impact.x, impact.y, impact.z, impact.sector, NapalmClearance >> 4)
                || (distance(muzzle, allyCenter) < impactRange && segmentDistance(muzzle, impact, allyCenter) < 400
                    && napalmPathClear(muzzle, allyCenter)))
                return false;
        }
    }

    int const dx = aim.x - muzzle.x, dy = aim.y - muzzle.y;
    double const range = std::hypot(dx, dy);
    // actFireMissile places the projectile ahead of the shooter along the aim angle.
    int const muzzleOffset = (missileInfo[NapalmMissile].clipDist + actor.clipdist) * 4;
    face = angle(dx, dy);
    look = aimLook(floorShot ? range - muzzleOffset : range, aim.z - muzzle.z);
    return true;
}
}

void netBotUpdate(uint16_t botMask)
{
    if (botMask != activeMask)
    {
        worker.reset();
        lastDecisions = {};
        recentDoorActions = {};
        nextDecisionClock = 0;
        activeMask = botMask;
    }
    if (!activeMask || !numsectors)
        return;
    worker.take(lastDecisions);
    int const clock = int(gFrameClock);
    if (clock >= nextDecisionClock)
    {
        worker.submit(captureWorld(clock, activeMask));
        nextDecisionClock = clock + DecisionInterval;
    }
}

GINPUT netBotInput(int slot)
{
    GINPUT input = {};
    auto const &player = gPlayer[slot];
    if (!player.pSprite || !player.pXSprite || netCoopPlayerIsSpectator(slot))
        return input;
    if (player.pXSprite->health <= 0 || netCoopPlayerIsDowned(slot))
    {
        recentDoorActions[slot] = {};
        input.keyFlags.action = true;
        return input;
    }
    auto const &decision = lastDecisions.bots[slot];
    if (decision.sprite != player.nSprite || int(gFrameClock) - lastDecisions.clock > kTicRate / 2)
        return input;

    int face = decision.face, look = decision.look;
    bool const targetStillPresent = unsigned(decision.target) < kMaxSprites && sprite[decision.target].statnum == kStatDude;
    bool fire = decision.fire;
    if (fire && targetStillPresent && decision.weapon == player.curWeapon && decision.weapon == kWeaponNapalm)
        fire = liveNapalmAim(player, sprite[decision.target], face, look);
    if (fire && targetStillPresent && decision.weapon == player.curWeapon
        && (decision.weapon == kWeaponShotgun || decision.weapon == kWeaponTommy))
    {
        auto const &target = sprite[decision.target];
        int const dx = target.x - player.pSprite->x, dy = target.y - player.pSprite->y;
        int const range = distance(dx, dy);
        int const liveAimRange = decision.weapon == kWeaponTommy ? 12000 : 6900;
        if (target.sectnum == decision.targetSector && range < liveAimRange)
        {
            int top, bottom;
            GetSpriteExtents(&target, &top, &bottom);
            int const targetZ = top + (bottom - top) / 2;
            // Keep the worker's target and weapon. At medium range, refresh aim only along a live sight line.
            if (range < 5200 || cansee(player.pSprite->x, player.pSprite->y, player.zWeapon, player.pSprite->sectnum,
                                      target.x, target.y, targetZ, target.sectnum))
            {
                face = angle(dx, dy);
                look = int(std::lround(std::atan2(player.zWeapon - targetZ, std::max(1., 12.5 * std::hypot(dx, dy))) / RadiansPerAngle));
            }
        }
    }
    // Convert world-space steering to ordinary input using the current pose.
    int const turn = angleDelta(face, player.pSprite->ang);
    input.q16turn = fix16_from_int(std::max(-120, std::min(120, turn)));
    fix16_t const lookDelta = fix16_from_int(look) - player.q16look;
    input.q16mlook = std::max(-F16(24), std::min(F16(24), lookDelta / 8));

    int const clock = int(gFrameClock);
    auto &doorAction = recentDoorActions[slot];
    bool const useDoor = decision.action && std::abs(turn) < 96 && clock >= doorAction.clock + doorAction.retreat.duration
        && (clock + slot * kTicsPerFrame) % DoorUseInterval == 0;
    input.keyFlags.action = decision.revive || useDoor;
    if (useDoor && decision.retreatAfterUse.duration)
        doorAction = {decision.retreatAfterUse, clock};
    // Start the requested backoff on the Use frame while the worker is receiving the action.
    bool const startingRetreat = clock < doorAction.clock + doorAction.retreat.duration && lastDecisions.clock <= doorAction.clock;
    int const move = startingRetreat ? doorAction.retreat.bearing : decision.move;
    int const relative = angleDelta(move, player.pSprite->ang);
    input.forward = mulscale30(2048, Cos(relative));
    input.strafe = -mulscale30(2048, Sin(relative));
    input.syncFlags.run = true;
    input.useFlags.useJumpBoots = decision.boots && !player.packSlots[kPackJumpBoots].isActive;
    input.buttonFlags.jump = decision.jump && !input.useFlags.useJumpBoots && (!player.cantJump || player.isUnderwater);
    input.buttonFlags.crouch = decision.crouch;
    input.useFlags.useMedKit = decision.medkit && player.pXSprite->health < FullHealth;
    if (decision.weapon && decision.weapon != player.curWeapon && decision.weapon != player.nextWeapon)
        input.newWeapon = decision.weapon;
    fix16_t const lookTolerance = decision.weapon == kWeaponNapalm ? F16(12) : F16(22);
    bool const aligned = std::abs(turn) <= 24 && std::abs(lookDelta) < lookTolerance;
    if (fire && aligned && decision.weapon == player.curWeapon
        && (player.pXSprite->health >= FullHealth || decision.defensiveFire)
        && targetStillPresent)
    {
        if (decision.recoveryFire)
        {
            auto const &actor = *player.pSprite;
            auto const &target = sprite[decision.target];
            if (unsigned(target.sectnum) >= unsigned(numsectors) || target.extra <= 0
                || target.extra >= kMaxXSprites || xsprite[target.extra].health <= 0)
                return input;
            int top, bottom;
            GetSpriteExtents(&target, &top, &bottom);
            if (!cansee(actor.x, actor.y, player.zWeapon, actor.sectnum,
                        target.x, target.y, top + (bottom - top) / 2, target.sectnum))
                return input;
        }
        int const targetPlayer = playerSlotFromSpriteType(sprite[decision.target].type);
        if (reflectedWeapon(decision.weapon) && targetPlayer >= 0 && powerupCheck(&gPlayer[targetPlayer], kPwUpReflectShots))
            return input;
        // A loaded sawed-off can use armor-piercing double-barrel fire up close.
        bool const loadedDouble = decision.doubleBarrel && (player.weaponState == 3 || player.weaponState == 7);
        input.buttonFlags.shoot = !loadedDouble;
        input.buttonFlags.shoot2 = loadedDouble;
    }
    input.buttonFlags.shoot2 |= decision.dropMine && player.curWeapon == kWeaponProxyTNT
        && player.ammoCount[WeaponAmmo[kWeaponProxyTNT]] >= decision.memory.trapAmmo;
    return input;
}

void netBotReset()
{
    worker.reset();
    lastDecisions = {};
    recentDoorActions = {};
    activeMask = 0;
    nextDecisionClock = 0;
}
