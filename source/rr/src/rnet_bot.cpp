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
constexpr int MaxFailedPortals = 8;
constexpr int JumpRise = 40 << 8;
// At this input Duke covers roughly 560 map units by the apex of a jump.
constexpr int LedgeJumpSpeed = 50;
constexpr int LedgeRunUp = 560;
constexpr int DangerousDrop = 64 << 8;
constexpr int CrackSupply = 70000, ChargeSupply = 69000, RecallPlatform = -60000; // Supplies to open cracked walls and set off charges.
constexpr int RocketShot = 1; // Tag of a crack objective with room to use rockets.
constexpr int LongDrop = 72 << 8;
// A full jump raises the feet by about 70 units, and a ledge 20 units
// higher still counts as a step in the air.
constexpr int HighestJump = 88 << 8;
constexpr int DuctRise = 72 << 8; // The highest sill of a duct to jump into.
// Shallow water cuts a jump short.
constexpr int WaterClimb = 40 << 8;
// Bound a deliberate fall to a jetpack. Keep a health reserve for
// landing damage and a short run across the floor to collect it.
constexpr int JetpackDrop = 400 << 8;
constexpr int MaxSlimeCrossing = 4096;
constexpr uint32_t ControlRestTicks = 90 * TickRate;
constexpr int CrawlUnder = 26 << 8; // The lowest beam to crawl under.
constexpr unsigned RestockTicks = 300 * TickRate;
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
enum class Passage { Walk, Door, Transport, Dive, Surface, Fall, CrossSlime, LedgeJump, Bridge, Leap, Crane, Shrunk, WarpLift, Dash };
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
    bool lowEntry = false, covered = false;
    int ceiling = INT32_MIN;
    int walkway = -1; // Route across a winding bridge of sprites.
    bool needsPlatform = false, glass = false;
    bool crawl = false; // Too low to stand up on the way.
    bool hop = false; // Line up at pos, then walk straight over to arrival.
    vec3_t seam = pos;
    vec2_t span{}; // Half the extent of the wall, from the seam's middle.
};
struct Room
{
    vec3_t center;
    std::vector<Portal> portals;
    bool damaging = false, severeHazard = false, mirror = false, externalOperator = false, moving = false;
    bool water = false, shallow = false, fallArrival = false, deepPit = false, jetpackPit = false, warpShaft = false;
    bool hazardRim = false, concave = false, activeForcefield = false;
    bool flatSlime = false, crawlspace = false, platform = false;
    int activatorTag = 0, lockTag = 0, rotatingPanel = -1, ringTag = 0;
    bool turntable = false, doubleDoor = false;
    bool triggerOnly = false, lift = false, rotating = false, turning = false, warpLift = false;
    int train = -1;
    bool swept = false, sweptNow = false; // Solid trains cross this room, now if they are moving.
    int layout = -1; // Set where a rotating sector can narrow the way.
    int rim = -1; // Set where a walk along a drop comes to a dead end.
    int32_t deck = INT32_MAX; // Height of a grating that covers the whole room.
    bool onDeck(vec3_t const& p, int height) const { return deck != INT32_MAX && int64_t(p.z) + height <= int64_t(deck) + (16 << 8); }
    vec2_t divider{}, axis{};
    bool divided() const { return axis.x || axis.y; }
    bool side(vec3_t const& p) const
    {
        return (double(p.x) - divider.x) * axis.y > (double(p.y) - divider.y) * axis.x;
    }
    int64_t ceilingTravel = 0, floorTravel = 0;
    int64_t pistonRise = 0; // Up to the highest point of a stamping ceiling.
};
struct DoorControl
{
    vec3_t pos;
    int sprite, sector, tag, accessMask;
    bool unlocks;
};
enum class Task { Exit, Button, Card, Switch, Boss, Trigger, Shrinker, Crack, Supply, Jetpack, Charge };
enum class GateUse { Ordinary, DisableField, EnterTurntable, CallTurntable, LeaveTurntable, CallTrain, RideTrain, AwaitTrain, Disembark, WallSwitch, RaiseExit, AwaitExit };
struct Objective
{
    vec3_t pos, aim;
    int sector, sprite, tag, access;
    Task task;
    int priority = 0;
    GateUse gate = GateUse::Ordinary;
    bool latching = false; // Using this control again would undo it.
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
    bool losesTarget = false; // The current target is out of sight from there.
};
struct Threat
{
    vec3_t pos, velocity;
    int id, sector, health;
    bool visible, protectedTarget;
    uint32_t attackUntil = 0;
    bool stompable = false, boss = false, egg = false, miniboss = false, drone = false;
    bool shrinkable = false, commander = false, shrunk = false;
    bool shrinking = false, marked = false; // Hit by a shrink ray, or about to be.
    bool enforcer = false, pigcop = false, slime = false;
};
struct Tripwire
{
    vec3_t origin, end;
    int owner;
    int sprite = -1, sector = -1;
};
// A tripmine in sight. It can be set off with a bullet.
struct MineSight
{
    vec3_t pos{};
    int sprite = -1;
    bool exploding = false; // Already set off.
    bool safe = false;      // Out of its reach, or next to a corner to hide behind.
    bool bullet = false;    // Can a bullet hit it? Otherwise it takes an explosion.
    bool planned = false;
    bool dash = false; // Run through the beams instead.
    bool lift = false; // Ride out of reach of the explosions.
    vec3_t stand{}, shelter{}; // Shoot from here, then run over there.
};
// Clearing a group of tripmines which set each other off.
struct MineJob
{
    int target = -1;
    vec3_t pos{}, stand{}, shelter{};
    uint32_t hit = 0, searched = 0;
    bool dash = false, running = false, lift = false;
};
// Canisters or barrels which stand in the way. Shoot them from far away.
struct Barricade
{
    int sprite = -1;
    vec3_t pos{}, stand{}, next{}; // Where to shoot from, and the way there.
    uint32_t since = 0;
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
    bool raised = false; // Has to be jumped onto.
};
// The walls of a room and the points at which a walk around them can turn.
struct Layout
{
    std::vector<Boundary> outline;
    std::vector<vec3_t> bends;
    std::vector<int> group; // Bends connected by a player-wide walk.
    bool cliff = false;
};
// A ledge can run out where the wall behind it meets the edge, even though the
// sector goes on. Each such place splits the walls of the room into two sides.
// Solid sectors which keep turning around a pivot and sweep the room beside
// them, crushing whoever gets caught against a wall.
struct Carousel
{
    struct Blade { std::vector<vec2_t> outline; vec2_t pivot; int turn; }; // Angle per tick.
    int room = -1;
    std::vector<Blade> blades;
    std::vector<std::pair<vec3_t, vec3_t>> walls; // What stands still.
};
struct Rim
{
    struct Side
    {
        vec3_t a, b;
        uint64_t side = 0, both = 0; // One bit for each place.
    };
    std::vector<Side> walls;
    Side const& nearest(vec3_t const& p) const
    {
        Side const* best = &walls.front();
        double range = 1e18;
        for (auto const& w : walls)
        {
            double const x = double(w.b.x) - w.a.x, y = double(w.b.y) - w.a.y, u = double(p.x) - w.a.x, v = double(p.y) - w.a.y;
            if (x * v < y * u) continue; // Behind the wall.
            double const length2 = x * x + y * y, t = length2 > 0. ? std::min(1., std::max(0., (x * u + y * v) / length2)) : 0.;
            double const d = std::hypot(u - x * t, v - y * t);
            if (d < range) range = d, best = &w;
        }
        return *best;
    }
    bool connected(vec3_t const& p, vec3_t const& q) const
    {
        auto const& from = nearest(p);
        auto const& to = nearest(q);
        return !((from.side ^ to.side) & ~(from.both | to.both));
    }
};
enum class FirstLife { Active, DiedWithArmor, DiedWithoutArmor };

struct CornerTurn
{
    vec3_t first{}, second{};
    int sector = -1;
    uint32_t until = 0;
    bool rounded = false; // The first corner is behind us.
};

// Where the bot stood when it last saw the enemy it is hiding from.
struct Peek
{
    vec3_t pos{};
    int sector = -1, look = -1;
    uint32_t tick = 0;
};
// A battlelord or a commander hits hard at any distance. Only step out of
// cover to shoot, and let the ones which are too far away come closer.
struct Duel
{
    vec3_t cover{}, corner{}; // Out of sight, and the last place in sight.
    int look = -1, foe = -1;
    uint32_t seenAt = 0, waitingSince = 0, restUntil = 0, steppedOutAt = 0;
    bool active = false, hidden = false, stepOut = false, advance = false;
    bool deeper = false; // Out of sight, but not out of the line of fire yet.
};
// Fighting a small boss from the air. Get the weapon ready out of sight.
struct Hover
{
    vec3_t next{}, target{};
    uint32_t startedAt = 0;
    int weapon = -1;
    bool active = false, exposed = false;
};
// A place to fall back to on the way the bot came, out of sight of the enemies.
// They have to come through the opening one by one.
struct Holdout
{
    vec3_t pos{}, opening{}, next{};
    bool active = false, reached = false;
};
// Enemies are about to follow the bot around a corner. Greet them with a bomb.
struct Ambush
{
    vec3_t pos{};
    bool active = false, far = false;
};
struct BotState : Layout
{
    Ambush ambush;
    Holdout holdout;
    Duel duel;
    Hover hover;
    Barricade barricade;
    MineSight mine;
    Peek peek;
    bool reloading = false, canHide = false, noCover = false, farAmbush = false;
    bool launchBlocked = false; // There is no safe way to fire a rocket from here.
    CornerTurn turn;
    vec3_t pos;
    vec3_t drift{}; // Movement during the last tick.
    vec3_t trapPosition;
    std::array<MovementProbe, Directions> probes{};
    std::array<vec3_t, Directions> lanes{}; // How far the bot could run in a boss fight.
    std::array<int16_t, Directions> laneEnds{};
    bool hasLanes = false;
    ObstacleDetour detour;
    PanelApproach panel;
    DuctRoute duct;
    uint32_t enteredAt = 0;
    std::array<int, MaxFailedPortals> avoidPortals{{ -1, -1, -1, -1, -1, -1, -1, -1 }};
    std::vector<int> avoidObjectives, avoidPickups;
    std::vector<int> discovered;
    int known = 0, furthest = 0;
    uint32_t restocking = 0; // Time since it began to collect supplies for the next level.
    uint32_t age = 0; // Time since the bot came back to life.
    uint32_t lostWay = 0; // Time since the bot last knew where to go from here.
    std::vector<std::pair<int, uint32_t>> usedControls; // Tags with the tick of their latest use.
    std::array<int, MAX_WEAPONS> ammo{}, maxAmmo{};
    std::array<int, GET_MAX> inventory{};
    std::vector<Threat> threats;
    std::vector<std::pair<int, vec3_t>> alliesDown; // Sector and position.
    std::vector<vec3_t> nearbyPlayers;
    std::vector<int16_t> collectedWeapons;
    uint32_t token = 0, ownedWeapons = 0;
    int sprite = -1, sector = -1, angle = 0, kickback = 0, weapon = -1;
    int health = 0, maxHealth = 100, maxArmor = 100, step = 0, stuck = 0;
    int air = 0; // Ticks left to hold the breath underwater.
    int trapMount = -1, armedMines = 0, accessMask = 0;
    int shore = -1;
    int enteredFrom = -1, jumpTo = -1, jumpSpeed = 0, surfaceSpeed = 0, cornerPortal = -1, turningTo = -1, shrunkFor = -1, crossing = -1, patrol = -1, dashTo = -1, headingFor = -1, fetching = -1;
    bool trainDue = false;
    vec3_t landing{}, corner{};
    int pendingControl = -1, engagedTarget = -1;
    int lastTrain = -1;
    std::vector<std::pair<int, uint32_t>> rides; // Train tags with the tick they were last ridden, since the last progress.
    FirstLife firstLife = FirstLife::Active;
    bool lastLife = false, blockedLanding = false;
    bool scavengeForBoss = false, bossNearby = false, seekCover = false;
    bool bossFight = false; // The boss is in sight or was a moment ago.
    bool grounded = false, standingClearance = false;
    bool unsupported = false;
    bool cautious = false;
    bool riding = false;
    bool hasTrapPosition = false;
    uint32_t crossingUntil = 0;
    bool idle = false; // Nothing left to do for a few seconds.
    bool outOfIdeas = false, shrunk = false, jetpack = false, underwater = false, surfaceWater = false;
    bool down = false, out = false, shielded = false, exiting = false, thrown = false;
    bool windingUp = false, inFlight = false, underFire = false; // About to throw a pipebomb.
    bool desperate = false; // Take any way out, even a deadly drop.
    bool fleeing = false; // Already on the run from a boss.
    vec3_t bossRefuge{};
    bool standGround = false; // Running from the boss has led nowhere.
    bool fuse = false; // Canisters around the bot are about to blow up.
    vec3_t fuseEscape{};
    uint16_t blastWays = 0; // Directions which lead into an explosion to come.
    int shelterSector = -1; // Nearest place out of reach of the bot's own pipebomb.
    vec3_t shelter{};
};
// A swinging door which stands inside a single room, e.g. to a cubicle.
struct InnerDoor
{
    vec3_t hinge, latch, sides[2]; // Places next to the latch, outside the sweep of the leaf.
    bool clear[2]; // Is there room to stand in these places?
    int room, leaf;
    bool open, moving;
};
// A spot next to a room swept by solid trains, out of their way.
struct Refuge { vec3_t pos; int room, host, wallNum; };
struct Snapshot
{
    std::vector<Room> rooms;
    std::vector<int> ducts;
    std::vector<Layout> layouts;
    std::vector<Rim> rims;
    std::vector<Carousel> carousels;
    std::vector<Refuge> refuges;
    std::vector<std::pair<int, vec3_t>> openSpots; // Room to run from a boss.
    std::vector<bool> circuits; // Rooms with a way round, where nobody can be cornered.
    std::vector<std::vector<vec3_t>> walkways;
    std::vector<InnerDoor> innerDoors;
    std::vector<DoorControl> controls;
    std::vector<Objective> objectives;
    std::vector<Pickup> pickups;
    std::vector<Tripwire> mines;
    std::array<BotState, MAXPLAYERS> players{};
    std::array<int, MAX_WEAPONS> weaponIds{};
    uint32_t tick = 0, mask = 0;
    int splashRadius = 0, height = 0;
    int body = 46 << 8; // Height of a player, as far as a beam is concerned.
    bool duke = false, coop = false, guardedExit = false, bossEncounter = false;
    int miniBosses = 0; // Those still around which a shrink ray works on.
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
    int jumpTo = -1, patrol = -1, dashTo = -1;
    bool catchingUp = false;
    bool restocking = false; // Collecting supplies before leaving the level.
    int reached = -1; // Close enough to a room on the way of the previous life.
    int headingFor = -1; // The destination, from before stepping onto a harmful floor.
    int objective = -1, demolitionTarget = -1;
    bool lastResort = false, supply = false;
    int crossing = -1; // Landing at the far end of a narrow walkway.
    uint32_t crossingUntil = 0;
    int pool = -1, shore = -1, jetpackLanding = -1;
    int panel = -1, panelWall = -1;
    vec3_t leadOffset{}, approach{};
    ObstacleDetour detour;
    DuctRoute duct;
    bool respawn = false, open = false, jump = false, crouch = false, useMedkit = false;
    bool fleeing = false; // From a boss.
    vec3_t refuge{}; // Where it runs to.
    bool takeFall = false; // No way around a deadly drop.
    bool useSteroids = false, toggleJetpack = false, placeMine = false, precise = false, defensiveFire = false;
    bool retrySafeWalk = false, retryLongWalk = false, alternateEntry = false;
    bool prioritizeActiveThreats = false, latching = false;
    int mineEscape = -1; // Where to run once the tripmine has been hit.
    bool longThrow = false, ambush = false;
    bool raise = false; // Get the weapon ready before there is a target.
    vec3_t minePos{};
    bool dash = false; // Don't slow down for the beams of tripmines.
    bool rideShot = false; // Hold fire until a lift is about to hide the bot.
    bool hiding = false; // Behind cover while the weapon reloads.
    bool directAim = false, throwBomb = false, roundingCorner = false, followBend = false, sprint = false, waitingForTransport = false, awaitRay = false;
};
using Decisions = std::array<Plan, MAXPLAYERS>;

// Something out of reach. Repeated failures keep it aside for longer.
struct Failure
{
    int id = -1;
    uint32_t until = 0;
    int count = 0;
};
struct SlotState
{
    Plan plan;
    uint32_t token = 0, lastProgress = 0, usedDoorAt = 0, enteredAt = 0;
    int nearbyPickup = -1;
    double pickupRange = 0.;
    uint32_t pickupProgress = 0;
    unsigned immediateReturns = 0;
    uint32_t lastObjectiveAt = 0;
    int lastSector = -1, enteredFrom = -1, enteredBy = -1, entryPickup = -1;
    int wireJump = -1; // Direction of a jump over the beam of a tripmine.
    uint32_t wireJumpAt = 0, flyingAt = 0;
    uint32_t standUntil = 0, desperateUntil = 0, rayAt = 0, inOpenUntil = 0;
    int rayTarget = -1; // Who the last crystal was meant for.
    struct { int angle = -1; uint32_t until = 0; } dodge; // Where to run from a rocket.
    Duel duel;
    int fled = 0, fledFrom = 0; // Time spent running from a boss, and its health.
    bool flying = false, overDrop = false; // Using the jetpack to get down.
    int runUp = -1; // Direction of the beam to take a run at.
    vec3_t runUpFrom{};
    uint32_t runUpAt = 0;
    bool running = false;
    std::array<Failure, MaxFailedPortals> failedPortals;
    std::vector<std::pair<int, uint32_t>> attempts; // Time spent trying to reach each adjacent room.
    std::vector<std::pair<int, uint32_t>> pickupAttempts; // Time spent close to each pickup without getting it.
    int lastFailure = -1, consecutiveFailures = 0;
    int lastTrain = -1, trainAccess = 0, ridesAccess = 0;
    std::vector<std::pair<int, uint32_t>> rides;
    uint32_t trainTick = 0;
    uint32_t activeUntil = 0, hitscanFireUntil = 0, thrownAt = 0;
    uint32_t ambushAt = 0, ambushRest = 0, bossUntil = 0, noLaunchUntil = 0;
    int heldFire = 0;
    Peek peek;
    std::vector<std::pair<int, int>> mineTime; // Ticks spent on a tripmine.
    MineJob mineJob;
    Barricade barricade;
    std::vector<std::pair<int, int>> propTime; // Ticks spent in front of a prop.
    std::vector<std::pair<vec3_t, int16_t>> trail; // Where the bot has walked lately.
    std::vector<vec3_t> airTrail; // The same with the jetpack.
    struct { int id = -1, health = 0, ignored = -1; uint32_t ticks = 0, seenAt = 0, until = 0; } futile; // An enemy which the bot aims at, but never hits.
    uint32_t hoverSince = 0;
    Holdout holdout;
    uint32_t holdStarted = 0, holdSeen = 0, holdRest = 0;
    int holdAttempts = 0, holdKills = 0;
    int hitscanAttacker = -1;
    FirstLife firstLife = FirstLife::Active;
    bool checkLoadout = false, cautious = false, shortOnAmmo = false;
    std::vector<Failure> failedObjectives, failedPickups;
    std::vector<std::pair<int, uint32_t>> usedControls;
    uint32_t knewWayAt = 0, advancedAt = 0, revivedAt = 0;
    uint32_t restockedFrom = 0;
    bool restocked = false;
    std::vector<int> discovered; // Order in which the sectors were first visited.
    int discoveries = 0; // By previous lives: how many, and the latest one visited again since.
    int known = 0, furthest = 0;
    struct { int sprite = -1, picture = 0, tag = 0, tries = 0; uint32_t at = 0; } pressed;
    vec3_t lastPos{}, progressPos{};
    int stuck = 0, health = 0, lastUsedControl = -1;
};
std::array<SlotState, MAXPLAYERS> slotStates;
enum class HazardRegion : uint8_t { Clear, Adjacent, Inside };
std::vector<HazardRegion> hazardRegions;
std::vector<vec2_t> belts; // How hard the conveyor belt in a sector pushes, on the scale of the player's own input.

// Some conveyor belts are faster than a running player.
bool againstBelt(int sectorNum, double dx, double dy)
{
    if (size_t(sectorNum) >= belts.size()) return false;
    auto const& belt = belts[sectorNum];
    if (!belt.x && !belt.y) return false;
    return belt.x * dx + belt.y * dy < -.6 * BotRunInput * std::hypot(dx, dy);
}
std::vector<std::pair<int, int>> pistons; // Sector and effector of each stamping ceiling.
std::vector<bool> warpShafts; // A transporter catches anyone falling in here.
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
    // A kick breaks a grate as well as a bullet does.
    return world.duke && world.coop ? world.weaponIds[KNEE_WEAPON__STATIC] : -1;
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

// Distance from the middle of one seam to the nearest point of the other.
double recessDepth(Portal const& entry, Portal const& inner)
{
    auto toSeam = [](vec3_t const& p, Portal const& to) {
        double const sx = to.span.x, sy = to.span.y, length = sx * sx + sy * sy;
        double const dx = double(p.x) - to.seam.x, dy = double(p.y) - to.seam.y;
        double const t = length > 0. ? clamp((dx * sx + dy * sy) / length, -1., 1.) : 0.;
        return std::hypot(dx - sx * t, dy - sy * t);
    };
    return std::min(toSeam(entry.seam, inner), toSeam(inner.seam, entry));
}

bool validShore(Snapshot const& world, Portal const& exit, int step)
{
    auto const& bank = world.rooms[exit.destination];
    return exit.passage == Passage::Walk && !exit.narrow && !exit.moving && exit.rise >= 0 && exit.rise <= step
        && !bank.damaging && !bank.severeHazard && !bank.moving;
}

bool avoidingPickup(BotState const& bot, int pickup)
{
    return std::find(bot.avoidPickups.begin(), bot.avoidPickups.end(), pickup) != bot.avoidPickups.end();
}

bool avoiding(BotState const& bot, int portal)
{
    return std::find(bot.avoidPortals.begin(), bot.avoidPortals.end(), portal) != bot.avoidPortals.end();
}

// Both endpoints are inside the room. A straight walk may still cross a
// wall or cut over the edge of a drop. Leave room for the player's radius.
// The engine moves players as squares lined up with the map, so a corner keeps
// them further away on a diagonal course than on a straight one.
constexpr double BodyRadius = 160.;

// Would the wall poke into a player standing here?
bool touchesBody(Boundary const& line, vec3_t const& p, double radius)
{
    double from = 0., to = 1.;
    double const start[] = { double(line.a.x) - p.x, double(line.a.y) - p.y };
    double const delta[] = { double(line.b.x) - line.a.x, double(line.b.y) - line.a.y };
    for (int axis = 0; axis < 2; ++axis)
    {
        if (delta[axis] == 0.)
        {
            if (std::abs(start[axis]) >= radius) return false;
            continue;
        }
        double const u = (-radius - start[axis]) / delta[axis], v = (radius - start[axis]) / delta[axis];
        from = std::max(from, std::min(u, v));
        to = std::min(to, std::max(u, v));
    }
    return from < to;
}

bool clearWalk(Layout const& layout, vec3_t const& a, vec3_t const& b, bool shortcut = false, bool radius = true)
{
    double const dx = double(b.x) - a.x, dy = double(b.y) - a.y;
    double const length2 = dx*dx + dy*dy;
    if (length2 < 1.) return true;
    double const reach = BodyRadius * (std::abs(dx) + std::abs(dy)), slack = 164. * std::sqrt(length2);
    auto const touches = [&](vec3_t const& corner, double away, double ahead) {
        if (ahead <= 0. || ahead >= length2) return false;
        // The posts of a door at the end don't stop someone slipping in at an angle.
        bool const arriving = std::max(std::abs(double(corner.x) - b.x), std::abs(double(corner.y) - b.y)) < 1.5 * BodyRadius;
        return std::abs(away) < (arriving ? std::min(reach, slack) : reach);
    };
    for (auto const& line : layout.outline)
    {
        if (shortcut && !line.blocking && !line.raised) continue;
        double const x = double(line.a.x) - a.x, y = double(line.a.y) - a.y;
        double const u = double(line.b.x) - line.a.x, v = double(line.b.y) - line.a.y;
        double const cross = dx*y - dy*x, along = dx*x + dy*y;
        if (radius && touches(line.a, cross, along)) return false;
        // The next wall may be open. Clear the far end of this one as well.
        double const endCross = cross + dx*v - dy*u, endAlong = along + dx*u + dy*v;
        if (radius && shortcut && touches(line.b, endCross, endAlong)) return false;
        double const d = dx*v - dy*u, t = x*v - y*u;
        if (cross * (cross+d) <= 0. && t * (t-d) < 0.) return false;
    }
    return true;
}

// Can the player fit between the walls on the way from one point to the other?
bool connected(Layout const& layout, vec3_t const& a, vec3_t const& b)
{
    if (layout.bends.empty() || clearWalk(layout, a, b, true)) return true;
    std::vector<bool> reached(layout.bends.size());
    for (size_t i = 0; i < layout.bends.size(); ++i)
        if (clearWalk(layout, a, layout.bends[i], true)) reached[layout.group[i]] = true;
    for (size_t i = 0; i < layout.bends.size(); ++i)
        if (reached[layout.group[i]] && clearWalk(layout, layout.bends[i], b, true)) return true;
    return false;
}

// Damage taken on landing, or a huge number if nobody survives. The speed
// grows by 256 up to 6144 and the injury with each tick spent above 2400.
int fallDamage(int height)
{
    int ticks = 0, speed = 0;
    for (int fallen = 0; fallen < height && ticks <= 62; fallen += speed)
    {
        speed = std::min(speed + 256, 6144);
        ticks += speed > 2400;
    }
    return ticks > 62 ? 100000 : ticks > 9 ? ticks : 0; // More than anyone survives.
}

// Find the first portal on the cheapest path to every reachable sector. Travel
// through closed doors, jumps and damaging floors has an added cost.
// In co-op, keep every useful entrance of a large or winding room. The nearest
// one may only lead straight back out on the way to a distant exit.
std::vector<Route> routes(Snapshot const& world, BotState const& bot, bool escaping, std::vector<AvailableControl> const& controls = {})
{
    std::vector<Route> result(world.rooms.size());
    std::vector<Route> labels;
    std::vector<int> rooms; // Room of each label.
    std::vector<std::vector<int>> entrances(world.rooms.size());
    constexpr size_t MaxEntrances = 24;
    // Is it no farther to walk over from another entrance of this room?
    auto const dominated = [&](Route const& route, int index, int self) {
        auto const& room = world.rooms[index];
        return std::any_of(entrances[index].begin(), entrances[index].end(), [&](int i) {
            auto const& other = labels[i];
            if (i == self || (other.activation && other.activation != route.activation)) return false;
            if (room.divided() && room.side(other.arrival) != room.side(route.arrival)) return false;
            if (room.rim >= 0 && !world.rims[room.rim].connected(other.arrival, route.arrival)) return false;
            if (room.onDeck(other.arrival, world.height) != room.onDeck(route.arrival, world.height)) return false;
            double const cost = other.cost + (world.coop ? distance(other.arrival, route.arrival) : 0.);
            return self < 0 ? cost <= route.cost : cost < route.cost;
        });
    };
    using Node = std::pair<double, int>;
    std::priority_queue<Node, std::vector<Node>, std::greater<Node>> open;
    result[bot.sector] = { 0, nullptr, bot.pos };
    labels.push_back(result[bot.sector]);
    rooms.push_back(bot.sector);
    entrances[bot.sector].push_back(0);
    open.emplace(0, 0);
    bool const canFly = world.duke && (bot.jetpack || bot.inventory[GET_JETPACK] > 0);
    while (!open.empty())
    {
        auto const entry = open.top();
        open.pop();
        int const index = rooms[entry.second];
        auto const& room = world.rooms[index];
        Route const from = labels[entry.second];
        if (dominated(from, index, entry.second)) continue;
        // Don't plan a shortcut through a pit before collecting the jetpack.
        if (room.jetpackPit && !canFly && from.first) continue;
        for (Portal const& portal : room.portals)
        {
            if (room.divided() && room.side(from.arrival) != room.side(portal.pos)) continue;
            if (room.rim >= 0 && !world.rims[room.rim].connected(from.arrival, portal.pos)) continue;
            if (portal.escapeOnly && !escaping) continue;
            if (portal.passage == Passage::Shrunk && !bot.shrunk) continue;
            // Do not get caught in a low passage when growing back.
            if (portal.passage == Passage::Shrunk && bot.shrunkFor >= 0
                && from.cost + distance(from.arrival, portal.pos) > bot.shrunkFor * 40.) continue;
            // Only run past a train right behind it, and never into its way.
            if (!from.first && (portal.passage == Passage::Dash ? portal.moving
                : !room.swept && world.rooms[portal.destination].sweptNow)) continue;
            if (from.first && portal.passage == Passage::Dash && !portal.controlTag) continue;
            // A distant ledge still indicates which way to explore. On
            // approach, route via the lift or its control before jumping.
            if (portal.needsPlatform && bot.unsupported && !canFly && from.cost < 6000.) continue;
            // Keep the walk above a room separate from its ground floor.
            if (portal.passage == Passage::Bridge && std::abs(int64_t(from.arrival.z) - portal.pos.z) > (20 << 8))
                continue;
            if (portal.covered) continue;
            // From a closed grating, only step off at its own height. The
            // exits of the room underneath are out of reach, and vice versa.
            int64_t const footing = int64_t(portal.arrival.z) + world.height;
            auto const& beyond = world.rooms[portal.destination];
            bool const above = room.onDeck(from.arrival, world.height);
            bool const ontoDeck = beyond.deck != INT32_MAX && footing > beyond.deck
                && (above ? std::abs(int64_t(beyond.deck) - room.deck) <= (20 << 8)
                          : footing + portal.rise <= int64_t(beyond.deck) + (16 << 8));
            if (above && !ontoDeck && footing > int64_t(room.deck) + (16 << 8)) continue;
            // A high bank takes a teammate's shoulders to climb.
            // While passing over a trench the bot is still level with its rim.
            int const rise = above || ontoDeck ? 0 : from.first ? portal.rise
                : portal.rise - int(clamp<int64_t>(int64_t(portal.pos.z) - bot.pos.z, 0, std::max(0, portal.rise)));
            // A door which does not carry the bot up is no help either.
            bool const plainDoor = portal.passage == Passage::Door && portal.operatorSector >= 0
                && portal.operatorSector != index && portal.operatorSector != portal.destination
                && !world.rooms[portal.operatorSector].lift && !world.rooms[portal.operatorSector].warpLift;
            if (rise > HighestJump && (portal.passage == Passage::Walk || plainDoor) && bot.unsupported && !canFly
                && !world.rooms[portal.destination].water) continue;
            if (avoiding(bot, portal.id)) continue;
            if (room.layout >= 0 && portal.passage == Passage::Walk
                && !connected(world.layouts[room.layout], from.arrival, portal.pos)) continue;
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
            if (!above && portal.rise > (!world.coop ? JumpRise : destination.crawlspace ? DuctRise : (96 << 8))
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
            if (world.duke && bot.unsupported && !bot.desperate && !canFly && !ontoDeck && !destination.water && !destination.warpShaft && portal.rise < -LongDrop
                && (portal.passage == Passage::Walk || portal.passage == Passage::Leap)
                && fallDamage(-portal.rise + (portal.passage == Passage::Leap ? JumpRise : 0)) >= (from.first ? bot.maxHealth - 5 : bot.health)) continue;
            double cost = from.cost + distance(from.arrival, portal.pos) + 128 + controlCost;
            // The bot may find a medkit on the way to a high drop. But if it
            // doesn't, it only turns back at the edge. Prefer any other way.
            if (world.duke && bot.unsupported && (from.first || bot.desperate) && !canFly && !ontoDeck && !destination.water && !destination.warpShaft
                && portal.rise < -LongDrop && (portal.passage == Passage::Walk || portal.passage == Passage::Leap)
                && fallDamage(-portal.rise + (portal.passage == Passage::Leap ? JumpRise : 0)) >= bot.health) cost += 30000.;
            if (door) cost += 1200;
            if (portal.passage == Passage::Dive || portal.passage == Passage::Surface) cost += 700;
            if (room.shallow && bot.unsupported && portal.passage == Passage::Walk && portal.rise > WaterClimb && !canFly && !destination.water && (from.first || bot.surfaceSpeed > -1024)) cost += 8000.;
            if (portal.passage == Passage::Fall) cost += 1200;
            if (portal.passage == Passage::Crane) cost += 5000 + distance(portal.pos, portal.arrival);
            if (portal.passage == Passage::Dash) cost += (destination.crawlspace ? 4000 : 2000) + distance(portal.pos, portal.arrival);
            if (portal.passage == Passage::Leap)
                cost += 1800 + distance(portal.pos, portal.arrival) + (portal.rise < -LongDrop ? 200. * fallDamage(-portal.rise + JumpRise) : 0.);
            if (portal.passage == Passage::LedgeJump || portal.passage == Passage::Bridge)
                cost += distance(portal.pos, portal.arrival);
            if (portal.rise > bot.step) cost += 500;
            if (world.coop && portal.rise > JumpRise) cost += 2500;
            if (portal.rise < -LongDrop && !canFly && !ontoDeck) cost += 2200;
            if (portal.passage == Passage::CrossSlime)
            {
                double const exposure = distance(portal.pos, portal.arrival);
                cost += bot.inventory[GET_BOOTS] > 0 || bot.jetpack ? exposure + 400. : exposure * 1.5 + 1200.;
            }
            if (destination.damaging && !ontoDeck) cost += bot.inventory[GET_BOOTS] > 0 ? 900 : 3600;
            // A closed partition can cut one sector in two. Re-entering from
            // the opposite side (e.g. through a duct) reaches different exits.
            int const next = portal.destination;
            Route to;
            to.cost = cost;
            to.arrival = portal.arrival;
            if (ontoDeck) to.arrival.z = beyond.deck - world.height;
            to.activation = activation;
            if (entrances[next].size() < MaxEntrances && !dominated(to, next, -1))
            {
                to = { cost, from.first ? from.first : &portal, to.arrival, activation,
                       from.crossesSlime || portal.passage == Passage::CrossSlime };
                // Player collision can stop us before a shallow door jamb.
                // Keep the usable wall on the route through that recess.
                to.recessedEntry = from.recessedEntry;
                bool const duct = destination.crawlspace && portal.passage == Passage::Walk && portal.blocker < 0;
                bool const directDoor = door && (destination.warpLift || (!destination.lift && portal.operatorSector == portal.destination)
                    || portal.operatorSector < 0);
                if (world.coop && (directDoor || duct) && from.first && from.first->passage == Passage::Walk
                    && !to.recessedEntry && !portal.controlTag && recessDepth(*from.first, portal) < 164.)
                    to.recessedEntry = &portal;
                if (destination.crawlspace) to.ductEntry = from.ductEntry >= 0 ? from.ductEntry : portal.destination;
                if (cost < result[next].cost) result[next] = to;
                entrances[next].push_back(int(labels.size()));
                open.emplace(cost, int(labels.size()));
                labels.push_back(to);
                rooms.push_back(next);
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

// Roughly how much damage the bot can still do from a distance.
double firepower(Snapshot const& world, BotState const& bot)
{
    double total = 0.;
    for (auto const& entry : { std::pair<int, double>{ PISTOL_WEAPON__STATIC, 5. }, { CHAINGUN_WEAPON__STATIC, 6. }, { SHOTGUN_WEAPON__STATIC, 40. },
                               { RPG_WEAPON__STATIC, 120. }, { DEVISTATOR_WEAPON__STATIC, 30. } })
        total += entry.second * usableAmmo(bot, world.weaponIds[entry.first]);
    return total;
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

// Does a beam pass at the height of a player who stands there?
bool wireInTheWay(Snapshot const& world, vec3_t const& eye, Tripwire const& mine)
{
    int64_t const feet = int64_t(eye.z) + world.height;
    return mine.origin.z <= feet + (8 << 8) && mine.origin.z >= feet - world.body;
}

// A beam across a corridor can leave no safe lateral escape. Start
// jumping before reaching it, including during a combat sidestep.
bool approachingWire(Snapshot const& world, BotState const& bot, int angle, double minAdvance)
{
    if (world.coop) return false; // It takes better timing, see passWires.
    auto const& ahead = bot.probes[normalizeAngle(angle + 1024 / Directions) * Directions / 2048].pos;
    for (auto const& mine : world.mines)
    {
        if (!wireInTheWay(world, bot.pos, mine)) continue;
        double const gap = wireDistance(mine, bot.pos.x, bot.pos.y);
        if (gap < 1500. && wireDistance(mine, ahead.x, ahead.y) < gap - minAdvance) return true;
    }
    return false;
}

int movement(Snapshot const& world, BotState const& bot, int desired, bool leavingDanger, int pool, bool seekCover = false, bool fleeing = false,
             bool stayOpen = false)
{
    // Drones and rockets set off tripmines, whose blast reaches much further
    // than theirs. Don't fight them anywhere near one.
    bool const touchy = bot.unsupported && !world.mines.empty() && std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& t) {
        return t.visible && (t.drone || t.commander) && !t.shrunk && t.health > 0 && distance(t.pos, bot.pos) < 9000.; });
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
        if (world.duke && bot.stuck >= (fleeing ? 1 : 6) && moved < 64.) score -= 256.;
        if (probe.touchesForcefield || probe.inProjectilePath) score -= 1200.;
        if (seekCover && probe.cover && moved >= 96.) score += 650.;
        if (probe.sector >= 0 && probe.sector != pool)
        {
            auto const& next = world.rooms[probe.sector];
            if (next.mirror) score -= 4000.;
            // Don't back into a dead end.
            if (stayOpen && !world.circuits.empty() && world.circuits[bot.sector] && !world.circuits[probe.sector]) score -= 1800.;
            if (next.severeHazard && !world.rooms[bot.sector].severeHazard) score -= 4000.;
            if (next.damaging && !bot.jetpack)
            {
                if (probe.deepDrop && bot.inventory[GET_JETPACK] <= 0) score -= 4000.;
                else if (bot.inventory[GET_BOOTS] <= 0) score -= seekCover || stayOpen ? 1800. : leavingDanger ? 600. : 120.;
            }
        }
        if (bot.unsupported)
            for (auto const& enemy : bot.threats)
            {
                if (!enemy.boss || std::abs(int64_t(enemy.pos.z) - pos.z) > 2 * LongDrop) continue;
                double const gap = distance(enemy.pos, pos);
                double const closer = distance(enemy.pos, bot.pos) - gap;
                if (gap < 2000. && closer > 0.) score -= gap < 1500. ? 3000. : 2. * closer;
            }
        if (touchy)
            for (auto const& mine : world.mines)
            {
                double const before = distance(mine.origin, bot.pos), after = distance(mine.origin, pos);
                if (std::min(before, after) < 2600. && std::abs(int64_t(mine.origin.z) - pos.z) < 2 * LongDrop)
                    score += (before < 1300. ? 3. : 1.5) * (after - before);
            }
        for (auto const& other : bot.nearbyPlayers)
            score += .8 * std::min(distance(other, pos), 480.);
        for (auto const& mine : world.mines)
        {
            // Keep the crossing direction while clearing the beam.
            if (bot.unsupported && !bot.grounded && !bot.jetpack && !bot.underwater) continue;
            if (!wireInTheWay(world, bot.pos, mine)) continue;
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

// Enemies turn towards a player with a delay, so their shots pass behind one
// running sideways. Reversing costs that speed. Keep going until there is no
// more room, and don't stray too far from where the fight began.
int dodgeSide(Snapshot const& world, BotState const& bot, int look, int slot, bool stayOpen = false)
{
    auto const room = [&](int side) {
        int const wanted = normalizeAngle(look + side * 512);
        int const angle = movement(world, bot, wanted, false, -1, false, false, stayOpen);
        auto const& probe = bot.probes[angle * Directions / 2048];
        // Running past a doorway leaves no time to aim.
        if (probe.losesTarget) return 0.;
        auto const& pos = probe.pos;
        double const moved = distance(bot.pos, pos);
        return moved > 1. ? moved * std::cos(angleDifference(wanted, direction(bot.pos, pos)) * std::acos(-1.) / 1024.) : 0.;
    };
    double const angle = look * std::acos(-1.) / 1024.;
    // Positive towards the greater angles.
    double const drift = -std::sin(angle) * bot.drift.x + std::cos(angle) * bot.drift.y;
    double const left = room(-1), right = room(1);
    int const roomier = right - left > 64. ? 1 : left - right > 64. ? -1 : (slot + world.tick / (2 * TickRate)) & 1 ? -1 : 1;
    int side = std::abs(drift) > 24. ? (drift > 0. ? 1 : -1) : roomier;
    if ((side > 0 ? right : left) < 200. && (side > 0 ? left : right) > (side > 0 ? right : left)) side = -side;
    return side;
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
    if (!world.coop) plan.speed = 48;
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

// Is this a small battlelord which the bot is fighting or hiding from?
bool lordAround(BotState const& bot, Threat const& enemy)
{
    return enemy.miniboss && enemy.health > 0 && !enemy.shrunk && !enemy.shrinking
        && distance(bot.pos, enemy.pos) < 6000. && (enemy.visible || bot.duel.active);
}

// One crystal takes care of a commander or a small battlelord. Rockets are for
// tough enemies and groups at a distance, the shotgun is for everything else.
bool hasBullets(Snapshot const& world, BotState const& bot);
int soloWeapon(Snapshot const& world, BotState const& bot, Threat const& enemy, double range, bool emergency)
{
    auto const loaded = [&](int kind) { return armed(bot, world.weaponIds[kind]); };
    // One which hasn't noticed the bot yet cannot be missed.
    bool const still = !enemy.velocity.x && !enemy.velocity.y;
    // A small boss takes three times as much as a commander. Save some for them.
    bool const spare = bot.ammo[world.weaponIds[SHRINKER_WEAPON__STATIC]] > 2 * world.miniBosses;
    if ((enemy.miniboss || (enemy.commander && spare)) && enemy.shrinkable && range > 600. && range < (still ? 12000. : 7000.) && loaded(SHRINKER_WEAPON__STATIC))
        return SHRINKER_WEAPON__STATIC;
    // Don't put away the weapon meant for a battlelord which is about to show up
    // to deal with someone else. Changing back and forth is what gets the bot killed.
    if (!enemy.miniboss && range > 600.)
        for (auto const& lord : bot.threats)
        {
            if (lord.id == enemy.id || !lordAround(bot, lord)) continue;
            int const crystals = bot.ammo[world.weaponIds[SHRINKER_WEAPON__STATIC]];
            if (bot.weapon == world.weaponIds[SHRINKER_WEAPON__STATIC] && loaded(SHRINKER_WEAPON__STATIC) && enemy.shrinkable
                && crystals > world.miniBosses && range < 5000.) return SHRINKER_WEAPON__STATIC;
            for (int kind : { RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC })
                if (bot.weapon == world.weaponIds[kind] && loaded(kind) && !bot.launchBlocked
                    && range > projectileSplashRadius(kind, world.splashRadius) + 900.) return kind;
        }
    // Raising another weapon takes most of a second, and they don't wait. Stick
    // to the one at hand as long as it does the job.
    if (range < 4500. && !enemy.miniboss && !enemy.commander && enemy.health <= 200)
    {
        double const effective = enemy.enforcer && bot.noCover ? 2600. : 3500.;
        if (bot.weapon == world.weaponIds[SHOTGUN_WEAPON__STATIC] && bot.ammo[bot.weapon] >= 2 && range < effective) return SHOTGUN_WEAPON__STATIC;
        if (bot.weapon == world.weaponIds[CHAINGUN_WEAPON__STATIC] && bot.ammo[bot.weapon] >= 15 && enemy.health < 150 && range < effective)
            return CHAINGUN_WEAPON__STATIC;
        for (int kind : { RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC })
            if (bot.weapon == world.weaponIds[kind] && loaded(kind) && !bot.launchBlocked && !world.bossEncounter && enemy.health >= 75
                && range > projectileSplashRadius(kind, world.splashRadius) + 900.) return kind;
    }
    // An enforcer's gun beats a shotgun in the open. Finish it off quickly.
    if (enemy.enforcer && bot.noCover)
    {
        for (int kind : { RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC })
            if (loaded(kind) && !bot.launchBlocked && range > projectileSplashRadius(kind, world.splashRadius) + 1200.) return kind;
        if (enemy.shrinkable && spare && range > 600. && range < 5000. && loaded(SHRINKER_WEAPON__STATIC)) return SHRINKER_WEAPON__STATIC;
        // Its bolts bounce back from walls.
        if (range > 900. && range < 3500. && loaded(FREEZE_WEAPON__STATIC)) return FREEZE_WEAPON__STATIC;
    }
    // The boss of this level takes every rocket there is.
    bool const save = world.bossEncounter && !emergency && !enemy.miniboss && hasBullets(world, bot);
    bool const tough = enemy.health >= 150 || (enemy.health >= 75 && (emergency || clustered(world, bot, enemy)));
    for (int kind : { RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC })
    {
        if (save || !loaded(kind) || (bot.launchBlocked && !enemy.miniboss) || range <= projectileSplashRadius(kind, world.splashRadius) + (enemy.health >= 150 ? 900. : 1200.)) continue;
        int const id = world.weaponIds[kind];
        // Pellets spread too much at a distance.
        if (tough || (enemy.health >= 75 && range > 4500. && bot.ammo[id] * 4 >= bot.maxAmmo[id])) return kind;
    }
    bool const shotgun = loaded(SHOTGUN_WEAPON__STATIC);
    if (shotgun && range < (bot.weapon == world.weaponIds[SHOTGUN_WEAPON__STATIC] ? 6000. : 5000.)) return SHOTGUN_WEAPON__STATIC;
    if (loaded(CHAINGUN_WEAPON__STATIC)) return CHAINGUN_WEAPON__STATIC;
    // Better than a pistol, as long as there is plenty left.
    for (int kind : { DEVISTATOR_WEAPON__STATIC, RPG_WEAPON__STATIC })
        if (!save && loaded(kind) && !bot.launchBlocked && enemy.health >= 50 && bot.ammo[world.weaponIds[kind]] * 4 >= bot.maxAmmo[world.weaponIds[kind]]
            && range > projectileSplashRadius(kind, world.splashRadius) + 1200.) return kind;
    if (loaded(PISTOL_WEAPON__STATIC)) return PISTOL_WEAPON__STATIC;
    if (shotgun) return SHOTGUN_WEAPON__STATIC;
    if (range > 600. && enemy.shrinkable && loaded(SHRINKER_WEAPON__STATIC)) return SHRINKER_WEAPON__STATIC;
    if (range < 700.) return KNEE_WEAPON__STATIC;
    // Its bolts bounce back from walls.
    return range > 1500. && loaded(FREEZE_WEAPON__STATIC) ? FREEZE_WEAPON__STATIC : -1;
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

    bool const soloFight = bot.unsupported && !bot.bossFight;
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
        if (!enemy.visible || enemy.protectedTarget || enemy.health <= 0 || enemy.shrunk || enemy.shrinking) continue;
        double const range = distance(bot.pos, enemy.pos);
        // Slimes and eggs can wait while there is a battlelord around.
        if (soloFight && (enemy.slime || enemy.egg) && range > 700.
            && std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& lord) { return lordAround(bot, lord); })) continue;
        // A ceiling gun can be visible far above the maximum weapon pitch.
        // Do not stop or empty a magazine into the wall below it.
        double const pitch = 8. * (double(bot.pos.z) - enemy.pos.z) / std::max(1., range);
        if ((soloFight || (bot.scavengeForBoss && !enemy.boss))
            && (pitch < HORIZ_MIN - 100 || pitch > HORIZ_MAX - 100)) continue;
        int const aim = direction(bot.pos, enemy.pos);
        double const effort = std::hypot(range, (double(enemy.pos.z) - bot.pos.z) / 16.)
            + .5 * std::abs(angleDifference(bot.angle, aim));
        // A drone blows up when it dies. Shoot it before it gets close.
        double cost = targetCost(world, bot, enemy, effort, focus) * (enemy.miniboss ? .65 : enemy.drone && range > 2048. ? .5 : 1.) * (enemy.marked ? 2.5 : 1.)
            + (plan.prioritizeActiveThreats && enemy.egg ? 5000. : 0.);
        if (world.duke && soloFight)
        {
            // Changing the target often means changing the weapon as well, and
            // then neither of them gets fired. A single crystal takes the
            // worst enemy out of the fight, so nothing far away comes first.
            if (!focus && enemy.id == bot.engagedTarget) cost *= .8;
            if (enemy.miniboss && soloWeapon(world, bot, enemy, range, emergency) == SHRINKER_WEAPON__STATIC) cost *= .4;
        }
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
        if (world.duke && soloFight) kind = soloWeapon(world, bot, enemy, range, emergency);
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

// A turn may pass through a neighboring sector. Find where its second leg
// leads back into the room, a little beyond the seam. Aiming at the far
// corner instead could catch on a wall after rounding the first one wide.
vec3_t returnPoint(BotState const& bot, Room const& room)
{
    auto const& a = bot.turn.first;
    auto const& b = bot.turn.second;
    double const dx = double(b.x) - a.x, dy = double(b.y) - a.y;
    double const length = std::hypot(dx, dy);
    for (auto const& wall : bot.outline)
    {
        if (wall.blocking || length < 1.) continue;
        if (std::none_of(room.portals.begin(), room.portals.end(), [&](Portal const& portal) {
                return portal.id == wall.wallNum && portal.destination == bot.turn.sector; })) continue;
        double const u = double(wall.b.x) - wall.a.x, v = double(wall.b.y) - wall.a.y;
        double const cross = dx * v - dy * u;
        if (cross == 0.) continue;
        double const x = double(wall.a.x) - a.x, y = double(wall.a.y) - a.y;
        double const along = (x * v - y * u) / cross, across = (x * dy - y * dx) / cross;
        if (along < 0. || along > 1. || across < 0. || across > 1.) continue;
        double const reach = std::min(length, along * length + 240.) / length;
        return { int(a.x + dx * reach), int(a.y + dy * reach), bot.pos.z };
    }
    return b;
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
        // Standing in front of the opening already, only crossing it is left.
        if (bot.cliff && distance(bot.pos, { (a.x + b.x) / 2, (a.y + b.y) / 2, 0 }) < 280.) return false;
    }
    if (clearWalk(bot, bot.pos, goal, !bot.cliff))
    {
        waypoint = goal;
        return bot.cliff;
    }
    // Search a visibility graph over the inset corners of this sector.
    auto points = bot.bends;
    if (bot.unsupported)
    {
        // An inset corner may still overlap the far wall of a narrow ledge or
        // passage. Do not steer into a gap too small for the player.
        auto const fits = [&](vec3_t const& p) {
            return std::none_of(bot.outline.begin(), bot.outline.end(), [&](Boundary const& wall) { return wall.blocking && touchesBody(wall, p, 164.); });
        };
        points.erase(std::remove_if(points.begin(), points.end(), [&](vec3_t& p) {
            if (fits(p)) return false;
            // Move to the middle of a tight passage, away from the nearest wall.
            Boundary const* nearest = nullptr;
            double gap = Unreachable;
            for (auto const& wall : bot.outline)
            {
                double const d = wall.blocking ? segmentDistance(wall.a, wall.b, p.x, p.y) : Unreachable;
                if (d >= gap) continue;
                gap = d;
                nearest = &wall;
            }
            if (!nearest || gap < 1.) return true;
            double const x = double(nearest->b.x) - nearest->a.x, y = double(nearest->b.y) - nearest->a.y;
            double const u = clamp(((double(p.x) - nearest->a.x) * x + (double(p.y) - nearest->a.y) * y) / std::max(1., x * x + y * y), 0., 1.);
            double const dx = (p.x - (nearest->a.x + u * x)) / gap, dy = (p.y - (nearest->a.y + u * y)) / gap;
            vec3_t const inset = p;
            double const diagonal = 166. * (std::abs(dx) + std::abs(dy)), least = 166. / std::max(std::abs(dx), std::abs(dy));
            for (double const room : { diagonal, (diagonal + least) * .5, least, 166. })
            {
                p.x = int(inset.x + dx * (room - gap));
                p.y = int(inset.y + dy * (room - gap));
                if (fits(p)) return false;
            }
            return true;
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

// Rockets also break cracked walls. Keep enough health to survive the blast.
int crackRocket(Snapshot const& world, BotState const& bot, double range)
{
    // The small rockets have a small blast. Use the ones which don't reach back.
    for (int weapon : { RPG_WEAPON__STATIC, DEVISTATOR_WEAPON__STATIC })
        if (armed(bot, world.weaponIds[weapon]) && range > projectileSplashRadius(weapon, world.splashRadius) + 200.) return world.weaponIds[weapon];
    if (range < 1800. && bot.health < (range < 1200. ? 120 : 80)) return -1;
    for (int weapon : { DEVISTATOR_WEAPON__STATIC, RPG_WEAPON__STATIC })
        if (armed(bot, world.weaponIds[weapon])) return world.weaponIds[weapon];
    return -1;
}

// Can this bot open a cracked wall with what it carries?
bool hasExplosives(Snapshot const& world, BotState const& bot)
{
    return bot.thrown || bot.ammo[world.weaponIds[HANDBOMB_WEAPON__STATIC]] || crackRocket(world, bot, 4096.) >= 0;
}

bool hasBullets(Snapshot const& world, BotState const& bot)
{
    for (int kind : { PISTOL_WEAPON__STATIC, SHOTGUN_WEAPON__STATIC, CHAINGUN_WEAPON__STATIC })
        if (armed(bot, world.weaponIds[kind])) return true;
    return false;
}

// After a new start, how far along the way of the previous lives can the bot
// get from here? Returns -1 once it has caught up.
int knownWayOn(Snapshot const& world, BotState const& bot, std::vector<Route> const& paths)
{
    int best = -1, latest = bot.furthest;
    if (!bot.unsupported || bot.discovered.size() != world.rooms.size()) return best;
    for (size_t i = 0; i < world.rooms.size(); ++i)
    {
        if (bot.discovered[i] <= latest || bot.discovered[i] > bot.known || !paths[i].first
            || world.rooms[i].damaging || world.rooms[i].platform) continue;
        latest = bot.discovered[i];
        best = int(i);
    }
    return best;
}

// The way out is open and nobody else will help on the next level. Which of
// the supplies within reach are worth a detour? Along the way, only a shrinker
// and its crystals are: one takes care of the toughest enemies. After a death, all
// weapons can be collected again. Take up arms and stock up before going back to
// the fight.
int restock(Snapshot const& world, BotState const& bot, Objective const& exit, std::vector<Route> const& paths, bool leaving)
{
    if (!world.duke || !bot.unsupported || bot.shrunk || bot.restocking > RestockTicks || bot.discovered.size() != world.rooms.size()) return -1;
    auto const lacking = [&](Pickup const& item) {
        int const kind = item.kindIndex;
        switch (item.kind)
        {
            case PickupKind::Health:
                return item.value >= 50 ? bot.health < bot.maxHealth * 3 / 2 : bot.health <= bot.maxHealth - std::max(10, int(item.value) * 2 / 3);
            case PickupKind::Armor: return bot.inventory[GET_SHIELD] < bot.maxArmor / 2;
            case PickupKind::Inventory: return kind == GET_FIRSTAID && !bot.inventory[kind];
            case PickupKind::Weapon:
            case PickupKind::Ammo:
            {
                if (kind != SHOTGUN_WEAPON__STATIC && kind != CHAINGUN_WEAPON__STATIC && kind != RPG_WEAPON__STATIC
                    && kind != DEVISTATOR_WEAPON__STATIC && kind != SHRINKER_WEAPON__STATIC) return false;
                int const weapon = world.weaponIds[kind];
                bool const owned = bot.ownedWeapons & BIT(weapon);
                return owned ? !item.weaponStays && bot.ammo[weapon] < bot.maxAmmo[weapon] * 2 / 3 : item.kind == PickupKind::Weapon;
            }
            default: return false;
        }
    };
    double const onward = paths[exit.sector].cost;
    bool const rearming = !leaving && bot.firstLife != FirstLife::Active;
    int const strength = (bot.health + bot.inventory[GET_SHIELD] / 2 + bot.inventory[GET_FIRSTAID]) * 100 / std::max(1, bot.maxHealth);
    bool const hurt = strength < 70;
    // The worse the bot is off, the further back it goes.
    double const mendingRange = clamp(30000. + (70 - strength) * 2000., 30000., 90000.);
    std::vector<std::pair<double, int>> trips;
    for (size_t i = 0; i < world.pickups.size(); ++i)
    {
        auto const& item = world.pickups[i];
        if (!item.available || avoidingPickup(bot, item.sprite) || !lacking(item)
            || paths[item.sector].cost == Unreachable) continue;
        double const trip = travel(paths, item.sector, item.pos);
        bool const shrinker = item.kind == PickupKind::Weapon && item.kindIndex == SHRINKER_WEAPON__STATIC;
        bool const arms = rearming && bot.discovered[item.sector]
            && (item.kind == PickupKind::Weapon || item.kind == PickupKind::Ammo || item.kind == PickupKind::Armor || recoveryPickup(item));
        // A bot which is badly hurt won't survive the next fight.
        bool const mending = !leaving && hurt && (recoveryPickup(item) || item.kind == PickupKind::Armor);
        bool const crystals = !leaving && item.kind == PickupKind::Ammo && item.kindIndex == SHRINKER_WEAPON__STATIC;
        if (!leaving && !shrinker && !arms && !mending && !crystals) continue;
        // Rooms which are new to the bot can hold more enemies.
        if (trip < (arms ? 50000. : mending && bot.discovered[item.sector] ? mendingRange : !leaving ? 14000. : shrinker ? 45000. : bot.discovered[item.sector] ? 30000. : 18000.)) trips.emplace_back(trip, int(i));
    }
    std::sort(trips.begin(), trips.end());
    // Never go where there is no way back from.
    for (size_t n = 0; n < trips.size() && n < 3; ++n)
    {
        auto const& item = world.pickups[trips[n].second];
        if (leaving && item.sector == bot.sector) return trips[n].second;
        BotState there = bot;
        there.sector = item.sector;
        there.pos = item.pos;
        auto const back = routes(world, there, false);
        if (back[exit.sector].cost < (leaving ? 60000. : onward + 10000.)) return trips[n].second;
        if ((rearming || (!leaving && hurt)) && back[bot.sector].cost < std::max(60000., 1.5 * trips[n].first)) return trips[n].second;
    }
    return -1;
}

Objective const* chooseObjective(Snapshot const& world, BotState const& bot, std::vector<Route> const& paths)
{
    Objective const* best = nullptr;
    double bestCost = Unreachable;
    bool checkedTunnels = false, needShrinker = false;
    // Leave the controls which have done their job until the bot has caught up.
    bool const retracing = knownWayOn(world, bot, paths) >= 0 || (bot.furthest < bot.known && bot.lostWay < 20 * TickRate
        && std::any_of(bot.avoidPortals.begin(), bot.avoidPortals.end(), [](int portal) { return portal >= 0; }));
    // A ring turned the wrong way can leave no room to walk to its openings.
    auto const landingReachable = [&](int tag) {
        for (size_t i = 0; i < world.rooms.size(); ++i)
            if (world.rooms[i].rotating && !world.rooms[i].turntable && world.rooms[i].activatorTag == tag
                && paths[i].cost != Unreachable) return true;
        return !bot.unsupported;
    };
    for (auto const& obj : world.objectives)
    {
        if (obj.task == Task::Shrinker && bot.shrunk) continue;
        if (obj.task == Task::Jetpack && (bot.shrunk || bot.inventory[GET_JETPACK])) continue;
        // A control high above the floor cannot be operated until a
        // platform lifts us. Don't blacklist it while it is out of reach.
        if (obj.task == Task::Switch && !bot.jetpack && !world.rooms[obj.sector].water
            && !world.rooms[obj.sector].moving && int64_t(obj.pos.z) - obj.aim.z > (96 << 8)) continue;
        if (obj.priority == RecallPlatform && !bot.outOfIdeas) continue;
        if (obj.task == Task::Card ? (obj.access & bot.accessMask) != 0 : (obj.access & ~bot.accessMask) != 0) continue;
        if (std::find(bot.avoidObjectives.begin(), bot.avoidObjectives.end(), obj.sprite) != bot.avoidObjectives.end()) continue;
        double cost = travel(paths, obj.sector, obj.pos);
        // Another switch on the same channel would close what was just
        // opened. Look around first and retry only when nothing else helps.
        if (obj.latching)
        {
            auto const used = std::find_if(bot.usedControls.begin(), bot.usedControls.end(),
                [&](auto const& entry) { return entry.first == obj.tag; });
            if (used != bot.usedControls.end())
            {
                auto const age = world.tick - used->second;
                // What was opened in an earlier life may have closed since.
                bool const undone = bot.unsupported && !retracing && bot.furthest < bot.known && age > bot.age;
                // A lift sent the wrong way has to be called again.
                bool const lift = bot.unsupported && bot.idle && age > 8 * TickRate
                    && std::any_of(world.rooms.begin(), world.rooms.end(), [&](Room const& room) {
                        return room.activatorTag == obj.tag && !room.moving && std::abs(room.floorTravel) > JumpRise; });
                if (retracing || (age < ControlRestTicks && !undone && !lift)) continue;
                if (age < 4 * ControlRestTicks && !undone) cost += 40000.;
            }
        }
        if (bot.pendingControl >= 0 && obj.sprite == bot.pendingControl && cost <= 1100.) return &obj;
        // Finish disabling a nearby forcefield before turning the platform
        // away. Once the route is clear, return via the controls on this side.
        if (obj.gate == GateUse::DisableField && (cost < 4000. || (bot.unsupported && cost != Unreachable
            && distance(bot.pos, obj.pos) < 2800.))) return &obj;
        if (obj.gate == GateUse::EnterTurntable || obj.gate == GateUse::CallTurntable)
        {
            // Without teammates to work the other controls, turn the ring
            // when its openings are out of reach and otherwise leave it.
            bool const outOfReach = bot.unsupported && !landingReachable(obj.tag);
            if (outOfReach ? cost == Unreachable : bot.unsupported && !world.guardedExit) continue;
            if (!outOfReach && obj.gate == GateUse::EnterTurntable && !world.guardedExit) continue;
            // A blocked landing must be able to call the turntable back
            // even while another control guards the exit.
            if (!outOfReach && obj.gate == GateUse::CallTurntable
                && (obj.sector != bot.sector || (world.guardedExit && !bot.blockedLanding))) continue;
        }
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
        // A ride which has not led to anything new is a last resort, and then
        // the train which was taken longest ago comes first.
        if (obj.gate == GateUse::RideTrain || obj.gate == GateUse::CallTrain)
            for (auto const& ride : bot.rides)
                if (ride.first == obj.tag) cost += 60000. + 100000. * TickRate / (TickRate + double(world.tick - ride.second));
        cost -= obj.priority;
        if (obj.task == Task::Exit || obj.task == Task::Button || obj.task == Task::Boss) cost -= 100000.;
        else if (obj.task == Task::Switch && obj.access) cost -= 80000.;
        else if (obj.task == Task::Card) cost -= bot.unsupported ? 85000. : 45000.;
        else if (obj.task == Task::Supply)
        {
            double const range = obj.priority == CrackSupply ? 32000. : obj.priority == ChargeSupply ? 60000. : 18000.;
            if (!bot.unsupported || bot.shrunk || cost + obj.priority > range) continue;
            int const weapon = world.weaponIds[obj.tag];
            if (obj.priority == ChargeSupply)
            {
                // Come back with bullets for the charges left behind.
                auto const item = std::find_if(world.pickups.begin(), world.pickups.end(),
                    [&](Pickup const& pickup) { return pickup.sprite == obj.sprite; });
                if (hasBullets(world, bot) || item == world.pickups.end() || pickupValue(world, bot, *item, false) <= 0.f
                    || std::none_of(world.objectives.begin(), world.objectives.end(), [&](Objective const& next) {
                        return next.task == Task::Charge && paths[next.sector].cost != Unreachable; })) continue;
            }
            else if (obj.priority == CrackSupply)
            {
                // The only way out of a one-way room can be a cracked wall.
                // Bring something to open it with before going any further.
                auto const item = std::find_if(world.pickups.begin(), world.pickups.end(),
                    [&](Pickup const& pickup) { return pickup.sprite == obj.sprite; });
                if (hasExplosives(world, bot) || item == world.pickups.end() || pickupValue(world, bot, *item, false) <= 0.f) continue;
            }
            else
            {
            if (!(bot.ownedWeapons & BIT(weapon)) || bot.ammo[weapon] >= bot.maxAmmo[weapon]) continue;
            cost -= 100000.;
            }
        }
        else if (obj.task == Task::Crack)
        {
            if (cost == Unreachable || bot.shrunk) continue;
            bool const bombs = bot.thrown || bot.ammo[world.weaponIds[HANDBOMB_WEAPON__STATIC]];
            if (obj.tag == RocketShot)
            {
                if (bombs || crackRocket(world, bot, distance(obj.pos, obj.aim)) < 0) continue;
            }
            else if (!bombs)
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
                                || (bot.unsupported && distance(item.pos, obj.aim) < 1600. && hasBullets(world, bot)
                                    && crackRocket(world, bot, 4096.) < 0))
                            && paths[item.sector].cost != Unreachable && distance(item.pos, obj.aim) < 4000.;
                    })) continue;
            }
            // Conserve explosives while there are cards or accessible
            // controls. Some cracks lead only to optional supplies.
            cost += 4000.;
        }
        else if (obj.task == Task::Charge)
        {
            if (cost == Unreachable || bot.shrunk || !hasBullets(world, bot)) continue;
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
                }) || (!retracing && knownWayOn(world, bot, tunnels) >= 0);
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

// Follow a walkway of sprites from plank to plank.
bool followWalkway(Snapshot const& world, BotState const& bot, Portal const& edge, Plan& plan)
{
    auto const& points = world.walkways[edge.walkway];
    double nearest = Unreachable;
    size_t next = 1;
    for (size_t i = 1; i < points.size(); ++i)
    {
        double const range = segmentDistance(points[i - 1], points[i], bot.pos.x, bot.pos.y);
        if (range <= nearest) nearest = range, next = i;
    }
    if (next + 1 < points.size() && distance(bot.pos, points[next]) < 56.) ++next;
    if (nearest >= 220. || std::abs(int64_t(bot.pos.z) - points[next].z) >= (24 << 8)) return false;
    plan.portal = edge.id;
    plan.crossing = edge.destination;
    plan.crossingUntil = world.tick + 12 * TickRate;
    plan.precise = true;
    plan.approach = points[next];
    // Get back on the line first, lest a corner leads over the edge.
    if (nearest > 72.)
    {
        auto const& from = points[next - 1];
        double const x = double(points[next].x) - from.x, y = double(points[next].y) - from.y;
        double const t = clamp(((double(bot.pos.x) - from.x) * x + (double(bot.pos.y) - from.y) * y) / std::max(1., x * x + y * y), 0., 1.);
        plan.approach.x = from.x + int(x * t);
        plan.approach.y = from.y + int(y * t);
    }
    plan.move = plan.look = direction(bot.pos, plan.approach);
    coopCombat(world, bot, plan);
    return true;
}

// A boss kills anyone within its reach. Backing away from it ends in a corner,
// so run for the place furthest from it which the bot can get to first. If the
// boss has cut off every way out, slip past it at the widest berth. It stops to
// shoot at a distance, but crushes whoever comes too close.
bool fleeFrom(Snapshot const& world, BotState const& bot, Threat const& boss, std::vector<Route> const& paths, vec3_t& goal, int& goalSector)
{
    constexpr double StompReach = 2000.;
    double const range = distance(bot.pos, boss.pos);
    // Leave a dead end well before the boss gets to its entrance.
    if (world.circuits.empty()) return false;
    bool const cornered = !world.circuits[bot.sector];
    if (range > (cornered ? 9000. : 5500.)) return false;
    double best = -Unreachable;
    for (auto const& spot : world.openSpots)
    {
        auto const& path = paths[spot.first];
        if (path.cost == Unreachable) continue;
        auto const& pos = spot.second;
        double const trip = travel(paths, spot.first, pos), gap = distance(boss.pos, pos);
        if (trip < 1200. || trip > 16000. || gap < 4000.) continue;
        if (path.first && (path.first->passage != Passage::Walk || path.first->rise > bot.step)) continue;
        vec3_t const& next = path.first ? path.first->pos : pos;
        // How close does the first leg pass by the boss?
        double const dx = double(next.x) - bot.pos.x, dy = double(next.y) - bot.pos.y;
        double const length = std::max(1., dx * dx + dy * dy);
        double const at = clamp(((double(boss.pos.x) - bot.pos.x) * dx + (double(boss.pos.y) - bot.pos.y) * dy) / length, 0., 1.);
        double const passing = std::hypot(bot.pos.x + dx * at - boss.pos.x, bot.pos.y + dy * at - boss.pos.y);
        bool const clear = trip < gap && passing >= std::min(range * .85, 2600.);
        if (passing < std::min(range, StompReach)) continue;
        if (range > 5500. && (!clear || !world.circuits[spot.first])) continue;
        double const score = !clear ? passing - 100000.
            : std::min(gap, 14000.) - .4 * trip - (world.circuits[spot.first] ? 0. : 20000.)
                // Changing course all the time gets the bot nowhere.
                + (bot.fleeing && distance(pos, bot.bossRefuge) < 1. ? 4000. : 0.);
        if (score <= best) continue;
        best = score;
        goal = pos;
        goalSector = spot.first;
    }
    return best > -Unreachable;
}

// A boss shoots where the player has just been, so run across its line of fire
// where there is the most room to do so. In a corner every shot is a hit.
int laneFromBoss(Snapshot const& world, BotState const& bot, Threat const& boss, double standOff)
{
    if (!bot.hasLanes) return -1;
    double const range = distance(bot.pos, boss.pos);
    double const drift = std::hypot(double(bot.drift.x), double(bot.drift.y));
    double best = 0.;
    int chosen = -1;
    for (int i = 0; i < Directions; ++i)
    {
        auto const& end = bot.lanes[i];
        double const run = distance(bot.pos, end);
        if (run < 300. || bot.probes[i].touchesForcefield) continue;
        double const pass = segmentDistance(bot.pos, end, boss.pos.x, boss.pos.y), gap = distance(end, boss.pos);
        if (pass < std::min(range - 100., 2200.)) continue;
        double const across = std::abs((double(end.x) - bot.pos.x) * (double(boss.pos.y) - bot.pos.y)
            - (double(end.y) - bot.pos.y) * (double(boss.pos.x) - bot.pos.x)) / std::max(1., range);
        double score = across + .8 * (std::min(gap, standOff) - std::min(range, standOff)) - .5 * std::max(0., gap - standOff - 2000.);
        if (drift > 24.) score += 5. * ((double(end.x) - bot.pos.x) * bot.drift.x + (double(end.y) - bot.pos.y) * bot.drift.y) / run;
        int const sect = bot.laneEnds[i];
        if (!world.circuits.empty() && world.circuits[bot.sector] && validSector(sect) && !world.circuits[sect]) score -= 2500.;
        if (validSector(sect) && world.rooms[sect].damaging) score -= 3000.;
        else if (world.rooms[bot.sector].damaging) score += 3000. - run; // The shortest way off it.
        if (score > best) best = score, chosen = i * 2048 / Directions;
    }
    return chosen;
}

// Would a player starting to run now get from one point to another without
// being touched by the blades? Staying put for a while is a run to nowhere.
bool betweenBlades(Carousel const& carousel, vec3_t from, vec3_t const& to, vec3_t const& drift, int ticks, double clearance = 235.)
{
    constexpr double Friction = .8123, RunSpeed = 150.;
    double const length = distance(from, to);
    double const x = length > 1. ? (double(to.x) - from.x) / length : 0., y = length > 1. ? (double(to.y) - from.y) / length : 0.;
    if (length > 1. && std::any_of(carousel.walls.begin(), carousel.walls.end(), [&](std::pair<vec3_t, vec3_t> const& line) {
            // Either end may be next to a wall, but not the way in between.
            for (double along = 200.; along < length - 200.; along += 100.)
                if (segmentDistance(line.first, line.second, from.x + x * along, from.y + y * along) < 170.) return true;
            return false; })) return false;
    double speed = std::max(0., drift.x * x + drift.y * y), along = 0.;
    for (int tick = 0; tick <= ticks || along < length; ++tick)
    {
        if (tick > 80) return false;
        vec2_t const pos{ int(from.x + x * along), int(from.y + y * along) };
        for (auto const& blade : carousel.blades)
        {
            // Turn the player the other way instead of the whole blade.
            int const back = normalizeAngle(-blade.turn * tick);
            double const c = sintable[(back + 512) & 2047] / 16384., d = sintable[back & 2047] / 16384.;
            double const u = double(pos.x) - blade.pivot.x, v = double(pos.y) - blade.pivot.y;
            double const px = blade.pivot.x + u * c - v * d, py = blade.pivot.y + v * c + u * d;
            bool inside = false;
            for (size_t i = 0, j = blade.outline.size() - 1; i < blade.outline.size(); j = i++)
            {
                vec3_t const a{ blade.outline[i].x, blade.outline[i].y, 0 }, b{ blade.outline[j].x, blade.outline[j].y, 0 };
                if (segmentDistance(a, b, px, py) < (tick < 4 ? std::min(180., clearance) : clearance)) return false;
                if ((a.y > py) != (b.y > py) && px < (double(b.x) - a.x) * (py - a.y) / (double(b.y) - a.y) + a.x) inside = !inside;
            }
            if (inside) return false;
        }
        along = std::min(length, along + speed);
        speed = speed * Friction + RunSpeed * (1. - Friction);
    }
    return true;
}

// A hub in the middle leaves no straight way through a turnstile. Its arms have
// gaps between them, though, and a player fits in there to walk along.
struct Turnstile
{
    double hub = 0., tips = 0., radius = 0.;
    std::vector<double> gaps; // Current angles of their middles.

    vec3_t gap(Carousel::Blade const& blade, size_t i, double ticks, int z) const
    {
        double const angle = gaps[i] + blade.turn * ticks * fPI / 1024.;
        return { blade.pivot.x + int(std::cos(angle) * radius), blade.pivot.y + int(std::sin(angle) * radius), z };
    }
};

Turnstile findTurnstile(Carousel const& carousel)
{
    constexpr int Steps = 128;
    constexpr double Fit = 185.;
    Turnstile result;
    if (carousel.blades.size() != 1) return result;
    auto const& blade = carousel.blades[0];
    // How far is a place from the arms? Negative between their sides.
    auto const room = [&](double x, double y) {
        double nearest = Unreachable;
        bool inside = false;
        for (size_t i = 0, j = blade.outline.size() - 1; i < blade.outline.size(); j = i++)
        {
            vec3_t const a{ blade.outline[i].x, blade.outline[i].y, 0 }, b{ blade.outline[j].x, blade.outline[j].y, 0 };
            nearest = std::min(nearest, segmentDistance(a, b, x, y));
            if ((a.y > y) != (b.y > y) && x < (double(b.x) - a.x) * (y - a.y) / (double(b.y) - a.y) + a.x) inside = !inside;
        }
        return inside ? -nearest : nearest;
    };
    double const hub = -room(blade.pivot.x, blade.pivot.y);
    if (hub <= 164.) return result;
    result.hub = hub;
    for (auto const& p : blade.outline)
        result.tips = std::max(result.tips, std::hypot(double(p.x) - blade.pivot.x, double(p.y) - blade.pivot.y));
    double best = Fit;
    for (double radius = hub + Fit; radius < result.tips; radius += 16.)
    {
        double around = Unreachable, widest = 0.;
        std::vector<double> clear(Steps);
        for (int i = 0; i < Steps; ++i)
        {
            double const x = blade.pivot.x + std::cos(i * 2. * fPI / Steps) * radius, y = blade.pivot.y + std::sin(i * 2. * fPI / Steps) * radius;
            for (auto const& line : carousel.walls) around = std::min(around, segmentDistance(line.first, line.second, x, y));
            clear[i] = room(x, y);
            widest = std::max(widest, clear[i]);
        }
        if (std::min(around, widest) <= best) continue;
        best = std::min(around, widest);
        result.radius = radius;
        result.gaps.clear();
        for (int i = 0; i < Steps; ++i)
            if (clear[i] >= Fit && clear[i] >= clear[(i + Steps - 1) % Steps] && clear[i] > clear[(i + 1) % Steps])
                result.gaps.push_back(i * 2. * fPI / Steps);
    }
    return result;
}

// Cross a room swept by blades in a single run at the right moment. Wait for
// it next door, or in the lee of the blades when already inside.
bool passCarousel(Snapshot const& world, BotState const& bot, Portal const& edge, int goalSector, Plan& plan)
{
    auto const inRoom = [&](int room) {
        return std::find_if(world.carousels.begin(), world.carousels.end(), [room](Carousel const& other) { return other.room == room; });
    };
    auto carousel = inRoom(bot.sector);
    bool const inside = carousel != world.carousels.end();
    Portal const* exit = &edge;
    std::vector<Route> onward;
    if (!inside)
    {
        carousel = inRoom(edge.destination);
        if (carousel == world.carousels.end() || goalSector == edge.destination || distance(bot.pos, edge.pos) > 1600.) return false;
        BotState there = bot;
        there.sector = edge.destination;
        there.pos = edge.arrival;
        onward = routes(world, there, false);
        exit = onward[goalSector].first;
        if (!exit || exit->destination == bot.sector) return false;
    }
    // Aim for the middle of an opening made up of several walls.
    for (auto const& portal : world.rooms[carousel->room].portals)
        if (portal.id == MAXWALLS + MAXSPRITES + exit->destination) { exit = &portal; break; }
    if (exit->id < MAXWALLS)
    {
        double x = 0., y = 0., nearest = Unreachable;
        int count = 0;
        auto const& portals = world.rooms[carousel->room].portals;
        auto const beside = [&, to = exit->destination, passage = exit->passage](Portal const& portal) {
            return portal.destination == to && portal.passage == passage && portal.id < MAXWALLS; };
        for (auto const& portal : portals)
            if (beside(portal)) x += portal.seam.x, y += portal.seam.y, ++count;
        vec3_t const middle{ int(x / std::max(1, count)), int(y / std::max(1, count)), 0 };
        for (auto const& portal : portals)
            if (beside(portal) && distance(portal.seam, middle) < nearest) nearest = distance(portal.seam, middle), exit = &portal;
    }
    // Line up with the way in, a step back from where the blades reach.
    vec3_t back = bot.pos;
    double shortest = Unreachable;
    for (auto const& entry : world.rooms[bot.sector].portals)
    {
        if (inside || entry.passage != Passage::Walk || entry.destination != edge.destination) continue;
        double const width = std::hypot(double(entry.span.x), double(entry.span.y));
        for (double along : { -1., -.5, 0., .5, 1. })
        {
            double const reach = along * std::max(0., width - 170.) / std::max(1., width);
            vec3_t const pos{ entry.seam.x + int(entry.span.x * reach), entry.seam.y + int(entry.span.y * reach), bot.pos.z };
            double const trip = distance(pos, exit->arrival);
            if (trip >= shortest) continue;
            shortest = trip;
            back = pos;
            back.x += int((double(pos.x) - exit->arrival.x) * 260. / std::max(1., trip));
            back.y += int((double(pos.y) - exit->arrival.y) * 260. / std::max(1., trip));
        }
    }
    plan.portal = edge.id;
    plan.precise = true;
    plan.jump = false;
    auto const turnstile = findTurnstile(*carousel);
    auto const& blade = carousel->blades[0];
    if (!turnstile.gaps.empty() && (inside || segmentDistance(back, exit->arrival, blade.pivot.x, blade.pivot.y) < turnstile.hub))
    {
        constexpr double Tight = 172.;
        plan.sprint = true;
        if (inside)
        {
            if (betweenBlades(*carousel, bot.pos, exit->arrival, bot.drift, 0, Tight))
            {
                plan.approach = exit->arrival;
                plan.jump = bot.surfaceWater && exit->rise > 0;
            }
            else
            {
                size_t nearest = 0;
                for (size_t i = 1; i < turnstile.gaps.size(); ++i)
                    if (distance(bot.pos, turnstile.gap(blade, i, 0., bot.pos.z)) < distance(bot.pos, turnstile.gap(blade, nearest, 0., bot.pos.z))) nearest = i;
                plan.approach = turnstile.gap(blade, nearest, 6., bot.pos.z);
            }
            plan.move = plan.look = direction(bot.pos, plan.approach);
            return true;
        }
        // Wait outside, clear of the arms, where they come closest.
        vec3_t stand = back;
        double closest = Unreachable;
        for (auto const& entry : world.rooms[bot.sector].portals)
        {
            if (entry.passage != Passage::Walk || entry.destination != edge.destination) continue;
            double const width = std::hypot(double(entry.span.x), double(entry.span.y));
            for (double along : { -1., -.5, 0., .5, 1. })
            {
                double const reach = along * std::max(0., width - 170.) / std::max(1., width);
                double const x = entry.seam.x + entry.span.x * reach - blade.pivot.x, y = entry.seam.y + entry.span.y * reach - blade.pivot.y;
                double const range = std::max(1., std::hypot(x, y));
                if (range >= closest) continue;
                closest = range;
                double const out = std::max(range + 40., turnstile.tips + 200.) / range;
                stand = { blade.pivot.x + int(x * out), blade.pivot.y + int(y * out), bot.pos.z };
            }
        }
        if (distance(bot.pos, stand) < 90.)
            for (int ticks = 4; ticks <= 9; ++ticks)
                for (size_t i = 0; i < turnstile.gaps.size(); ++i)
                {
                    auto const gap = turnstile.gap(blade, i, ticks, bot.pos.z);
                    if (distance(bot.pos, gap) > turnstile.tips - turnstile.radius + 300. || !betweenBlades(*carousel, bot.pos, gap, bot.drift, ticks, Tight)) continue;
                    plan.approach = gap;
                    plan.move = plan.look = direction(bot.pos, gap);
                    return true;
                }
        plan.sprint = false;
        plan.approach = stand;
        plan.waitingForTransport = true;
        plan.look = direction(bot.pos, { blade.pivot.x, blade.pivot.y, 0 });
        plan.move = direction(bot.pos, stand);
        return true;
    }
    // Being caught in the middle is worse than taking a small risk.
    if ((inside || distance(bot.pos, back) < 160.) && betweenBlades(*carousel, bot.pos, exit->arrival, bot.drift, 0))
    {
        plan.approach = exit->arrival;
        plan.sprint = true;
        plan.move = plan.look = direction(bot.pos, plan.approach);
        return true;
    }
    if (!inside)
    {
        plan.approach = back;
        plan.waitingForTransport = true;
        plan.look = direction(bot.pos, exit->pos);
        plan.move = direction(bot.pos, back);
        return true;
    }
    // Go back to wait outside if that's near. Otherwise make use of a lull.
    Portal const* refuge = nullptr;
    double nearest = Unreachable;
    for (auto const& portal : world.rooms[bot.sector].portals)
    {
        double const trip = distance(bot.pos, portal.arrival);
        if (portal.passage != Passage::Walk || trip >= nearest || !betweenBlades(*carousel, bot.pos, portal.arrival, bot.drift, 0)) continue;
        nearest = trip;
        refuge = &portal;
    }
    if (nearest > 900. && betweenBlades(*carousel, bot.pos, bot.pos, {}, 12))
    {
        plan.approach = bot.pos;
        plan.waitingForTransport = true;
        plan.move = plan.look = direction(bot.pos, exit->pos);
        return true;
    }
    if (refuge)
    {
        plan.portal = refuge->id;
        plan.approach = refuge->arrival;
        plan.sprint = true;
        plan.move = plan.look = direction(bot.pos, plan.approach);
        return true;
    }
    return false;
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
    if (world.coop && !world.refuges.empty())
    {
        // Get out of the way of a solid train, or stay where it cannot reach.
        bool const freeDash = std::any_of(room.portals.begin(), room.portals.end(), [](Portal const& portal) {
            return portal.passage == Passage::Dash && !portal.controlTag && !portal.moving; });
        Refuge const* refuge = nullptr;
        double nearest = Unreachable;
        if (room.sweptNow || !freeDash)
            for (auto const& spot : world.refuges)
            {
                if (room.sweptNow ? bot.dashTo >= 0 && spot.room != bot.dashTo
                    : spot.room != bot.sector || (!world.rooms[spot.host].sweptNow && !bot.trainDue)) continue;
                double const range = distance(bot.pos, spot.pos);
                if (range < nearest) nearest = range, refuge = &spot;
            }
        if (refuge)
        {
            plan.move = plan.look = direction(bot.pos, refuge->pos);
            plan.dashTo = refuge->room;
            plan.crouch |= world.rooms[refuge->room].crawlspace && nearest < 900.;
            if (!room.sweptNow)
            {
                plan.precise = plan.waitingForTransport = true;
                plan.approach = refuge->pos;
                coopCombat(world, bot, plan);
            }
            return plan;
        }
    }
    // Loot or a fight must not lead over the edge of a narrow walkway.
    if (bot.crossing >= 0 && int32_t(bot.crossingUntil - world.tick) > 0)
        for (auto const& edge : room.portals)
            if (edge.walkway >= 0 && edge.destination == bot.crossing && followWalkway(world, bot, edge, plan))
            {
                plan.crossingUntil = bot.crossingUntil;
                return plan;
            }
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
    vec3_t refuge{};
    int refugeSector = -1; // Where to run from a boss closing in.
    int const pipebomb = world.weaponIds[HANDBOMB_WEAPON__STATIC];
    bool const urgent = bot.fuse && !leavingDanger;
    if (bot.unsupported && bot.inFlight && !urgent && bot.mine.sprite >= 0 && bot.mine.planned && !bot.mine.dash && !bot.mine.lift)
    {
        // A bomb can set off a tripmine as soon as it flies through its beam.
        // Take cover right after the throw, where it was planned. That may
        // not be out of reach of the bomb itself, which comes afterwards.
        plan.weapon = pipebomb;
        plan.throwBomb = plan.precise = plan.sprint = true;
        plan.approach = bot.mine.shelter;
        plan.look = plan.move = direction(bot.pos, plan.approach);
        return plan;
    }
    if (bot.unsupported && bot.thrown && !urgent)
    {
        // Set the bomb off as soon as its blast can't reach the bot.
        plan.weapon = pipebomb;
        plan.throwBomb = true;
        plan.longThrow = bot.windingUp && (bot.mine.sprite >= 0 ? distance(bot.pos, bot.mine.pos) > 2000. : bot.farAmbush);
        if (bot.shelterSector < 0)
        {
            plan.look = plan.move = bot.angle;
            plan.precise = true;
            plan.approach = bot.pos;
            if (room.lift)
            {
                plan.open = !room.moving;
                plan.doorSector = bot.sector;
            }
            return plan;
        }
        refuge = bot.shelter;
        refugeSector = bot.shelterSector;
    }
    else if (urgent)
    {
        plan.precise = distance(bot.pos, bot.fuseEscape) < 250.;
        plan.approach = bot.fuseEscape;
        plan.look = plan.move = direction(bot.pos, bot.fuseEscape);
        coopCombat(world, bot, plan);
        return plan;
    }
    else if (bot.mine.sprite >= 0 && !leavingDanger)
    {
        bool const threatened = (bot.underFire && !bot.mine.exploding) || std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& t) { return t.visible && !t.shrunk && distance(bot.pos, t.pos) < 5000.; });
        double const range = distance(bot.pos, bot.mine.pos);
        if (bot.mine.exploding)
        {
            int const away = direction(bot.mine.pos, bot.pos);
            plan.look = normalizeAngle(away + 1024);
            plan.precise = bot.mine.planned;
            plan.approach = bot.mine.shelter;
            plan.move = plan.precise ? direction(bot.pos, plan.approach) : movement(world, bot, away, false, -1, true);
            if (bot.mine.lift && bot.drift.z > 0)
            {
                // Someone else has set them off. Don't ride down now.
                plan.look = bot.angle;
                plan.open = true;
                plan.doorSector = bot.sector;
                return plan;
            }
            coopCombat(world, bot, plan);
            return plan;
        }
        if (bot.mine.dash)
        {
            plan.look = plan.move = direction(bot.pos, bot.mine.shelter);
            plan.dash = true;
            return plan;
        }
        if (!threatened)
        {
            plan.look = direction(bot.pos, bot.mine.pos);
            plan.precise = true;
            plan.approach = bot.mine.stand;
            plan.move = direction(bot.pos, plan.approach);
            if (distance(bot.pos, bot.mine.stand) > 100.) return plan;
            if ((!bot.mine.bullet || bot.mine.lift) && bot.ammo[pipebomb] > 0 && range > 1000. && range < 6000.)
            {
                plan.weapon = pipebomb;
                plan.throwBomb = true;
                plan.longThrow = range > 2000.;
                return plan;
            }
            plan.demolitionTarget = bot.mine.sprite;
            if (bot.mine.lift)
            {
                // Shoot on the way up, just before losing sight of it.
                plan.rideShot = true;
                plan.open = !room.moving;
                plan.doorSector = bot.sector;
                if (plan.open) plan.demolitionTarget = -1;
                return plan;
            }
            plan.mineEscape = distance(bot.mine.stand, bot.mine.shelter) > 1. ? direction(bot.mine.stand, bot.mine.shelter) : plan.move;
            plan.minePos = bot.mine.shelter;
            return plan;
        }
    }
    if (bot.barricade.sprite >= 0 && !leavingDanger && bot.grounded && !bot.shrunk && std::none_of(bot.threats.begin(), bot.threats.end(),
            [&](Threat const& t) { return t.visible && !t.shrunk && distance(bot.pos, t.pos) < 9000.; }))
    {
        auto const& job = bot.barricade;
        bool const there = distance(bot.pos, job.stand) < 100.;
        plan.approach = there ? job.stand : job.next;
        plan.precise = distance(bot.pos, plan.approach) < 700.;
        plan.look = direction(bot.pos, there ? job.pos : plan.approach);
        plan.move = direction(bot.pos, plan.approach);
        plan.portal = plan.objective = -1;
        if (there) plan.demolitionTarget = job.sprite;
        return plan;
    }
    if (bot.hover.active)
    {
        // Shoot on the way back out of sight, and stay there to get ready.
        coopCombat(world, bot, plan);
        auto const& hover = bot.hover;
        if (plan.weapon < 0) plan.weapon = hover.weapon;
        if (plan.look < 0) plan.look = direction(bot.pos, hover.target);
        plan.approach = hover.next;
        plan.move = hover.exposed && distance(bot.pos, hover.next) > 32. ? direction(bot.pos, hover.next) : plan.look;
        if (!hover.exposed) plan.speed = 0;
        plan.precise = false;
        plan.raise = true;
        return plan;
    }
    // Getting off a hot floor must not lead right up to the boss.
    bool const hotFloor = bot.unsupported && bot.bossNearby && leavingDanger && !room.severeHazard;
    if (world.coop && (!leavingDanger || hotFloor) && !bot.shrunk && !bot.shielded)
    {
        for (auto const& enemy : bot.threats)
        {
            if (!enemy.boss) continue;
            if (needRockets && !enemy.visible) break;
            // Wait for a boss which is on its way up. One standing below or
            // behind a ledge has to be reached first.
            if (bot.unsupported && !enemy.visible && !world.rooms[enemy.sector].moving) break;
            // Nobody else can win this fight. Break off to recover in time.
            if (bot.unsupported && bot.health < 45 && std::any_of(world.pickups.begin(), world.pickups.end(), [&](Pickup const& pickup) {
                    return pickup.available && !avoidingPickup(bot, pickup.sprite) && recoveryPickup(pickup)
                        && travel(directPaths, pickup.sector, pickup.pos) < 12000.;
                })) break;
            // Keep moving across the boss's line of fire. Give splash weapons
            // room to work and close back in before losing sight of it.
            int const side = (slot + world.tick / 48) & 1 ? -1 : 1;
            double const range = distance(bot.pos, enemy.pos);
            double const standOff = bot.unsupported ? 9000. : 10000.;
            int const strafe = range < standOff ? 736 : range > standOff + 3000. ? 320 : 512;
            if (bot.unsupported && !bot.standGround && fleeFrom(world, bot, enemy, directPaths, refuge, refugeSector))
            {
                plan.fleeing = true;
                plan.refuge = refuge;
                plan.precise = false;
                break;
            }
            plan.look = direction(bot.pos, enemy.pos);
            // Its gunfire trails behind a running player.
            int const dodge = bot.unsupported ? dodgeSide(world, bot, plan.look, slot, true) : side;
            plan.move = movement(world, bot, normalizeAngle(plan.look + dodge * strafe), false, -1, bot.seekCover,
                                 false, bot.unsupported);
            int const lane = hotFloor ? laneFromBoss(world, bot, enemy, standOff) : -1;
            if (lane >= 0) plan.move = lane;
            coopCombat(world, bot, plan);
            if (!enemy.visible || plan.weapon >= 0) return plan;
            plan.look = plan.move = -1;
            break;
        }
        // With no covering fire, deal with a visible threat before running
        // through its position into another room full of enemies.
        bool const clearPath = !bot.bossFight || (bot.scavengeForBoss && !bot.bossNearby);
        if (bot.unsupported && clearPath && bot.grounded && !bot.underwater && !bot.surfaceWater && !room.crawlspace)
        {
            plan.prioritizeActiveThreats = std::any_of(world.objectives.begin(), world.objectives.end(), finishing);
            Plan fight = plan;
            coopCombat(world, bot, fight);
            // Step on a shrunken enemy before it grows back, but not while another
            // one still guards the place. Shrink them all first.
            bool const crystals = armed(bot, world.weaponIds[SHRINKER_WEAPON__STATIC]);
            auto const guarded = [&](Threat const& victim) {
                return crystals && std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& enemy) {
                    return enemy.miniboss && enemy.shrinkable && enemy.health > 0 && !enemy.shrunk && !enemy.shrinking
                        && (enemy.visible || (bot.duel.active && distance(victim.pos, enemy.pos) < 9000.)); });
            };
            Threat const* prey = nullptr;
            for (auto const& enemy : bot.threats)
                if ((enemy.shrunk || enemy.shrinking) && (distance(bot.pos, enemy.pos) < 1000. || !guarded(enemy)) && enemy.visible && std::abs(int64_t(enemy.pos.z) - bot.pos.z) < LongDrop
                    && distance(bot.pos, enemy.pos) < (enemy.miniboss ? 9000. : 6000.)
                    && (!prey || distance(bot.pos, enemy.pos) < distance(bot.pos, prey->pos))) prey = &enemy;
            if (prey)
            {
                fight.move = movement(world, bot, direction(bot.pos, prey->pos), false, -1);
                if (fight.look < 0) fight.look = direction(bot.pos, prey->pos);
                fight.jump = approachingWire(world, bot, fight.move, 0.);
                return fight;
            }
            if (bot.ambush.active && fight.targetId < 0)
            {
                fight.weapon = pipebomb;
                fight.throwBomb = fight.ambush = fight.precise = true;
                fight.longThrow = bot.ambush.far;
                fight.approach = bot.pos;
                fight.look = fight.move = direction(bot.pos, bot.ambush.pos);
                fight.portal = fight.objective = fight.pickupSprite = -1;
                return fight;
            }
            if (bot.duel.active && !std::any_of(world.objectives.begin(), world.objectives.end(), finishing))
            {
                auto const& duel = bot.duel;
                fight.hiding = true;
                if (fight.look < 0) fight.look = duel.hidden && duel.look >= 0 ? direction(bot.pos, duel.corner) : duel.look;
                if (duel.hidden && duel.look >= 0 && distance(bot.pos, duel.corner) < 600.) fight.look = duel.look;
                fight.approach = duel.advance ? duel.corner : !duel.hidden || duel.deeper ? duel.cover : duel.stepOut ? duel.corner : bot.pos;
                fight.precise = duel.advance ? false : duel.hidden && !duel.deeper ? !duel.stepOut : distance(bot.pos, duel.cover) < 200.;
                fight.move = direction(bot.pos, fight.approach);
                fight.portal = fight.objective = fight.pickupSprite = -1;
                return fight;
            }
            if (bot.holdout.active && !std::any_of(world.objectives.begin(), world.objectives.end(), finishing))
            {
                auto const& hold = bot.holdout;
                bool const away = !hold.reached || distance(bot.pos, hold.pos) > 500.;
                int const opening = direction(bot.pos, hold.opening);
                if (fight.look < 0) fight.look = opening;
                fight.approach = hold.reached ? hold.pos : hold.next;
                // Run for it, and slow down only to stop at the right place.
                bool const running = away && distance(bot.pos, fight.approach) > 700.;
                fight.precise = !running && (away || fight.targetId < 0);
                fight.move = running || fight.precise ? direction(bot.pos, fight.approach)
                    : movement(world, bot, normalizeAngle(fight.look + dodgeSide(world, bot, fight.look, slot) * 512), false, -1, bot.reloading && bot.canHide);
                fight.portal = fight.objective = fight.pickupSprite = -1;
                return fight;
            }
            if (bot.peek.sector >= 0)
            {
                // Stay out of sight until the next shot is ready.
                fight.hiding = true;
                fight.look = bot.peek.look >= 0 ? bot.peek.look : direction(bot.pos, bot.peek.pos);
                fight.move = direction(bot.pos, bot.peek.pos);
                fight.approach = bot.reloading ? bot.pos : bot.peek.pos;
                fight.precise = bot.reloading;
                return fight;
            }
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
                    // The boss at the end takes a lot of ammunition. Only stop
                    // for those whose bullets hit a player who just walks on.
                    if (world.bossEncounter && ((!enemy.pigcop && !enemy.enforcer && !enemy.miniboss) || range > 3500.)) break;
                    // Pellets spread out over a distance, while the pistol and
                    // the chaingun stay accurate. Don't walk into the open.
                    bool const accurate = fight.weaponKind == PISTOL_WEAPON__STATIC || fight.weaponKind == CHAINGUN_WEAPON__STATIC;
                    if (range > (enemy.miniboss && (explosiveSpeed(fight.weaponKind) || fight.weaponKind == SHRINKER_WEAPON__STATIC) ? 10500. : accurate ? 7500. : 4200.)) break;
                    int const side = dodgeSide(world, bot, fight.look, slot);
                    double const standOff = enemy.miniboss ? 6800.
                        : accurate ? 5500. : bot.cautious ? 4000. : 3200.;
                    int const strafe = range < standOff ? 768 : 512;
                    bool const hide = bot.reloading && bot.canHide && range > 1500.;
                    fight.hiding = hide;
                    fight.move = movement(world, bot, normalizeAngle(fight.look + side * strafe), false, -1, hide);
                    if (!hide && bot.probes[fight.move * Directions / 2048].losesTarget)
                    {
                        fight.precise = true;
                        fight.approach = bot.pos;
                    }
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
        plan.approach = bot.turn.first;
        if (distance(bot.pos, bot.turn.first) <= 84. && !bot.turn.rounded)
        {
            // The second leg can be long. Allow time to reach the room again.
            plan.turn.rounded = true;
            plan.turn.until = world.tick + 2 * TickRate;
        }
        if (plan.turn.rounded) plan.approach = returnPoint(bot, room);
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
            return pickup.available && !avoidingPickup(bot, pickup.sprite)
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
        // Alone there is nothing to gain from hunting enemies elsewhere.
        if (bot.unsupported && !threat.visible) continue;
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
        if (avoidingPickup(bot, pickup.sprite)) continue;
        // An optional ammo box isn't worth crossing a live tripwire.
        if (bot.unsupported && pickup.kind == PickupKind::Ammo && std::any_of(world.mines.begin(), world.mines.end(),
            [&](Tripwire const& mine) {
                return wireInTheWay(world, pickup.pos, mine)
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
        double score = value / (1. + trip / 2600.) * (claimedPickups[i] && trip > 1200. ? .6 : 1.);
        if (bot.unsupported && bot.health < 50 && recoveryPickup(pickup)) score *= 2.;
        // Stock up before a boss fight or when fighting without support.
        // A loaded pistol may only last through the next enemy.
        // Don't change plans halfway across harmful ground.
        bool const fetching = bot.unsupported && !room.severeHazard && pickup.sprite == bot.fetching;
        if ((world.bossEncounter || bot.unsupported) && (!escaping || fetching) && score > supplyScore && directPaths[pickup.sector].cost != Unreachable)
        {
            bool const gun = (pickup.kind == PickupKind::Weapon || pickup.kind == PickupKind::Ammo)
                && (pickup.kindIndex == SHOTGUN_WEAPON__STATIC || pickup.kindIndex == CHAINGUN_WEAPON__STATIC
                    || pickup.kindIndex == RPG_WEAPON__STATIC || pickup.kindIndex == DEVISTATOR_WEAPON__STATIC
                    || pickup.kindIndex == PISTOL_WEAPON__STATIC);
            // A lone player needs a full arsenal for a boss. Make longer
            // trips for weapons and collect ordinary refills along the way.
            if (soloBoss && ((recoveryPickup(pickup) && bot.health >= 85 && pickup.value < 50.f)
                || (pickup.kind == PickupKind::Ammo && trip > 1800.))) continue;
            // Without bullets the next fight is lost. Go a long way for more.
            double const shortage = bot.unsupported ? std::max(0., 1. - firepower(world, bot) / 400.) : 0.;
            if (gun) score *= 1. + shortage;
            double gunRange = soloBoss ? 16000. : bot.unsupported ? 7500. + 17500. * shortage : 4400.;
            // Weapons lost in death can still lie in rooms which are clear.
            if (bot.unsupported && gun && pickup.kind == PickupKind::Weapon && pickup.kindIndex != PISTOL_WEAPON__STATIC
                && !(bot.ownedWeapons & BIT(world.weaponIds[pickup.kindIndex]))
                && size_t(pickup.sector) < bot.discovered.size() && bot.discovered[pickup.sector])
                gunRange = std::max(gunRange, 16000.);
            // The worse the injury, the longer the way back to a known medkit
            // is worth it. Nobody else can win the next fight.
            double const injury = bot.unsupported && pickup.kind != PickupKind::Armor ? std::max(0, 70 - bot.health) * 400. : 0.;
            double const recoveryRange = (bot.unsupported && !soloBoss ? 3800. : 2800.) + injury;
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
    for (auto const& down : bot.alliesDown)
    {
        vec3_t const& ally = down.second;
        auto const range = distance(bot.pos, ally);
        // One seen through a window or across a pit may be out of reach.
        if (world.coop && down.first != bot.sector && travel(directPaths, down.first, ally) > 2. * range + 3000.) continue;
        double const score = (world.coop && range < 4000. ? 1000. : 200.) / (1. + range / 1500.);
        if (score > best)
        {
            best = score;
            goal = ally;
            goalSector = world.coop ? down.first : bot.sector;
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
    if (refugeSector >= 0)
    {
        goal = refuge;
        goalSector = refugeSector;
        opponent = nullptr;
        plan.pickup = plan.pickupSprite = -1;
        approachAlly = helpAlly = false;
    }
    hasGoal = stompTarget || refugeSector >= 0 || best > 0;
    Portal const* ductExit = nullptr;
    Objective const* objective = nullptr;
    bool catchingUp = false;
    if (world.coop && !approachAlly && !stompTarget && refugeSector < 0 && (!room.severeHazard || canEscapePit))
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
                    || !pickupValue(world, bot, item, true) || avoidingPickup(bot, item.sprite)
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
        // Don't turn back at the edge of the water.
        bool const dry = (!bot.surfaceWater && !bot.underwater) || bot.fetching >= 0;
        if (supply < 0 && objective && (objective->task == Task::Exit || objective->task == Task::Button || finishing(*objective))
            && std::none_of(bot.threats.begin(), bot.threats.end(), [](Threat const& enemy) { return enemy.visible; }))
        {
            supply = restock(world, bot, *objective, directPaths, true);
            plan.restocking = supply >= 0;
        }
        else if (supply < 0 && objective && !committed && !world.bossEncounter && dry
            && std::none_of(bot.threats.begin(), bot.threats.end(), [](Threat const& enemy) { return enemy.visible; }))
            supply = restock(world, bot, *objective, directPaths, false);
        else if (supply < 0 && !objective && bot.unsupported && !world.bossEncounter && dry
            && std::none_of(bot.threats.begin(), bot.threats.end(), [](Threat const& enemy) { return enemy.visible; }))
        {
            // Exploring in a bad shape isn't any safer.
            Objective const here{ bot.pos, bot.pos, bot.sector, -1, 0, 0, Task::Exit };
            supply = restock(world, bot, here, directPaths, false);
        }
        if ((!committed || plan.restocking) && supply >= 0)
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
        // Supplies far off the way can wait until the bot has caught up.
        int const wayOn = objective ? -1 : knownWayOn(world, bot, directPaths);
        if (wayOn >= 0 && (plan.pickup < 0 || plan.pickup != supply || bot.shrunk))
        {
            goalSector = wayOn;
            goal = world.rooms[wayOn].center;
            plan.pickup = plan.pickupSprite = -1;
            opponent = nullptr;
            hasGoal = catchingUp = plan.catchingUp = true;
            // A narrow sill in front of a shut door is as good as reached.
            if (travel(directPaths, wayOn, goal) < 700.) plan.reached = wayOn;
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
            plan.lastResort = objective->priority == RecallPlatform;
            plan.supply = objective->task == Task::Supply;
            plan.pickup = plan.pickupSprite = -1;
            opponent = nullptr;
            hasGoal = true;
        }
    }
    bool const useDucts = !objective && !catchingUp && !world.ducts.empty() && !escaping && !stompTarget && !approachAlly && refugeSector < 0;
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
    // Turning back halfway across slime means crossing it again.
    bool const carryOn = bot.unsupported && leavingDanger && !objective && !catchingUp && !room.severeHazard && bot.health > 25
        && unsigned(bot.headingFor) < world.rooms.size() && bot.headingFor != bot.sector && paths[bot.headingFor].first;
    if (carryOn)
    {
        goalSector = plan.headingFor = bot.headingFor;
        goal = world.rooms[goalSector].center;
        hasGoal = true;
    }
    else if (leavingDanger && !objective && !catchingUp)
    {
        double nearestSafe = Unreachable;
        for (size_t i = 0; i < world.rooms.size(); ++i)
        {
            if (world.rooms[i].damaging || world.rooms[i].severeHazard || !paths[i].first || paths[i].activation
                || paths[i].cost >= nearestSafe)
                continue;
            // Diving under a slime pool only leads back into it.
            if (world.coop && paths[i].first->passage == Passage::Dive) continue;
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

    if (bot.unsupported && bot.underwater)
    {
        // Come up for air while there is still enough left to get there.
        constexpr double SwimSpeed = 70.;
        int surface = -1;
        for (size_t n = 0; n < directPaths.size(); ++n)
            if (!world.rooms[n].water && directPaths[n].first && (surface < 0 || directPaths[n].cost < directPaths[surface].cost))
                surface = int(n);
        double const breath = bot.air * SwimSpeed;
        double const trip = hasGoal ? travel(directPaths, goalSector, goal) : double(Unreachable);
        if (surface >= 0 && directPaths[surface].cost + 1000. > breath && trip > breath && trip > directPaths[surface].cost * 1.2)
        {
            objective = nullptr;
            goalSector = surface;
            goal = world.rooms[surface].center;
            hasGoal = true;
        }
    }

    if (!leavingDanger && hasGoal) plan.headingFor = goalSector;

    if (objective && objective->task == Task::Crack && objective->tag == RocketShot)
    {
        if (distance(bot.pos, goal) < (bot.sector == objective->sector ? 300. : 128.))
        {
            plan.demolitionTarget = objective->sprite;
            plan.weapon = crackRocket(world, bot, distance(goal, objective->aim));
            plan.look = direction(bot.pos, objective->aim);
            plan.move = direction(bot.pos, goal);
            plan.precise = true;
            plan.approach = goal;
            coopCombat(world, bot, plan);
            return plan;
        }
    }
    else if (objective && objective->task == Task::Crack)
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
        // From the next room the straight line may lead into a corner.
        else if (bot.thrown && bot.shelterSector >= 0)
        {
            // Get out of the blast before setting it off.
            plan.weapon = weapon;
            plan.throwBomb = true;
            goal = bot.shelter;
            goalSector = bot.shelterSector;
            objective = nullptr;
        }
        else if (bot.thrown || distance(bot.pos, goal) < (bot.sector == objective->sector ? 800. : 128.))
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
    if (objective && objective->task == Task::Charge && distance(bot.pos, goal) < (bot.sector == objective->sector ? 700. : 128.))
    {
        plan.demolitionTarget = objective->sprite;
        plan.look = direction(bot.pos, objective->aim);
        plan.move = direction(bot.pos, goal);
        plan.precise = true;
        plan.approach = goal;
        coopCombat(world, bot, plan);
        return plan;
    }
    if (objective && objective->task == Task::Shrinker && distance(bot.pos, goal) < 700.)
    {
        plan.move = plan.look = direction(bot.pos, goal);
        plan.precise = true;
        plan.approach = goal;
        plan.waitingForTransport = plan.awaitRay = true;
        // An enemy in between can catch the ray. Without ammunition, walk
        // up and kick it out of the way.
        Threat const* nearest = nullptr;
        for (auto const& enemy : bot.threats)
        {
            if (!enemy.visible || enemy.protectedTarget || enemy.health <= 0
                || std::abs(double(enemy.pos.z) - bot.pos.z) > world.height || distance(bot.pos, enemy.pos) > 1600.
                || segmentDistance(goal, objective->aim, enemy.pos.x, enemy.pos.y) > 400.) continue;
            if (!nearest || distance(bot.pos, enemy.pos) < distance(bot.pos, nearest->pos)) nearest = &enemy;
        }
        coopCombat(world, bot, plan);
        if (nearest && (plan.targetId < 0 || plan.weaponKind == KNEE_WEAPON__STATIC))
        {
            plan.approach = distance(bot.pos, nearest->pos) > 600. ? nearest->pos : bot.pos;
            plan.move = direction(bot.pos, nearest->pos);
        }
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
    // A control in a raised recess is out of reach from below. Climb up first.
    bool const below = bot.unsupported && objective && (objective->task == Task::Switch || objective->task == Task::Button) && bot.sector != objective->sector
        && int64_t(bot.pos.z) - goal.z > (24 << 8) && !bot.underwater && !room.moving && !world.rooms[objective->sector].moving
        && directPaths[objective->sector].first;
    if (objective && !below && objective->gate != GateUse::Disembark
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
            if (objective->gate == GateUse::Ordinary && hasBullets(world, bot)) plan.weapon = clearingWeapon(world, bot);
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
        plan.latching = objective->latching;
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
        if (bot.unsupported && !world.carousels.empty() && edge && passCarousel(world, bot, *edge, control ? control->sector : goalSector, plan))
        {
            coopCombat(world, bot, plan);
            return plan;
        }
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
        if (edge && edge->walkway >= 0 && followWalkway(world, bot, *edge, plan)) return plan;
        for (auto const& door : world.innerDoors)
        {
            if (door.room != bot.sector || bot.shrunk) continue;
            auto const& a = door.hinge;
            auto const& b = door.latch;
            double const x = double(b.x) - a.x, y = double(b.y) - a.y, length = std::hypot(x, y);
            if (door.moving && distance(bot.pos, a) < length + 420.)
            {
                // Wait until the leaf has come to rest.
                plan.approach = bot.pos;
                plan.precise = true;
                plan.move = plan.look = bot.angle;
                coopCombat(world, bot, plan);
                return plan;
            }
            if (door.open || door.moving) continue;
            auto const crosses = [&](vec3_t const& from, vec3_t const& to) {
                double const u = double(to.x) - from.x, v = double(to.y) - from.y;
                double const beyond = x * (double(to.y) - a.y) - y * (double(to.x) - a.x);
                double const before = x * (double(from.y) - a.y) - y * (double(from.x) - a.x);
                double const first = u * (double(a.y) - from.y) - v * (double(a.x) - from.x);
                double const second = u * (double(b.y) - from.y) - v * (double(b.x) - from.x);
                return before * beyond < 0. && first * second < 0.;
            };
            vec3_t bend = waypoint;
            CornerTurn turn;
            nextBend(bot, edge, waypoint, bend, turn);
            if (!crosses(bot.pos, bend) && (distance(bot.pos, b) > 900. || !crosses(bend, waypoint))) continue;
            double const side = x * (double(bot.pos.y) - a.y) - y * (double(bot.pos.x) - a.x);
            // Stand clear of the leaf while it swings.
            if (door.clear[side > 0.]) plan.approach = door.sides[side > 0.];
            else
            {
                double const reach = clamp(std::abs(side) / length, length + 180., length + 400.) * (side < 0. ? -1. : 1.) / length;
                plan.approach = { int((a.x + b.x) / 2 - y * reach), int((a.y + b.y) / 2 + x * reach), bot.pos.z };
            }
            plan.precise = true;
            plan.look = direction(bot.pos, { int(b.x - x * .25), int(b.y - y * .25), bot.pos.z });
            plan.move = direction(bot.pos, plan.approach);
            plan.doorSector = door.leaf;
            // Something else may stand there. Then this has to do.
            plan.open = distance(bot.pos, plan.approach) < 100. || bot.stuck > 5;
            coopCombat(world, bot, plan);
            return plan;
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
            && (seekWeapon || (objective && ((objective->task == Task::Card && !objective->tag) || objective->task == Task::Button
                || (objective->task == Task::Switch && (distance(bot.pos, goal) < 2200.
                    || (objective->access && std::abs(int64_t(goal.z) - bot.pos.z) < LongDrop))))))
            && !clearWalk(bot, bot.pos, waypoint, true, seekWeapon && !bot.cliff);
        // Finish going around a corner even if the reason above lapses on the way.
        bool const turning = bot.unsupported && bot.grounded && room.concave && edge && edge->passage == Passage::Walk
            && edge->blocker < 0 && edge->rise <= bot.step && bot.turningTo == edge->id
            && !clearWalk(bot, bot.pos, waypoint, true);
        bool const cubicles = !edge && std::any_of(world.innerDoors.begin(), world.innerDoors.end(), [&](InnerDoor const& door) { return door.room == bot.sector; });
        // Neither a target nor a switch can be reached through a wall.
        bool const cornered = bot.unsupported && bot.grounded && !edge && hasGoal && !clearWalk(bot, bot.pos, waypoint, true);
        bool const followRoomBends = blockedApproach || turning || cornered || localBossSupply || cubicles || (range > 1100. && (objective || catchingUp
            || (bot.unsupported && !soloBoss && (supply >= 0 || approachAlly) && !edge && room.concave)));
        if ((objective || catchingUp) && bot.surfaceWater && room.damaging && range > 1400. && !bot.jetpack && !bot.inventory[GET_BOOTS])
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
            plan.takeFall = bot.desperate && !world.rooms[edge->destination].severeHazard && fallDamage(-edge->rise) < bot.health;
            if (objective && objective->task == Task::Jetpack && edge->destination == goalSector)
                plan.jetpackLanding = goalSector;
            // A jetpack gets the bot out of there again.
            else if (bot.unsupported && bot.inventory[GET_JETPACK] > 400 && world.rooms[edge->destination].jetpackPit)
                plan.jetpackLanding = edge->destination;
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
            if (edge->passage == Passage::Dash)
            {
                plan.portal = -1;
                plan.dashTo = edge->destination;
                plan.move = plan.look = direction(bot.pos, edge->arrival);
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
                plan.crouch |= edge->crawl;
                plan.precise = true;
                plan.approach = waypoint;
                if (edge->hop)
                {
                    double const dx = double(edge->arrival.x) - edge->pos.x, dy = double(edge->arrival.y) - edge->pos.y;
                    double const aside = std::abs((double(bot.pos.x) - edge->pos.x) * dy - (double(bot.pos.y) - edge->pos.y) * dx);
                    if (aside < 40. * std::hypot(dx, dy)) plan.approach = edge->arrival;
                    plan.move = plan.look = direction(bot.pos, plan.approach);
                    return plan;
                }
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
                if (!world.coop) plan.speed = 48;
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
                if (world.coop && (objective || bot.unsupported) && bot.grounded && !bot.shrunk && !bot.surfaceWater && !bot.underwater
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
                // Save the fuel for climbs which are too high to jump.
                int const easyRise = !bot.unsupported || world.tick - bot.enteredAt > 15 * TickRate ? 28 << 8
                    : room.shallow ? WaterClimb : JumpRise;
                plan.climb = (edge->rise > easyRise || (bot.jetpack && leavingDanger))
                    && waypoint.z - bot.pos.z < -(5 << 8);
                // The jetpack keeps the player too far below the ceiling to
                // clear the sill of a duct. An ordinary jump can.
                if (world.coop && world.rooms[edge->destination].crawlspace && edge->rise > 0 && edge->rise <= DuctRise)
                    plan.climb = false;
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
                else if (edge->narrow && range < 450. && !world.coop) plan.speed = 38;
                if (edge->blocker >= 0 && !plan.jump && !bot.shielded && !bot.shrunk
                    && (room.crawlspace || plan.duct.sector >= 0 || !opponent || !opponent->visible))
                {
                    plan.blocker = edge->blocker;
                    plan.weapon = clearingWeapon(world, bot);
                    if (!world.coop) plan.speed = 36;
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
                        if (!world.coop) plan.speed = 48;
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
            plan.latching = true;
            plan.open = true;
            plan.look = direction(bot.pos, control->pos);
            // Slow down only to stop in front of the switch.
            plan.speed = range < 450. ? 15 : world.coop ? 80 : 48;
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
            // The way to a door control may differ from that to the goal.
            for (auto const& portal : room.portals)
                if (plan.portal >= 0 && portal.id == plan.portal) { e = &portal; break; }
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
                             plan.jetpackLanding >= 0 ? plan.jetpackLanding : plan.pool, false, refugeSector >= 0);
        if (plan.look < 0) plan.look = plan.move;
        coopCombat(world, bot, plan);
        if (soloBoss && bot.grounded && bot.stuck >= 6 && !plan.crouch && !bot.shrunk
            && plan.pickup >= 0 && world.pickups[plan.pickup].kind == PickupKind::Armor)
            plan.jump = true;
        // Avoid charging into close range while trying to line up a shot.
        // Keep full speed for jumps, rescue attempts and dangerous floors.
        // Someone who walks is a sitting duck for the monsters.
        if (!world.coop && plan.targetId >= 0 && plan.weaponKind != KNEE_WEAPON__STATIC && bot.grounded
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

// Fly up to an exit which is too high to jump to, whatever else the bot does
// on the way. Switching the jetpack off to turn a corner means starting over.
void climbToExit(Snapshot const& world, int slot, Plan& plan)
{
    auto const& bot = world.players[slot];
    if (!world.duke || !bot.unsupported || bot.inventory[GET_JETPACK] <= 0 || plan.portal < 0
        || plan.jumpTo >= 0 || plan.throwBomb || !validSector(bot.sector)) return;
    auto const& portals = world.rooms[bot.sector].portals;
    auto const exit = std::find_if(portals.begin(), portals.end(), [&](Portal const& edge) {
        return edge.id == plan.portal && edge.passage == Passage::Walk && edge.rise > HighestJump; });
    if (exit == portals.end()) return;
    // On a bridge over the room, the exit may already be level with the bot.
    if (bot.grounded && int64_t(bot.pos.z) - exit->arrival.z <= bot.step) return;
    plan.climb = 1;
    plan.toggleJetpack = !bot.jetpack;
    // Come back down after overshooting it, but not below its sill.
    int64_t const above = int64_t(exit->arrival.z) - bot.pos.z;
    plan.jump = above < -(4 << 8);
    plan.crouch = above > (24 << 8);
    if (exit->lowEntry)
    {
        // Eye level is above the lintel of a low opening. Hover in the middle
        // of the gap the player's body fits through.
        int64_t const sill = int64_t(exit->arrival.z) + world.height - (world.rooms[bot.sector].shallow ? 4 << 8 : bot.step);
        int64_t const middle = (sill + exit->ceiling + (4 << 8)) / 2;
        plan.jump = bot.pos.z > middle + (4 << 8);
        plan.crouch = bot.pos.z < middle - (4 << 8);
    }
}

// Changing weapons in front of a small boss costs dearly. Have the shrinker
// in hand before it comes into sight.
void raiseShrinker(Snapshot const& world, BotState const& bot, Plan& plan)
{
    if (!world.duke || !world.coop || !bot.unsupported || bot.shrunk || plan.weapon >= 0 || plan.targetId >= 0 || plan.throwBomb
        || plan.placeMine || plan.demolitionTarget >= 0 || bot.fuse || bot.thrown) return;
    Threat const* foe = nullptr;
    for (auto const& enemy : bot.threats)
    {
        if (enemy.health <= 0 || enemy.shrunk || enemy.shrinking) continue;
        double const range = distance(bot.pos, enemy.pos);
        if (enemy.miniboss && range < 9000.)
        {
            if (!foe || range < distance(bot.pos, foe->pos)) foe = &enemy;
        }
        else if (enemy.visible) return;
    }
    if (!foe) return;
    int const kind = soloWeapon(world, bot, *foe, distance(bot.duel.active ? bot.duel.corner : bot.pos, foe->pos), false);
    if (kind != SHRINKER_WEAPON__STATIC && (!bot.duel.active || (kind != RPG_WEAPON__STATIC && kind != DEVISTATOR_WEAPON__STATIC))) return;
    plan.weapon = world.weaponIds[kind];
    plan.raise = true;
}

// Wait until the last canister has blown up instead of running into it.
void awaitBlasts(BotState const& bot, Plan& plan)
{
    if (!bot.blastWays || !bot.grounded || bot.crossing >= 0 || plan.jump || plan.jumpTo >= 0 || plan.takeFall || bot.drift.z) return;
    int const move = plan.precise ? direction(bot.pos, plan.approach) : plan.move;
    if (!(bot.blastWays & (1 << (((move + 64) & 2047) / 128)))) return;
    plan.precise = plan.waitingForTransport = true;
    plan.approach = bot.pos;
    plan.sprint = false;
    plan.climb = 0;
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
        climbToExit(world, p, result[p]);
        raiseShrinker(world, world.players[p], result[p]);
        awaitBlasts(world.players[p], result[p]);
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

// Where does the beam of a tripmine run? The mine looks out from a little in
// front of the wall, which can be another sector.
bool traceBeam(int i, vec3_t& from, vec3_t& to)
{
    auto const& s = sprite[i];
    int const angle = normalizeAngle(actor[i].t_data[5]);
    from = { s.x + (sintable[(angle + 512) & 2047] >> 9), s.y + (sintable[angle] >> 9), s.z - (3 << 8) };
    int16_t sect = s.sectnum;
    updatesector(from.x, from.y, &sect);
    if (!validSector(sect)) sect = s.sectnum;
    hitdata_t hit{};
    hitscan(&from, sect, sintable[(angle + 512) & 2047], sintable[angle], 0, &hit, CLIPMASK1 & 0xffff);
    if (hit.sect < 0) return false;
    to = { hit.x, hit.y, hit.z };
    return true;
}

// Is this at the bottom of a pit which is too deep to jump into?
bool deadlyPit(spritetype const& item)
{
    auto const& pit = sector[item.sectnum];
    if (!DUKE || !rules::coop() || pit.lotag || (pit.floorstat & 2) || std::abs(int64_t(pit.floorz) - item.z) > LongDrop) return false;
    bool rim = false;
    for (int w = pit.wallptr, end = w + pit.wallnum; w < end; ++w)
    {
        int const next = wall[w].nextsector;
        if (!validSector(next) || sector[next].floorz == sector[next].ceilingz) continue;
        int const tag = sector[next].lotag;
        if ((tag && tag != 32767) || fallDamage(int(clamp<int64_t>(int64_t(pit.floorz) - getflorzofslope(next, wall[w].x, wall[w].y), 0, INT32_MAX))) < 50) return false;
        rim = true;
    }
    return rim;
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
                bool const available = s.xrepeat > 0 && !(s.cstat & 32768) && !deadlyPit(s);
                if (available || item.kind == PickupKind::Armor)
                    world.pickups.push_back({ { s.x, s.y, s.z - world.height }, s.sectnum, index, s.picnum, i,
                                              item.kind, available, GTFLAGS(GAMETYPE_WEAPSTAY) && s.owner == i, item.value });
                break;
            }
            if (world.duke && s.picnum == TRIPBOMB && s.xrepeat > 0)
            {
                vec3_t from, to;
                if (traceBeam(i, from, to)) world.mines.push_back({ from, to, s.owner, i, s.sectnum });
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

// A doorway can be split into several short walls, as around a curved door or
// where the room outside is made of two sectors. Join the open walls on both
// sides, and find where the player's center can cross this one.
bool jointSeam(int from, int wallNum, vec3_t& seam)
{
    auto const& a = wall[wallNum];
    if (a.nextwall < 0) return false;
    int const inner = a.nextsector;
    auto const open = [&](int w) {
        auto const& edge = wall[w];
        if (!validSector(edge.nextsector) || (edge.cstat & 1)) return false;
        if (edge.nextsector == from) return true;
        auto const& outer = sector[edge.nextsector];
        int32_t cz, fz, fromCz, fromFz, innerCz, innerFz;
        getzsofslope(edge.nextsector, edge.x, edge.y, &cz, &fz);
        getzsofslope(from, seam.x, seam.y, &fromCz, &fromFz);
        getzsofslope(inner, seam.x, seam.y, &innerCz, &innerFz);
        return !isanearoperator(outer.lotag) && std::abs(int64_t(fz) - fromFz) <= (4 << 8)
            && std::max(cz, innerCz) <= std::max(fromCz, innerCz) + (4 << 8);
    };
    int first = a.nextwall, last = wall[first].point2;
    for (int n = 0; n < sector[inner].wallnum && last != a.nextwall && open(last); ++n) last = wall[last].point2;
    if (last == a.nextwall) return false; // An island. It has no jambs.
    for (int n = 0; n < sector[inner].wallnum; ++n)
    {
        int const previous = lastwall(first);
        if (previous < 0 || !open(previous)) break;
        first = previous;
    }
    auto const& start = wall[first];
    auto const& finish = wall[last];
    double const x = double(finish.x) - start.x, y = double(finish.y) - start.y, length = std::hypot(x, y);
    if (length < NarrowPortalWidth) return false;
    auto const& b = wall[a.point2];
    double const p = ((double(a.x) - start.x) * x + (double(a.y) - start.y) * y) / length;
    double const q = ((double(b.x) - start.x) * x + (double(b.y) - start.y) * y) / length;
    double const low = std::max(std::min(p, q), 166.), high = std::min(std::max(p, q), length - 166.);
    if (high <= low || p == q) return false;
    double const t = ((low + high) * .5 - p) / (q - p);
    seam.x = int(a.x + (double(b.x) - a.x) * t);
    seam.y = int(a.y + (double(b.y) - a.y) * t);
    return true;
}

bool slidingLeaf(int sectorNum)
{
    for (int i = headspritesect[sectorNum]; i >= 0; i = nextspritesect[i])
        if (sprite[i].statnum == STAT_EFFECTOR && sprite[i].lotag == SE_15_SLIDING_DOOR) return true;
    return false;
}

// The panel of an open sliding door stands inside its own sector. Find where
// a player fits past it. The gap between two leaves can span both sectors.
// Sweep halfway up the opening, since a cabinet is too low to walk into.
bool openLeafSeam(int from, int wallNum, int width, int z, vec3_t& seam)
{
    auto const& a = wall[wallNum];
    auto const& b = wall[a.point2];
    double const tx = (double(b.x) - a.x) / width, ty = (double(b.y) - a.y) / width;
    int const count = clamp(width / 48, 2, 40);
    int best = -1;
    for (int n = 1; n < count; ++n)
    {
        if (best >= 0 && std::abs(2 * n - count) >= std::abs(2 * best - count)) continue;
        double const along = double(width) * n / count;
        int const x = a.x + int(tx * along - ty * 200.), y = a.y + int(ty * along + tx * 200.);
        // The threshold in front can be too shallow to stand in.
        int16_t sect = from;
        updatesector(x, y, &sect);
        if (!validSector(sect) || sect == a.nextsector) continue;
        vec3_t pos{ x, y, z };
        clipmove(&pos, &sect, int(ty * 400.) * 16384, int(-tx * 400.) * 16384, 164, 4 << 8, 4 << 8, CLIPMASK0 & 0xffff);
        if (validSector(sect) && distance(pos, { x, y, 0 }) > 300.) best = n;
    }
    if (best < 0) return false;
    seam.x = a.x + int(tx * width * best / count);
    seam.y = a.y + int(ty * width * best / count);
    return true;
}

bool risingFloor(int sectorNum)
{
    if (GetAnimationGoal(&sector[sectorNum].floorz) >= 0) return true;
    for (int i = headspritesect[sectorNum]; i >= 0; i = nextspritesect[i])
        if (sprite[i].statnum == STAT_EFFECTOR && sprite[i].lotag == SE_31_FLOOR_RISE_FALL && actor[i].t_data[0]) return true;
    return false;
}

// Ticks left until a shrunken player starts to grow again.
int shrunkFor(DukePlayer_t const& p)
{
    constexpr int ShrunkTicks = 270;
    return std::max(0, ShrunkTicks - int(AC_COUNT(actor[p.i].t_data)));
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

bool comboSwitch(int pic)
{
    for (int const base : { DIPSWITCH, TECHSWITCH, ALIENSWITCH })
        if (pic == base || pic == base + 1) return true;
    return false;
}

// Combination switches are correct when lit exactly if their hitag is one.
bool comboSet(spritetype const& s)
{
    bool const on = s.picnum == DIPSWITCH + 1 || s.picnum == TECHSWITCH + 1 || s.picnum == ALIENSWITCH + 1;
    return on == (s.hitag == 1);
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
            if (edge.controlTag || edge.escapeOnly || (edge.rise > HighestJump && edge.passage == Passage::Walk)) continue;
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
            // Let it line up before deciding to turn it back.
            if (room.turning) return -1;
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
    }
    // Any kind of switch can turn off a field.
    if (switchAccessMask(s) <= 0)
    {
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

bool shrinkableEnemy(spritetype const& s)
{
    // The final bosses, drones and newbeasts are immune.
    if (!DUKE) return false;
    if (bossTile(s.picnum) || s.picnum == BOSS1STAYPUT) return s.pal != 0;
    for (int tile : { LIZTROOP, LIZTROOPRUNNING, LIZTROOPSTAYPUT, LIZTROOPSHOOT, LIZTROOPJETPACK, LIZTROOPDUCKING, PIGCOP, PIGCOPSTAYPUT,
                      PIGCOPDIVE, LIZMAN, LIZMANSTAYPUT, LIZMANSPITTING, LIZMANJUMP, OCTABRAIN, OCTABRAINSTAYPUT, COMMANDER, COMMANDERSTAYPUT })
        if (s.picnum == tile) return true;
    return false;
}

bool shrunkEnemy(spritetype const& s)
{
    return shrinkableEnemy(s) && s.xrepeat < 24 && s.yrepeat < 24;
}

// The largest size of each enemy so far, together with its picture.
std::array<std::pair<int16_t, uint8_t>, MAXSPRITES> enemySizes{};

// After a hit it takes a while to get small.
bool shrinkingEnemy(int i)
{
    auto const& s = sprite[i];
    if (!shrinkableEnemy(s)) return false;
    auto& size = enemySizes[i];
    if (size.first != s.picnum || s.xrepeat > size.second) size = { s.picnum, s.xrepeat };
    return s.xrepeat + 2 < size.second;
}

vec3_t velocity(spritetype const& s);

// Is one of the player's own shrink rays about to reach this enemy?
bool rayUnderway(DukePlayer_t const& p, int target)
{
    for (int i = headspritestat[STAT_PROJECTILE]; i >= 0; i = nextspritestat[i])
    {
        auto const& shot = sprite[i];
        if (shot.picnum != SHRINKSPARK || shot.owner != p.i || shot.xvel <= 0) continue;
        double const dx = sintable[(shot.ang + 512) & 2047] / 16384., dy = sintable[shot.ang & 2047] / 16384.;
        double const x = double(sprite[target].x) - shot.x, y = double(sprite[target].y) - shot.y;
        double const along = x * dx + y * dy;
        // Another enemy beside the one which it is meant for doesn't count.
        auto const motion = velocity(sprite[target]);
        bool const still = !motion.x && !motion.y;
        if (along > 0. && std::abs(x * dy - y * dx) < (still ? 250. + along * .03 : 400. + along * .2)) return true;
    }
    return false;
}

// An enemy without any strength left may still fight on: it only dies as its
// script handles the next hit. A corpse stops blocking shots within a second.
bool aliveEnemy(int i)
{
    static std::array<std::pair<uint32_t, int>, MAXSPRITES> spent{}; // Last tick seen that way, and for how long.
    auto const& s = sprite[i];
    if (s.extra > 0) return true;
    if (!DUKE || !rules::coop() || s.picnum == APLAYER || (s.cstat & 33024) != 256) return false;
    auto& entry = spent[i];
    uint32_t const elapsed = currentTick - entry.first;
    if (elapsed > 2 * PlanningInterval) entry.second = 0;
    else entry.second += int(elapsed);
    entry.first = currentTick;
    return entry.second > int(TickRate);
}

vec3_t spriteCenter(int p)
{
    auto const& s = sprite[p];
    return { s.x, s.y, s.z - 2 * (s.yrepeat * tilesiz[s.picnum].y) };
}

// Is there a pipebomb the player can still set off?
bool ownBomb(DukePlayer_t const& p)
{
    if (!p.hbomb_on || !DUKE) return p.hbomb_on != 0;
    for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
            if (sprite[i].picnum == HEAVYHBOMB && sprite[i].owner == p.i && sprite[i].xrepeat) return true;
    return false;
}

// Would a bomb over there set off tripmines which reach this place? Each one
// sets off the others around it.
bool minesNear(vec3_t const& bomb, vec3_t const& pos, int sectorNum)
{
    std::vector<int> idle, lit;
    for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR, STAT_STANDABLE })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
            if (sprite[i].picnum == TRIPBOMB && sprite[i].xrepeat && validSector(sprite[i].sectnum) && distance(sprite[i].xyz, bomb) < 12000.)
                (distance(sprite[i].xyz, bomb) < g_pipebombRadius ? lit : idle).push_back(i);
    for (size_t at = 0; at < lit.size(); ++at)
    {
        auto const& mine = sprite[lit[at]];
        if (distance(mine.xyz, pos) < g_tripbombRadius + 100. && visible(pos, sectorNum, spriteCenter(lit[at]), mine.sectnum)) return true;
        for (size_t n = 0; n < idle.size();)
            if (distance(sprite[idle[n]].xyz, mine.xyz) < g_tripbombRadius)
            {
                lit.push_back(idle[n]);
                idle.erase(idle.begin() + n);
            }
            else ++n;
    }
    return false;
}

// Would the player's own pipebombs hurt someone standing here?
bool inOwnBlast(DukePlayer_t const& p, vec3_t const& pos, int sectorNum)
{
    if (!DUKE || !rules::coop()) return false;
    for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            auto const& bomb = sprite[i];
            if (bomb.picnum != HEAVYHBOMB || bomb.owner != p.i || !bomb.xrepeat || !validSector(bomb.sectnum)) continue;
            if (minesNear(bomb.xyz, pos, sectorNum)) return true;
            if (distance(pos, bomb.xyz) > g_pipebombRadius + 200.) continue;
            if (visible(pos, sectorNum, { bomb.x, bomb.y, bomb.z - (12 << 8) }, bomb.sectnum)
                || visible({ pos.x, pos.y, pos.z + (24 << 8) }, sectorNum, { bomb.x, bomb.y, bomb.z - (4 << 8) }, bomb.sectnum)) return true;
        }
    return false;
}

void findShelter(Snapshot const& world, BotState& bot, DukePlayer_t const& p)
{
    if (!inOwnBlast(p, bot.pos, bot.sector)) return;
    struct Stop { int room; vec3_t pos; double trip; };
    std::vector<Stop> stops{ { bot.sector, bot.pos, 0. } };
    std::vector<int> seen{ bot.sector };
    double nearest = 9000.;
    for (size_t at = 0; at < stops.size() && at < 48; ++at)
    {
        auto const stop = stops[at];
        for (auto const& portal : world.rooms[stop.room].portals)
        {
            auto const& next = world.rooms[portal.destination];
            if (portal.passage != Passage::Walk || portal.rise > p.autostep || portal.rise < -LongDrop || portal.moving
                || next.damaging || next.severeHazard) continue;
            // Step well aside from the opening, too.
            double const trip = stop.trip + distance(stop.pos, portal.pos);
            if (trip >= nearest) continue;
            vec3_t const inner{ (portal.pos.x + next.center.x) / 2, (portal.pos.y + next.center.y) / 2, portal.pos.z };
            for (auto const& pos : { portal.pos, inner, next.center })
            {
                double const total = trip + distance(portal.pos, pos);
                if (total >= nearest || !inside_p(pos.x, pos.y, portal.destination)) continue;
                vec3_t const eye{ pos.x, pos.y, getflorzofslope(portal.destination, pos.x, pos.y) - world.height };
                if (inOwnBlast(p, eye, portal.destination)) continue;
                nearest = total;
                bot.shelter = eye;
                bot.shelterSector = portal.destination;
            }
            if (std::find(seen.begin(), seen.end(), portal.destination) != seen.end()) continue;
            seen.push_back(portal.destination);
            stops.push_back({ portal.destination, portal.pos, trip });
        }
    }
}

// A visible spot can still be too close to a wall for the player's body.
bool hasStandingRoom(vec3_t const& pos, int sectorNum)
{
    vec3_t moved = pos;
    int16_t sec = sectorNum;
    return pushmove(&moved, &sec, 164, 4 << 8, 4 << 8, CLIPMASK0) >= 0 && distance(pos, moved) < 32.;
}

bool reactorRunning(int index)
{
    return DUKE && (sprite[index].picnum == REACTOR || sprite[index].picnum == REACTOR2)
        && sprite[index].xrepeat && !actor[index].t_data[1] && !actor[index].t_data[4];
}

// Explosive canisters may be wired to a false floor or wall. One bullet sets
// off every canister with the same tag, so shoot from outside the blast.
void addCharges(Snapshot& world, std::vector<int> const& hops)
{
    if (!DUKE) return;
    for (int j = headspritestat[STAT_EFFECTOR]; j >= 0; j = nextspritestat[j])
    {
        auto const& blast = sprite[j];
        if (blast.lotag != SE_13_EXPLOSIVE || blast.hitag <= 0 || actor[j].t_data[2] || !validSector(blast.sectnum)) continue;
        std::vector<int> charges;
        for (int i = headspritestat[STAT_STANDABLE]; i >= 0; i = nextspritestat[i])
            if (sprite[i].picnum == SEENINE && sprite[i].hitag == blast.hitag && sprite[i].xrepeat
                && sprite[i].shade != -32 && sprite[i].shade != -33 && validSector(sprite[i].sectnum))
                charges.push_back(i);
        if (std::any_of(world.objectives.begin(), world.objectives.end(), [&](Objective const& known) {
                return known.task == Task::Charge && sprite[known.sprite].hitag == blast.hitag; })) continue;
        int found = 0;
        for (int i : charges)
        {
            auto const aim = spriteCenter(i);
            bool placed = false;
            for (int reach : { 2600, 3400, 4400 })
            {
                for (int angle = 0; angle < 2048 && !placed; angle += 128)
                {
                    vec3_t pos{ aim.x + mulscale14(reach, sintable[(angle + 512) & 2047]),
                                aim.y + mulscale14(reach, sintable[angle]), aim.z };
                    int16_t sec = sprite[i].sectnum;
                    updatesector(pos.x, pos.y, &sec);
                    if (!validSector(sec)) continue;
                    auto const& room = world.rooms[sec];
                    if (room.damaging || room.severeHazard || room.deepPit || room.moving) continue;
                    // The blast can also drop the floor under the shooter.
                    if (sec == blast.sectnum) continue;
                    if (hops[sec] != INT32_MAX && hops[blast.sectnum] >= hops[sec]) continue;
                    pos.z = getflorzofslope(sec, pos.x, pos.y) - world.height;
                    if (std::abs(int64_t(aim.z) - pos.z) > (128 << 8)) continue;
                    if (std::any_of(charges.begin(), charges.end(), [&](int other) {
                            return distance(pos, sprite[other].xyz) < g_seenineRadius + 256.; })) continue;
                    if (!visible(pos, sec, aim, sprite[i].sectnum)) continue;
                    if (!hasStandingRoom(pos, sec)) continue;
                    int const priority = hops[blast.sectnum] == INT32_MAX ? 0 : 78000;
                    world.objectives.push_back({ pos, aim, sec, i, 0, 0, Task::Charge, priority });
                    placed = true;
                }
                if (placed) break;
            }
            // A few alternatives are enough if one position proves awkward.
            if (placed && ++found == 3) break;
        }
    }
}

// A destroyed reactor sets off the master switches which share its hitag. A few
// bullets will do, but the blast hurts everyone in sight within 4096 units.
struct ReactorSpot { int core; vec3_t pos; uint32_t tick; };
std::vector<ReactorSpot> reactorSpots; // Places which recently had a clear shot.

void addReactors(Snapshot& world, std::vector<int> const& hops)
{
    if (!DUKE || !world.coop) return;
    reactorSpots.erase(std::remove_if(reactorSpots.begin(), reactorSpots.end(), [&](ReactorSpot const& spot) {
        return world.tick - spot.tick > 6 * TickRate; }), reactorSpots.end());
    // Can this room be entered from the room below without a high climb?
    auto const entered = [&](int room, int below) {
        std::vector<bool> leads(numsectors);
        std::vector<int> queue{ room };
        leads[room] = true;
        for (size_t at = 0; at < queue.size() && !leads[below]; ++at)
            for (int n = 0; n < numsectors; ++n)
                if (!leads[n] && std::any_of(world.rooms[n].portals.begin(), world.rooms[n].portals.end(), [&](Portal const& p) {
                        return p.destination == queue[at] && (p.passage != Passage::Walk || p.rise <= HighestJump); }))
                {
                    leads[n] = true;
                    queue.push_back(n);
                }
        return bool(leads[below]);
    };
    // They only become active once a player has seen them.
    for (int const list : { STAT_ACTOR, STAT_ZOMBIEACTOR })
    for (int i = headspritestat[list]; i >= 0; i = nextspritestat[i])
    {
        auto const& core = sprite[i];
        if (!reactorRunning(i) || !validSector(core.sectnum)) continue;
        int door = -1;
        bool ramp = false;
        for (int k = headspritestat[STAT_STANDABLE]; k >= 0 && door < 0; k = nextspritestat[k])
        {
            if (sprite[k].picnum != MASTERSWITCH || sprite[k].hitag != core.hitag || sprite[k].yvel || !sprite[k].lotag) continue;
            for (int j = headspritestat[STAT_ACTIVATOR]; j >= 0 && door < 0; j = nextspritestat[j])
                if (sprite[j].picnum == ACTIVATOR && sprite[j].lotag == sprite[k].lotag && validSector(sprite[j].sectnum))
                    door = sprite[j].sectnum;
            // It also starts the earthquakes in its own sector. The floor
            // tilts and can form a ramp to a ledge which was out of reach.
            if (!validSector(sprite[k].sectnum)) continue;
            for (int j = headspritesect[sprite[k].sectnum]; j >= 0 && door < 0; j = nextspritesect[j])
            {
                if (sprite[j].statnum != STAT_EFFECTOR || sprite[j].lotag != SE_2_EARTHQUAKE || actor[j].t_data[0]
                    || !actor[j].t_data[5]) continue;
                for (auto const& side : world.rooms[sprite[k].sectnum].portals)
                    for (auto const& ledge : world.rooms[side.destination].portals)
                        if (door < 0 && ledge.passage == Passage::Walk && ledge.rise > HighestJump && !entered(ledge.destination, side.destination))
                            door = ledge.destination, ramp = true;
            }
        }
        if (door < 0) continue;
        auto const aim = spriteCenter(i);
        // With the doors shut there may be no line of sight from afar. Go
        // closer then: opening them on the way reveals the better spots.
        for (int reach : { 5000, 4400, 3600, 2800, 2000, 1400, 1000 })
        {
            int found = 0;
            for (int angle = 0; angle < 2048; angle += 128)
            {
                vec3_t pos{ aim.x + mulscale14(reach, sintable[(angle + 512) & 2047]),
                            aim.y + mulscale14(reach, sintable[angle]), aim.z };
                int16_t sec = core.sectnum;
                updatesector(pos.x, pos.y, &sec);
                if (!validSector(sec)) continue;
                auto const& room = world.rooms[sec];
                if (room.damaging || room.severeHazard || room.deepPit || room.moving) continue;
                pos.z = getflorzofslope(sec, pos.x, pos.y) - world.height;
                if (std::abs(int64_t(aim.z) - pos.z) > (int64_t(reach) << 3)) continue;
                // Pillars circling the core interrupt the line of fire. Wait
                // for the next gap instead of looking for another place.
                auto const seen = std::find_if(reactorSpots.begin(), reactorSpots.end(), [&](ReactorSpot const& spot) {
                    return spot.core == i && spot.pos.x == pos.x && spot.pos.y == pos.y; });
                if (visible(pos, sec, aim, core.sectnum))
                {
                    if (seen != reactorSpots.end()) seen->tick = world.tick;
                    else reactorSpots.push_back({ i, pos, world.tick });
                }
                else if (seen == reactorSpots.end()) continue;
                if (!hasStandingRoom(pos, sec)) continue;
                if (!found)
                {
                    // Stacked reactors set off the same switches. Settle on
                    // the one which can be hit from further away.
                    auto const sameCore = [&](Objective const& known) {
                        return known.task == Task::Charge && known.sprite != i && reactorRunning(known.sprite)
                            && sprite[known.sprite].hitag == core.hitag && sprite[known.sprite].sectnum == core.sectnum; };
                    auto const other = std::find_if(world.objectives.begin(), world.objectives.end(), sameCore);
                    if (other != world.objectives.end())
                    {
                        found = 1;
                        if (distance(other->pos, other->aim) > reach - 100.) break;
                        world.objectives.erase(std::remove_if(world.objectives.begin(), world.objectives.end(), sameCore), world.objectives.end());
                        found = 0;
                    }
                }
                int const priority = ramp || hops[door] == INT32_MAX || hops[door] < hops[sec] ? 78000 : 0;
                world.objectives.push_back({ pos, aim, sec, i, 0, 0, Task::Charge, priority });
                if (++found == 4) break;
            }
            if (found) break;
        }
    }
}

// Is this the control of a closed door which closes automatically, or by
// stepping on a plate behind it?
bool selfClosingDoorShut(int tag)
{
    if (!DUKE) return false;
    bool plate = false;
    for (int i = headspritestat[STAT_STANDABLE]; i >= 0; i = nextspritestat[i])
        plate |= sprite[i].picnum == TOUCHPLATE && sprite[i].lotag == tag;
    for (int i = headspritestat[STAT_ACTIVATOR]; i >= 0; i = nextspritestat[i])
    {
        auto const& s = sprite[i];
        if (s.picnum != ACTIVATOR || s.lotag != tag || !validSector(s.sectnum)
            || !isanearoperator(sector[s.sectnum].lotag)) continue;
        // Swinging doors keep track of being open in their tag.
        auto const& door = sector[s.sectnum];
        if ((door.lotag & 0xff) == ST_23_SWINGING_DOOR ? (door.lotag & 0x8000) != 0 : door.floorz != door.ceilingz) continue;
        if (plate) return true;
        for (int j = headspritesect[s.sectnum]; j >= 0; j = nextspritesect[j])
            if (sprite[j].statnum == STAT_EFFECTOR && sprite[j].lotag == SE_10_DOOR_AUTO_CLOSE) return true;
    }
    return false;
}

// Use positions on the playable side of a control. The switch itself can
// sit on a wall or in a recess too shallow to hold a player.
void addObjectives(Snapshot& world)
{
    auto const hops = exitDistances(world);
    addCharges(world, hops);
    addReactors(world, hops);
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
                    if (world.coop && !hasStandingRoom(pos, sec)) continue;
                    int const priority = hops[sprite[j].sectnum] == INT32_MAX ? 0 : 78000;
                    world.objectives.push_back({ pos, aim, sec, i, 0, 0, Task::Crack, priority });
                    break;
                }
                if (!world.coop) break;
                // A rocket goes off at once. Shoot from as far away as possible.
                // Prefer the room itself. A door on the way might shut.
                bool found = false;
                for (int const spot : { 2560, 2048, 1700, 1400, 1100, 832, -2560, -2048, -1700, -1400, -1100, -832 })
                {
                    int const reach = std::abs(spot);
                    for (int const turn : { 0, 128, -128, 256, -256, 384, -384 })
                    {
                        int const angle = (plate.ang + turn) & 2047;
                        vec3_t pos{ plate.x + mulscale14(reach, sintable[(angle + 512) & 2047]),
                                    plate.y + mulscale14(reach, sintable[angle]), plate.z };
                        int16_t sec = plate.sectnum;
                        updatesector(pos.x, pos.y, &sec);
                        if (!validSector(sec) || (spot > 0 && sec != plate.sectnum)) continue;
                        pos.z = getflorzofslope(sec, pos.x, pos.y) - world.height;
                        if (std::abs(int64_t(plate.z) - pos.z) > (64 << 8) || !visible(pos, sec, plate.xyz, plate.sectnum)
                            || !hasStandingRoom(pos, sec)) continue;
                        world.objectives.push_back({ pos, plate.xyz, sec, i, RocketShot, 0, Task::Crack,
                                                     hops[sprite[j].sectnum] == INT32_MAX ? 0 : 78000 });
                        found = true;
                        break;
                    }
                    if (found) break;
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
            if ((bossTile(s.picnum) || s.picnum == BOSS1STAYPUT) && s.extra > 0 && shrinkableEnemy(s) && !shrunkEnemy(s)) ++world.miniBosses;
            bool const button = s.picnum == NUKEBUTTON && !s.pal && !actor[i].t_data[0];
            int const access = switchAccessMask(s);
            bool const puzzle = comboSwitch(s.picnum);
            bool latching = !button && !puzzle && !(s.picnum >= MULTISWITCH && s.picnum <= MULTISWITCH + 3);
            int priority = 0;
            GateUse gate = GateUse::Ordinary;
            if (!button)
            {
                if (status != STAT_DEFAULT || s.lotag <= 0) continue;
                // Several platforms on one switch line up to form a bridge.
                bool const rafts = std::count_if(world.rooms.begin(), world.rooms.end(), [&](Room const& room) {
                    return room.train >= 0 && room.activatorTag == s.lotag; }) > 1;
                if (access == 0 && !rafts)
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
                // A door which shuts by itself leaves its switches on.
                bool const shutAgain = selfClosingDoorShut(s.lotag);
                if (gate == GateUse::Ordinary) priority = gatePriority(world, s, hops, gate);
                else priority = gate == GateUse::AwaitTrain ? 60000 : 18000;
                if (priority < 0) continue;
                if (puzzle)
                {
                    // The engine fires a combination when all of the other
                    // switches are set, so flipping a lone one always works.
                    int unset = 0;
                    for (int j = headspritestat[STAT_DEFAULT]; j >= 0; j = nextspritestat[j])
                        if (sprite[j].lotag == s.lotag && comboSwitch(sprite[j].picnum)) unset += !comboSet(sprite[j]);
                    int const others = unset - !comboSet(s);
                    if (others > 0 && comboSet(s)) continue;
                    latching = others == 0;
                    if (comboSet(s) || (s.hitag != 0 && s.hitag != 1))
                    {
                        bool operates = false;
                        for (int j = headspritestat[STAT_ACTIVATOR]; j >= 0; j = nextspritestat[j])
                            operates |= sprite[j].picnum == ACTIVATOR && sprite[j].lotag == s.lotag;
                        if (!operates) continue;
                        // Prefer one that opens a passage towards the exit.
                        bool const gateClosed = std::any_of(world.rooms.begin(), world.rooms.end(), [&](Room const& room) {
                            return std::any_of(room.portals.begin(), room.portals.end(), [&](Portal const& edge) {
                                return edge.controlTag == s.lotag && hops[edge.destination] < hops[s.sectnum];
                            });
                        });
                        if (gateClosed) priority = 60000;
                    }
                }
                else if (!priority && (s.picnum == LIGHTSWITCH || s.picnum == LIGHTSWITCH2 || s.picnum == SPACELIGHTSWITCH))
                {
                    bool const operates = rafts || std::any_of(world.rooms.begin(), world.rooms.end(), [&](Room const& room) {
                        return room.activatorTag == s.lotag && (room.floorTravel || room.ceilingTravel);
                    });
                    if (!operates) continue;
                    priority = 20000;
                }
                else if (!priority && access <= 0 && !shutAgain && s.picnum != DIPSWITCH2 && s.picnum != DIPSWITCH3 && s.picnum != SLOTDOOR
                         && s.picnum != SPACEDOORSWITCH && s.picnum != HANDSWITCH && s.picnum != PULLSWITCH
                         && s.picnum != FRANKENSTINESWITCH && s.picnum != POWERSWITCH1 && s.picnum != POWERSWITCH2
                         && s.picnum != LOCKSWITCH1 && s.picnum != MULTISWITCH)
                {
                    // A switch which is already on can still bring back a
                    // platform left out of reach. Try it when all else fails.
                    if (std::none_of(world.rooms.begin(), world.rooms.end(), [&](Room const& room) {
                            return room.activatorTag == s.lotag && !room.moving && room.floorTravel > JumpRise; })) continue;
                    priority = RecallPlatform;
                }
            }
            vec3_t pos = s.xyz;
            int16_t sec = s.sectnum;
            // Straight out from the control can fall exactly on a sector
            // seam, where the line of sight is unreliable. Try either side too.
            // An exit button only works when the solid wall seen beyond it
            // has no masked texture. Stand well clear of the wrong wall.
            auto const works = [&](int x, int y, int16_t from) {
                for (int const shift : { 0, 40, -40 })
                {
                    vec3_t eye = { x - mulscale14(shift, sintable[s.ang & 2047]), y + mulscale14(shift, sintable[(s.ang + 512) & 2047]), 0 };
                    int16_t sec = from;
                    updatesector(eye.x, eye.y, &sec);
                    if (!validSector(sec)) return false;
                    eye.z = getflorzofslope(sec, eye.x, eye.y) - world.height;
                    int const ang = getangle(s.x - eye.x, s.y - eye.y);
                    hitdata_t hit;
                    hitscan(&eye, sec, sintable[(ang + 512) & 2047], sintable[ang & 2047], 0, &hit, CLIPMASK0);
                    if (hit.wall < 0 || wall[hit.wall].overpicnum) return false;
                }
                return true;
            };
            // Any tagged sprite in front of a switch, even an unseen activator,
            // can catch the attempt to use it. Ask the engine what it finds.
            auto const usable = [&](int x, int y, int16_t from) {
                int const eye = getflorzofslope(from, x, y) - world.height;
                for (int height : { 0, ZOFFSET3, ZOFFSET2 })
                {
                    int16_t nearSector = -1, nearWall = -1, nearSprite = -1;
                    int32_t range = 0;
                    neartag(x, y, eye + height, from, getangle(s.x - x, s.y - y), &nearSector, &nearWall, &nearSprite, &range, 1280, 1, nullptr);
                    if (nearSprite >= 0) return nearSprite == i;
                    if (nearWall >= 0 || nearSector >= 0) return false;
                }
                return false;
            };
            bool const checked = DUKE && world.coop;
            for (int n = checked ? -42 : 0; n < 18; ++n)
            {
                static int constexpr Reach[] = { 512, 320, 192, -512, -320, -192 };
                static int constexpr Aside[] = { 0, 64, -64, 128, -128, 192, -192 };
                // First look for a spot that works, then for any spot in sight.
                int const spot = n < 0 ? n + 42 : n;
                int const reach = Reach[spot % 6], aside = Aside[spot / 6];
                int const x = s.x + mulscale14(reach, sintable[(s.ang + 512) & 2047]) - mulscale14(aside, sintable[s.ang & 2047]);
                int const y = s.y + mulscale14(reach, sintable[s.ang & 2047]) + mulscale14(aside, sintable[(s.ang + 512) & 2047]);
                int16_t dest = s.sectnum;
                updatesector(x, y, &dest);
                int const z = s.z - 1;
                if (!validSector(dest) || !cansee(x, y, z, dest, s.x, s.y, z, s.sectnum)) continue;
                if (n < 0 && !(button ? works(x, y, dest) : usable(x, y, dest))) continue;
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
                                         button ? Task::Button : Task::Switch, priority, gate,
                                         latching && gate == GateUse::Ordinary });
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

    if (DUKE && world.coop && std::any_of(world.objectives.begin(), world.objectives.end(),
            [](Objective const& obj) { return obj.task == Task::Crack; }))
        for (auto const& item : world.pickups)
            if (item.available && (item.kind == PickupKind::Weapon || item.kind == PickupKind::Ammo)
                && (item.kindIndex == HANDBOMB_WEAPON__STATIC || item.kindIndex == RPG_WEAPON__STATIC
                    || item.kindIndex == DEVISTATOR_WEAPON__STATIC))
                world.objectives.push_back({ item.pos, {}, item.sector, item.sprite, item.kindIndex, 0,
                    Task::Supply, CrackSupply });

    if (DUKE && world.coop && std::any_of(world.objectives.begin(), world.objectives.end(),
            [](Objective const& obj) { return obj.task == Task::Charge; }))
        for (auto const& item : world.pickups)
            if (item.available && (item.kind == PickupKind::Weapon || item.kind == PickupKind::Ammo)
                && (item.kindIndex == PISTOL_WEAPON__STATIC || item.kindIndex == SHOTGUN_WEAPON__STATIC
                    || item.kindIndex == CHAINGUN_WEAPON__STATIC))
                world.objectives.push_back({ item.pos, {}, item.sector, item.sprite, item.kindIndex, 0,
                    Task::Supply, ChargeSupply });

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
    if (!E_SpriteIsValid(index) || (sprite[index].cstat & 257) != 257) return false;
    int const pic = sprite[index].picnum;
    // A secret passage may start behind a toilet.
    return pic == FANSPRITE || pic == GRATE1 || (DUKE && rules::coop() && (pic == TOILET || pic == STALL));
}

int portalBlocker(int from, int wallNum, int height)
{
    if (wallNum < 0 || wallNum >= numwalls) return -1;
    auto const& a = wall[wallNum];
    auto const& b = wall[a.point2];
    double const width = distance({ a.x, a.y, 0 }, { b.x, b.y, 0 });
    if (width < NarrowPortalWidth) return -1;
    int const dx = int((double(b.y) - a.y) * 768. / width), dy = int((double(a.x) - b.x) * 768. / width);
    int x = int((int64_t(a.x) + b.x - dx) / 2), y = int((int64_t(a.y) + b.y - dy) / 2);
    // A stretch of duct can be shorter than the run-up.
    for (int part = 2; part <= 4 && !inside_p(x, y, from); part *= 2)
    {
        x = int((int64_t(a.x) + b.x - dx / part) / 2);
        y = int((int64_t(a.y) + b.y - dy / part) / 2);
    }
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

// A walkway of planks may bend, fork and span several sectors. Join each pair
// of its landings by a route from plank to plank.
template <typename Landings>
void addWalkways(Snapshot& world, Landings const& landings, std::vector<vec3_t> const& planks, std::vector<int> const& plankSectors)
{
    constexpr double Reach = 2048.;
    auto const supported = [&](vec3_t const& a, int sector, vec3_t const& b) {
        double const span = distance(a, b);
        if (std::abs(int64_t(a.z) - b.z) > (8 << 8)) return false;
        int const steps = int(span / 96.) + 1;
        int16_t sec = sector;
        for (int step = 0; step <= steps; ++step)
        {
            vec3_t pos{ a.x + int((double(b.x) - a.x) * step / steps), a.y + int((double(b.y) - a.y) * step / steps),
                        a.z + int((double(b.z) - a.z) * step / steps) };
            updatesector(pos.x, pos.y, &sec);
            if (!validSector(sec)) return false;
            int32_t cz, ch, fz, fh;
            getzrange(&pos, sec, &cz, &ch, &fz, &fh, 4, CLIPMASK0);
            if (std::abs(int64_t(fz) - world.height - pos.z) > (8 << 8) || cz > pos.z - (4 << 8)) return false;
        }
        return true;
    };
    size_t const count = landings.size(), total = count + planks.size();
    auto const node = [&](size_t i) -> vec3_t const& { return i < count ? landings[i].deck : planks[i - count]; };
    auto const sectorOf = [&](size_t i) { return i < count ? landings[i].host : plankSectors[i - count]; };
    std::vector<std::vector<std::pair<size_t, double>>> links(total);
    for (size_t i = 0; i < total; ++i)
        for (size_t j = i + 1; j < total; ++j)
        {
            double const span = distance(node(i), node(j));
            if (span > Reach || !supported(node(i), sectorOf(i), node(j))) continue;
            links[i].push_back({ j, span });
            links[j].push_back({ i, span });
        }
    for (size_t start = 0; start < count; ++start)
    {
        std::vector<double> cost(total, 1e18);
        std::vector<size_t> previous(total, total);
        std::vector<bool> done(total);
        cost[start] = 0.;
        for (;;)
        {
            size_t best = total;
            for (size_t i = 0; i < total; ++i)
                if (!done[i] && cost[i] < 1e17 && (best == total || cost[i] < cost[best])) best = i;
            if (best == total) break;
            done[best] = true;
            for (auto const& link : links[best])
                if (cost[best] + link.second < cost[link.first])
                    cost[link.first] = cost[best] + link.second, previous[link.first] = best;
        }
        auto const& a = landings[start];
        for (size_t end = 0; end < count; ++end)
        {
            auto const& b = landings[end];
            // A straight span within one sector is already known.
            if (end == start || !done[end] || a.sector == b.sector || (previous[end] == start && a.host == b.host)) continue;
            std::vector<vec3_t> points{ b.point };
            std::vector<std::pair<int, vec3_t>> crossed; // Last point in each sector below.
            for (size_t i = end; i != total; i = previous[i])
            {
                points.push_back(node(i));
                int const host = sectorOf(i);
                if (std::none_of(crossed.begin(), crossed.end(), [&](auto const& entry) { return entry.first == host; }))
                    crossed.push_back({ host, node(i) });
            }
            points.push_back(a.point);
            std::reverse(points.begin(), points.end());
            int const walkway = int(world.walkways.size());
            world.walkways.push_back(std::move(points));
            auto const add = [&](int room, vec3_t const& pos, int id) {
                world.rooms[room].portals.push_back({ pos, b.point, b.sector, 0, id, -1, Passage::Bridge, false, false });
                world.rooms[room].portals.back().walkway = walkway;
            };
            add(a.sector, a.point, wall[a.wallNum].nextwall);
            for (auto const& entry : crossed) add(entry.first, entry.second, b.wallNum);
        }
    }
}

// Floor sprites can carry a walkway across a sector whose own floor is far
// below it. Probe the projected end of each plank along the wall.
void addSpriteBridges(Snapshot& world)
{
    constexpr int Crouched = 24 << 8;
    struct Landing { vec3_t deck, point; int sector, wallNum; bool crawl; int host = -1; };
    std::vector<Landing> ends, landings;
    std::vector<vec3_t> planks;
    std::vector<int> plankSectors;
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
            if (planks.size() < 128)
            {
                planks.push_back({ s.x, s.y, s.z - world.height });
                plankSectors.push_back(n);
            }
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
                int height = world.height;
                auto const point = [&](int offset) -> vec3_t {
                    return { int(a.x + x * t + y * offset / length), int(a.y + y * t - x * offset / length), s.z - height };
                };
                vec3_t deck = point(-192);
                if (!inside_p(deck.x, deck.y, n)) continue;
                int32_t cz, ch, fz, fh;
                getzrange(&deck, n, &cz, &ch, &fz, &fh, 4, CLIPMASK0);
                if (fh != (0xc000 | i) || cz > deck.z - (4 << 8))
                {
                    // A duct made of sprites may only leave room to crawl.
                    height = Crouched;
                    deck = point(-192);
                    getzrange(&deck, n, &cz, &ch, &fz, &fh, 4, CLIPMASK0);
                }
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
                    ends.push_back({ deck, landing, landingSector, w, height != world.height });
                    break;
                }
            }
        }
        for (auto& end : ends)
            if (!end.crawl) end.host = n, landings.push_back(end);
        // Keep a through route even if the sector under the walkway was
        // already visited on the way here. Only join continuous spans.
        for (auto const& a : ends)
        {
            world.rooms[n].portals.push_back({ a.point, a.point, a.sector, 0, a.wallNum, -1, Passage::Bridge, false, false });
            world.rooms[n].portals.back().crawl = a.crawl;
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
                    if (fz != pos.z + (a.crawl ? Crouched : world.height) || cz > pos.z - (4 << 8))
                    {
                        supported = false;
                        break;
                    }
                }
                if (!supported) continue;
                world.rooms[a.sector].portals.push_back({ a.deck, b.point, b.sector, 0,
                    wall[a.wallNum].nextwall, -1, Passage::Bridge, false, false });
                world.rooms[a.sector].portals.back().crawl = a.crawl;
                world.rooms[b.sector].portals.push_back({ b.deck, a.point, a.sector, 0,
                    wall[b.wallNum].nextwall, -1, Passage::Bridge, false, false });
                world.rooms[b.sector].portals.back().crawl = a.crawl;
            }
        }
    }
    if (landings.size() >= 2 && landings.size() <= 32) addWalkways(world, landings, planks, plankSectors);
}

// Does a floor of blocking sprites cover the whole room? A player above it
// can never drop to the sector's own floor.
void observeDecks(Snapshot& world)
{
    for (int n = 0; n < numsectors; ++n)
    {
        std::vector<int32_t> heights;
        for (int i = headspritesect[n]; i >= 0; i = nextspritesect[i])
        {
            auto const& s = sprite[i];
            if ((s.cstat & CSTAT_SPRITE_BLOCK) && (s.cstat & CSTAT_SPRITE_ALIGNMENT_MASK) == CSTAT_SPRITE_ALIGNMENT_FLOOR
                && s.xrepeat && s.yrepeat && int64_t(getflorzofslope(n, s.x, s.y)) - s.z >= DangerousDrop
                && int64_t(s.z) - getceilzofslope(n, s.x, s.y) >= world.height
                && std::find(heights.begin(), heights.end(), s.z) == heights.end()) heights.push_back(s.z);
        }
        if (heights.empty()) continue;
        auto const& sec = sector[n];
        int left = INT32_MAX, right = INT32_MIN, top = INT32_MAX, bottom = INT32_MIN;
        for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
        {
            left = std::min(left, wall[w].x), right = std::max(right, wall[w].x);
            top = std::min(top, wall[w].y), bottom = std::max(bottom, wall[w].y);
        }
        int const stepX = std::max(160, (right - left) / 12), stepY = std::max(160, (bottom - top) / 12);
        for (int32_t const deck : heights)
        {
            int samples = 0;
            bool sealed = true;
            for (int y = top + stepY / 2; sealed && y < bottom; y += stepY)
                for (int x = left + stepX / 2; sealed && x < right; x += stepX)
                {
                    if (!inside_p(x, y, n)) continue;
                    // Keep clear of the walls, as the player's body does.
                    vec3_t pos{ x, y, deck - world.height };
                    int16_t standing = n;
                    if (pushmove(&pos, &standing, 164, 4 << 8, 4 << 8, CLIPMASK0 & 0xffff) < 0 || standing != n) continue;
                    int32_t cz, ch, fz, fh;
                    getzrange(&pos, n, &cz, &ch, &fz, &fh, 163, CLIPMASK0);
                    sealed = fz <= int64_t(deck) + (4 << 8);
                    ++samples;
                }
            if (sealed && samples > 0) world.rooms[n].deck = deck;
        }
    }
}

// Build jump links between the lips of a pit, including moving platforms.
// The floor at the bottom is neither a waypoint nor a safe landing.
void addGapJumps(Snapshot& world)
{
    struct Lip { vec3_t pos; int room, wall; bool across; int height; };
    std::vector<Lip> lips;
    for (int n = 0; n < numsectors; ++n)
    {
        bool const water = sector[n].lotag == ST_1_ABOVE_WATER;
        // A rock or a ramp can be a step up to a bank out of reach.
        bool const dry = !water && !world.rooms[n].severeHazard && world.coop && world.duke
            && std::any_of(world.rooms[n].portals.begin(), world.rooms[n].portals.end(), [&](Portal const& up) {
                auto const& rock = world.rooms[up.destination];
                return up.passage == Passage::Walk && up.rise > (28 << 8) && up.rise <= HighestJump && !rock.moving && !rock.damaging
                    && ((sector[up.destination].floorstat & 2)
                        || std::all_of(rock.portals.begin(), rock.portals.end(), [&](Portal const& down) { return down.destination == n; })); })
            && std::any_of(world.rooms[n].portals.begin(), world.rooms[n].portals.end(), [](Portal const& up) {
                return up.passage == Passage::Walk && up.rise > HighestJump; });
        if (!world.rooms[n].severeHazard && !water && !dry) continue;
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
                    int64_t const height = int64_t(getflorzofslope(below, x, y)) - z;
                    if (int64_t(z) - getceilzofslope(a.nextsector, x, y) < world.height
                        || height < (water && below == n ? (8 << 8) : dry ? (28 << 8) : LongDrop)) continue;
                    vec3_t pos { x, y, z - world.height };
                    int16_t dest = a.nextsector;
                    if (!rotating && (pushmove(&pos, &dest, 164, 4 << 8, 20 << 8, CLIPMASK0 & 0xffff) < 0
                        || dest != a.nextsector || pos.x != x || pos.y != y)) continue;
                    lips.push_back({ pos, a.nextsector, a.nextwall, below != n, int(std::min<int64_t>(height, INT32_MAX)) });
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
                if (a.room == b.room) continue;
                // A bank too high to climb from the water may be within
                // reach of a rock or a lower bank.
                int const climb = dry ? HighestJump : WaterClimb;
                bool const highBank = (water || dry) && !a.across && !b.across && a.height <= climb && b.height > climb;
                if (dry && !highBank) continue;
                if (water && !highBank && (a.across == b.across || std::min(a.height, b.height) < LongDrop)) continue;
                double const d = distance(a.pos, b.pos);
                // Rafts drawn up side by side leave only a crack to walk over.
                bool const adjoining = water && d < 550. && world.rooms[a.room].train >= 0 && world.rooms[b.room].train >= 0;
                if (d > (rotating ? 2000. : 2480.) || (d < 550. && !adjoining && !dry)) continue;
                if (water && ((world.rooms[a.room].train >= 0 && world.rooms[a.room].moving)
                    || (world.rooms[b.room].train >= 0 && world.rooms[b.room].moving))) continue;
                int const rise = a.pos.z - b.pos.z;
                if (rise > (72 << 8) || rise < -LongDrop) continue;
                auto& ports = world.rooms[a.room].portals;
                Passage const passage = adjoining ? Passage::Bridge : Passage::Leap;
                auto const existing = std::find_if(ports.begin(), ports.end(), [&](Portal const& p) {
                    return p.passage == passage && p.destination == b.room;
                });
                if (existing != ports.end() && d >= distance(existing->pos, existing->arrival)) continue;
                if (!visible(a.pos, a.room, b.pos, b.room)) continue;
                Portal jump{ a.pos, b.pos, b.room, rise, a.wall, -1, passage, rotating, false };
                if (existing == ports.end()) ports.push_back(jump);
                else *existing = jump;
            }
    }
}

// A running jump into a deep shaft can carry a player to a ledge far below
// on the other side. Follow the arc: against a wall the player slides down
// until an opening comes by.
bool plungeLands(vec3_t const& from, int fromRoom, vec3_t const& to, int toRoom)
{
    constexpr double RunSpeed = 112.;
    double const length = distance(from, to), height = getflorzofslope(fromRoom, from.x, from.y) - from.z;
    if (length < 1.) return false;
    double z = from.z, speed = 0., along = 0.;
    int jump = 1;
    int16_t sec = fromRoom;
    for (int tick = 0; tick < 100; ++tick)
    {
        if (tick) speed = std::min(speed + 256., 6144.);
        if (jump && jump < 1280)
        {
            speed -= sintable[(2048 - 128 + jump) & 2047] / 12;
            jump += 180;
        }
        else if (jump) jump = 0, speed = 0.;
        z += speed;
        if (sec == fromRoom) z = std::min(z, double(from.z - 1)); // Still on the ledge.
        // It takes a moment to pick up speed.
        double const next = std::min(length, along + RunSpeed * std::min(1., (tick + 1) / 6.));
        int const x = int(from.x + (double(to.x) - from.x) * next / length), y = int(from.y + (double(to.y) - from.y) * next / length);
        int16_t ahead = sec;
        updatesector(x, y, &ahead);
        if (!validSector(ahead)) return false;
        double const floor = getflorzofslope(ahead, x, y) - height, ceiling = getceilzofslope(ahead, x, y) + (4 << 8);
        if (z > ceiling && z < floor + (ahead == sec ? 0 : 16 << 8)) along = next, sec = ahead;
        else if (ahead == sec) return sec == toRoom && z >= floor && length - along < 400.;
        if (sec == toRoom && z >= floor) return length - along < 400.;
    }
    return false;
}

void addPlunges(Snapshot& world)
{
    struct Lip { vec3_t pos; int room, wall; };
    std::vector<Lip> lips;
    for (int n = 0; n < numsectors; ++n)
    {
        auto const& pit = sector[n];
        if (pit.lotag == ST_1_ABOVE_WATER || pit.lotag == ST_2_UNDERWATER || pit.wallnum < 3 || world.rooms[n].warpShaft) continue;
        lips.clear();
        for (int w = pit.wallptr, end = w + pit.wallnum; w < end && lips.size() < 96; ++w)
        {
            auto const& a = wall[w];
            if (a.nextwall < 0 || !validSector(a.nextsector) || (a.cstat & 1) || (wall[a.nextwall].cstat & 1)) continue;
            auto const& room = world.rooms[a.nextsector];
            if (room.mirror || room.severeHazard || room.damaging || room.moving || room.rotating || room.train >= 0) continue;
            auto const& b = wall[a.point2];
            double const dx = double(b.x) - a.x, dy = double(b.y) - a.y, length = std::hypot(dx, dy);
            if (length < NarrowPortalWidth) continue;
            for (double t : { .5, 196. / length, 1. - 196. / length })
            {
                int const x = int(a.x + dx * t + dy * 84 / length), y = int(a.y + dy * t - dx * 84 / length);
                if (!inside_p(x, y, a.nextsector)) continue;
                int const z = getflorzofslope(a.nextsector, x, y);
                if (int64_t(z) - getceilzofslope(a.nextsector, x, y) < world.height
                    || fallDamage(int(clamp<int64_t>(int64_t(getflorzofslope(n, x, y)) - z, 0, INT32_MAX))) < 20) continue;
                vec3_t pos{ x, y, z - world.height };
                int16_t dest = a.nextsector;
                if (pushmove(&pos, &dest, 164, 4 << 8, 20 << 8, CLIPMASK0 & 0xffff) < 0 || dest != a.nextsector) continue;
                lips.push_back({ pos, a.nextsector, a.nextwall });
                if (length < 640.) break;
            }
        }
        for (auto const& a : lips)
            for (auto const& b : lips)
            {
                int64_t const drop = int64_t(b.pos.z) - a.pos.z;
                double const d = distance(a.pos, b.pos);
                if (a.room == b.room || drop <= LongDrop || d < 550. || d > 7000. || fallDamage(int(drop) + JumpRise) >= 60) continue;
                auto& ports = world.rooms[a.room].portals;
                auto const existing = std::find_if(ports.begin(), ports.end(), [&](Portal const& p) {
                    return p.passage == Passage::Leap && p.destination == b.room; });
                if (existing != ports.end() && d >= distance(existing->pos, existing->arrival)) continue;
                if (!plungeLands(a.pos, a.room, b.pos, b.room)) continue;
                Portal jump{ a.pos, b.pos, b.room, int(-drop), a.wall, -1, Passage::Leap, false, false };
                if (existing == ports.end()) ports.push_back(jump);
                else *existing = jump;
            }
    }
}

// Does this control only send trains? Count those which are on their way.
// A train which already stands where it was sent stops again at once, ready
// to leave for the other end, and needs another push.
bool sendsTrains(int tag, int& running)
{
    bool found = false;
    running = 0;
    for (int i = headspritestat[STAT_ACTIVATOR]; i >= 0; i = nextspritestat[i])
    {
        auto const& s = sprite[i];
        if (s.picnum != ACTIVATOR || s.lotag != tag || !validSector(s.sectnum)) continue;
        int const engine = sector[s.sectnum].hitag;
        if (sector[s.sectnum].lotag != ST_31_TWO_WAY_TRAIN || !E_SpriteIsValid(engine)) return false;
        running += actor[engine].t_data[4] != 0 || sprite[engine].xvel != 0;
        found = true;
    }
    return found;
}

void addInnerDoors(Snapshot& world)
{
    for (int n = 0; n < numsectors; ++n)
    {
        auto const& sec = sector[n];
        if ((sec.lotag & 0x80ff) != ST_23_SWINGING_DOOR || sec.wallnum < 3) continue;
        int const room = wall[sec.wallptr].nextsector;
        bool inner = validSector(room), usable = !world.rooms[n].externalOperator;
        int longest = -1;
        double length = 0.;
        for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
        {
            auto const& a = wall[w];
            inner &= a.nextsector == room;
            usable |= a.nextwall >= 0 && wall[a.nextwall].lotag > 0 && CheckDoorTile(wall[a.nextwall].picnum);
            double const width = std::hypot(double(wall[a.point2].x) - a.x, double(wall[a.point2].y) - a.y);
            if (width > length) length = width, longest = w;
        }
        if (!inner || !usable || (sec.lotag & 16384) || length < NarrowPortalWidth) continue;
        for (int i = headspritesect[n]; i >= 0; i = nextspritesect[i])
        {
            if (sprite[i].statnum != STAT_EFFECTOR || sprite[i].lotag != SE_11_SWINGING_DOOR) continue;
            InnerDoor door{ { wall[longest].x, wall[longest].y, 0 }, { wall[wall[longest].point2].x, wall[wall[longest].point2].y, 0 },
                            {}, {}, room, n, (sec.lotag & 0x8000) != 0, actor[i].t_data[4] != 0 };
            if (distance(sprite[i].xyz, door.latch) < distance(sprite[i].xyz, door.hinge)) std::swap(door.hinge, door.latch);
            double const dx = (double(door.latch.x) - door.hinge.x) / length, dy = (double(door.latch.y) - door.hinge.y) / length;
            for (int const side : { 0, 1 })
            {
                double const away = side ? 230. : -230.;
                auto& pos = door.sides[side];
                pos = { int(door.latch.x + dx * 200. - dy * away), int(door.latch.y + dy * 200. + dx * away),
                        sec.floorz - world.height };
                door.clear[side] = inside_p(pos.x, pos.y, room) && hasStandingRoom(pos, room);
            }
            world.innerDoors.push_back(door);
            break;
        }
    }
}

// A solid block travelling between two locators crushes anyone in its way.
bool solidTrain(int sectorNum, int height)
{
    auto const& sec = sector[sectorNum];
    return sec.lotag == ST_31_TWO_WAY_TRAIN && int64_t(sec.floorz) - sec.ceilingz < height;
}

// Follows the movement of SE_30_TWO_WAY_TRAIN between its two stops.
struct TrainRun
{
    double x, y, speed;
    bool braking;
    vec3_t stop, home;
    int trips = 0;
    void advance()
    {
        double const dx = double(stop.x) - x, dy = double(stop.y) - y, left = std::hypot(dx, dy);
        if (!braking)
        {
            if (left < 2048. - 128.) braking = true;
            else if (speed < 256.) speed += 16.;
        }
        if (braking)
        {
            if (left <= 128.) speed = 0.;
            if (speed > 0.) speed -= 16.;
            else
            {
                // It may be sent straight back.
                braking = false;
                std::swap(stop, home);
                ++trips;
                return;
            }
        }
        if (left > 0.) x += dx * speed / left, y += dy * speed / left;
    }
};

// Such a train can bar the way while it is parked. Once it sets off there is
// time to run past right behind it, to a spot it won't touch on its return.
void addTrainDashes(Snapshot& world, std::vector<int>& controlTags, std::vector<int>& unlockTags)
{
    struct Train { int engine; double left, right, top, bottom; }; // Bounds relative to the engine.
    std::vector<Train> trains;
    std::vector<bool> pool(numsectors);
    std::vector<int> hosts, tags;
    for (int i = headspritestat[STAT_EFFECTOR]; i >= 0; i = nextspritestat[i])
    {
        auto const& engine = sprite[i];
        if (engine.lotag != SE_30_TWO_WAY_TRAIN || !validSector(engine.sectnum) || !solidTrain(engine.sectnum, world.height)) continue;
        auto const& sec = sector[engine.sectnum];
        Train train{ i, 1e9, -1e9, 1e9, -1e9 };
        pool[engine.sectnum] = true;
        for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
        {
            train.left = std::min(train.left, double(wall[w].x) - engine.x);
            train.right = std::max(train.right, double(wall[w].x) - engine.x);
            train.top = std::min(train.top, double(wall[w].y) - engine.y);
            train.bottom = std::max(train.bottom, double(wall[w].y) - engine.y);
            int const host = wall[w].nextsector;
            if (!validSector(host)) continue;
            auto& room = world.rooms[host];
            room.swept = true;
            room.sweptNow |= actor[i].t_data[4] != 0 || engine.xvel != 0;
            if (!pool[host]) hosts.push_back(host);
            pool[host] = true;
        }
        for (int j = headspritesect[engine.sectnum]; j >= 0; j = nextspritesect[j])
            if (sprite[j].picnum == ACTIVATOR && sprite[j].lotag > 0
                && std::find(tags.begin(), tags.end(), sprite[j].lotag) == tags.end()) tags.push_back(sprite[j].lotag);
        trains.push_back(train);
    }
    if (trains.empty()) return;
    for (int const host : hosts)
        for (auto const& exit : world.rooms[host].portals)
        {
            if (pool[exit.destination] || exit.passage != Passage::Walk || exit.rise > HighestJump || exit.rise < -LongDrop
                || world.rooms[exit.destination].damaging || world.rooms[exit.destination].severeHazard) continue;
            // Stand well inside, if there is room.
            vec3_t pos = exit.arrival;
            double const depth = std::max(1., distance(exit.seam, exit.arrival));
            for (int const inset : { 256, 200 })
            {
                int const x = exit.seam.x + int((double(exit.arrival.x) - exit.seam.x) * inset / depth);
                int const y = exit.seam.y + int((double(exit.arrival.y) - exit.seam.y) * inset / depth);
                if (!inside_p(x, y, exit.destination)) continue;
                pos.x = x, pos.y = y;
                break;
            }
            world.refuges.push_back({ pos, exit.destination, host, exit.id });
        }
    auto const inside = [&](double x, double y, int from, int to) {
        int16_t sec = from;
        updatesector(int(x), int(y), &sec);
        return validSector(sec) && (pool[sec] || sec == from || sec == to);
    };
    size_t const count = std::min<size_t>(world.refuges.size(), 24);
    for (size_t i = 0; i < count; ++i)
        for (size_t j = 0; j < count; ++j)
        {
            auto const& a = world.refuges[i];
            auto const& b = world.refuges[j];
            if (a.room == b.room) continue;
            double const length = distance(a.pos, b.pos);
            if (length < 1. || length > 6000.) continue;
            double const dx = (double(b.pos.x) - a.pos.x) / length, dy = (double(b.pos.y) - a.pos.y) / length;
            bool open = true;
            for (double d = 0.; open && d < length; d += 64.)
            {
                double const x = a.pos.x + dx * d, y = a.pos.y + dy * d;
                open = inside(x, y, a.room, b.room);
                if (open && d > 400. && length - d > 400.)
                    open = inside(x - dy * 164., y + dx * 164., a.room, b.room)
                        && inside(x + dy * 164., y - dx * 164., a.room, b.room);
            }
            if (!open) continue;
            bool barred = false, returning = false, hopeless = false;
            for (auto const& train : trains)
            {
                auto const& engine = sprite[train.engine];
                auto const covers = [&](double x, double y) { // Would the train be in the way with its engine here?
                    for (double d = 0.; d < length; d += 64.)
                    {
                        double const u = a.pos.x + dx * d - x, v = a.pos.y + dy * d - y;
                        if (u > train.left - 164. && u < train.right + 164. && v > train.top - 164. && v < train.bottom + 164.) return true;
                    }
                    return false;
                };
                bool const running = actor[train.engine].t_data[4] != 0 || engine.xvel != 0;
                if (!running) barred |= covers(engine.x, engine.y);
                if (!E_SpriteIsValid(engine.owner))
                {
                    returning |= running;
                    continue;
                }
                auto const& stop = sprite[engine.owner];
                vec3_t home = engine.xyz;
                for (int k = headspritestat[STAT_LOCATOR]; running && k >= 0; k = nextspritestat[k])
                    if (k != engine.owner && sprite[k].sectnum == stop.sectnum
                        && distance(sprite[k].xyz, stop.xyz) > distance(home, stop.xyz)) home = sprite[k].xyz;
                // Would the train run us over, on its way there or back?
                auto const hits = [&](TrainRun const& start) {
                    for (double const pace : { 110., 150. })
                    {
                        TrainRun run = start;
                        for (double d = 0.; d < length; d += pace)
                        {
                            double const u = a.pos.x + dx * d - run.x, v = a.pos.y + dy * d - run.y;
                            if (u > train.left - 230. && u < train.right + 230. && v > train.top - 230. && v < train.bottom + 230.) return true;
                            run.advance();
                        }
                    }
                    return false;
                };
                TrainRun run{ double(engine.x), double(engine.y), std::abs(double(engine.xvel)), actor[train.engine].t_data[4] == 2, stop.xyz, home };
                if (running) returning |= hits(run);
                else if (covers(engine.x, engine.y))
                {
                    // Is there going to be a chance at all once it leaves?
                    bool chance = false;
                    for (int tick = 0; tick < 240 && !chance && run.trips < 2; ++tick)
                    {
                        run.advance();
                        if (tick % 3 == 0) chance = !hits(run);
                    }
                    hopeless |= !chance;
                }
            }
            auto const add = [&](int tag) {
                world.rooms[a.room].portals.push_back({ a.pos, b.pos, b.room, 0, b.wallNum, -1, Passage::Dash, returning, false });
                world.rooms[a.room].portals.back().controlTag = tag;
            };
            if (world.rooms[a.host].sweptNow || world.rooms[b.host].sweptNow) add(0);
            else if (barred && !hopeless)
                for (int const tag : tags)
                {
                    add(tag);
                    if (std::find(controlTags.begin(), controlTags.end(), tag) == controlTags.end()) controlTags.push_back(tag);
                    if (std::find(unlockTags.begin(), unlockTags.end(), tag) == unlockTags.end()) unlockTags.push_back(tag);
                }
        }
}

// A player is wider than a slot in the floor and walks straight over it.
// Join its two rims instead of treating it as a drop and a climb.
void addTrenchCrossings(Snapshot& world)
{
    constexpr double MaxTrenchWidth = 128.;
    for (int n = 0; n < numsectors; ++n)
    {
        auto const& trench = world.rooms[n];
        if (trench.moving || trench.water || trench.portals.size() > 16) continue;
        for (auto const& out : trench.portals)
        {
            if (out.passage != Passage::Walk || out.rise <= (28 << 8) || out.narrow || out.id < 0 || out.id >= numwalls) continue;
            auto const& c = wall[out.id];
            auto const& d = wall[c.point2];
            for (auto const& back : trench.portals)
            {
                if (back.destination == out.destination || back.passage != Passage::Walk || back.rise <= (28 << 8)
                    || back.narrow || back.id < 0 || back.id >= numwalls) continue;
                int const rise = out.rise - back.rise;
                if (std::abs(rise) > (20 << 8)) continue;
                auto const& a = wall[back.id];
                auto const& b = wall[a.point2];
                vec3_t const from{ int((int64_t(a.x) + b.x) / 2), int((int64_t(a.y) + b.y) / 2), 0 };
                if (segmentDistance({ c.x, c.y, 0 }, { d.x, d.y, 0 }, from.x, from.y) > MaxTrenchWidth) continue;
                auto& ports = world.rooms[back.destination].portals;
                auto const entry = std::find_if(ports.begin(), ports.end(), [&](Portal const& portal) {
                    return portal.id == a.nextwall && portal.destination == n && portal.passage == Passage::Walk;
                });
                if (entry == ports.end()) continue;
                Portal crossing = *entry;
                crossing.arrival = out.arrival;
                crossing.destination = out.destination;
                crossing.rise = rise;
                ports.push_back(crossing);
            }
        }
    }
}

// Slabs which a switch turns into place form a walkway with gaps narrower
// than the player. Join each end to a level floor across such a gap.
void addSlabCrossings(Snapshot& world)
{
    constexpr double MaxGap = 288.;
    auto const nearest = [](vec2_t const& p, vec2_t const& a, vec2_t const& b) {
        double const dx = double(b.x) - a.x, dy = double(b.y) - a.y, length = dx * dx + dy * dy;
        double const t = length > 0. ? clamp(((double(p.x) - a.x) * dx + (double(p.y) - a.y) * dy) / length, 0., 1.) : 0.;
        return vec2_t{ int(std::lround(a.x + dx * t)), int(std::lround(a.y + dy * t)) };
    };
    auto const middle = [](vec2_t const& a, vec2_t const& b) {
        return vec2_t{ int((int64_t(a.x) + b.x) / 2), int((int64_t(a.y) + b.y) / 2) };
    };
    struct Rim { vec2_t a, b; int room, below; };
    std::vector<Rim> slabs, ledges;
    for (int n = 0; n < numsectors; ++n)
    {
        auto const& room = world.rooms[n];
        if (room.mirror || room.moving || room.turning || room.water || room.damaging || room.severeHazard) continue;
        bool const slab = room.rotating && !room.turntable;
        for (int w = sector[n].wallptr, end = w + sector[n].wallnum; w < end; ++w)
        {
            auto const& a = wall[w];
            if (!validSector(a.nextsector) || (a.cstat & 1)) continue;
            auto const& b = wall[a.point2];
            vec2_t const mid = middle(a.xy, b.xy);
            if (int64_t(getflorzofslope(a.nextsector, mid.x, mid.y)) - getflorzofslope(n, mid.x, mid.y) <= (28 << 8)) continue;
            (slab ? slabs : ledges).push_back({ a.xy, b.xy, n, a.nextsector });
        }
    }
    auto const join = [&](Rim const& from, Rim const& to) {
        vec2_t p = middle(from.a, from.b), q = nearest(p, to.a, to.b);
        double gap = std::hypot(double(q.x) - p.x, double(q.y) - p.y);
        vec2_t const q2 = middle(to.a, to.b), p2 = nearest(q2, from.a, from.b);
        double const other = std::hypot(double(q2.x) - p2.x, double(q2.y) - p2.y);
        if (other < gap)
        {
            p = p2;
            q = q2;
            gap = other;
        }
        if (gap < 1. || gap > MaxGap) return;
        auto const inside = [&](vec2_t const& rim, double outward, int room, vec3_t& pos) {
            pos.x = rim.x + int((double(p.x) - q.x) * outward / gap);
            pos.y = rim.y + int((double(p.y) - q.y) * outward / gap);
            if (!inside_p(pos.x, pos.y, room)) return false;
            pos.z = getflorzofslope(room, pos.x, pos.y) - world.height;
            return int64_t(pos.z) - (8 << 8) > getceilzofslope(room, pos.x, pos.y);
        };
        vec3_t start, landing;
        if (!inside(p, 64., from.room, start) || !inside(q, -96., to.room, landing)
            || std::abs(start.z - landing.z) > (16 << 8) || !visible(start, from.room, landing, to.room)) return;
        auto const link = [&](int room, vec3_t const& a, vec3_t const& b, int destination) {
            auto& ports = world.rooms[room].portals;
            Portal crossing{ a, b, destination, a.z - b.z, MAXWALLS + MAXSPRITES + MAXSECTORS + destination, -1,
                             Passage::Bridge, false, false };
            crossing.hop = true;
            auto const same = std::find_if(ports.begin(), ports.end(), [&](Portal const& other) {
                return other.id == crossing.id; });
            if (same == ports.end()) ports.push_back(crossing);
            else if (distance(a, b) < distance(same->pos, same->arrival)) *same = crossing;
        };
        link(from.room, start, landing, to.room);
        link(to.room, landing, start, from.room);
        // While over the gap the player belongs to the sector below.
        for (int const below : { from.below, to.below })
        {
            link(below, start, landing, to.room);
            link(below, landing, start, from.room);
        }
    };
    for (size_t i = 0; i < slabs.size(); ++i)
    {
        auto const close = [&](Rim const& other) {
            auto const& s = slabs[i];
            return other.room != s.room
                && std::min(other.a.x, other.b.x) <= std::max(s.a.x, s.b.x) + MaxGap && std::max(other.a.x, other.b.x) >= std::min(s.a.x, s.b.x) - MaxGap
                && std::min(other.a.y, other.b.y) <= std::max(s.a.y, s.b.y) + MaxGap && std::max(other.a.y, other.b.y) >= std::min(s.a.y, s.b.y) - MaxGap;
        };
        for (size_t j = i + 1; j < slabs.size(); ++j)
            if (close(slabs[j])) join(slabs[i], slabs[j]);
        for (auto const& ledge : ledges)
            if (close(ledge)) join(slabs[i], ledge);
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
            if (landing.passage != Passage::Walk || landing.rise <= HighestJump || landing.narrow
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
                    // A raft at its berth can sit slightly below the bank.
                    int const lowest = world.rooms[landing.destination].train >= 0 ? -(24 << 8) : 0;
                    if (source.moving || source.water || source.damaging || rise < lowest || rise > (64 << 8)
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

constexpr int PistonGap = 48 << 8;

// A stamping ceiling must stay up long enough to run through below it.
bool passablePiston(int effector)
{
    auto const& sec = sector[sprite[effector].sectnum];
    int const speed = sprite[effector].yvel << 4;
    int64_t const height = int64_t(sec.floorz) - actor[effector].t_data[3];
    if (speed <= 0 || height <= PistonGap) return false;
    int left = INT32_MAX, right = INT32_MIN, top = INT32_MAX, bottom = INT32_MIN;
    for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
    {
        left = std::min(left, wall[w].x), right = std::max(right, wall[w].x);
        top = std::min(top, wall[w].y), bottom = std::max(bottom, wall[w].y);
    }
    int64_t const across = std::min(int64_t(right) - left, int64_t(bottom) - top) + 328;
    return 2 * (height - PistonGap) / speed > across / 100 + 4;
}

void addRooms(Snapshot& world)
{
    world.rooms.resize(numsectors);
    hazardRegions.assign(numsectors, HazardRegion::Clear);
    belts.assign(numsectors, {});
    warpShafts.assign(numsectors, false);
    pistons.clear();
    std::vector<int> controlTags, unlockTags;
    std::vector<bool> besideSwingDoor(numsectors);
    for (int n = 0; n < numsectors; ++n)
    {
        auto const& sec = sector[n];
        auto& room = world.rooms[n];
        room.water = world.coop && sec.lotag == ST_2_UNDERWATER;
        room.shallow = world.duke && sec.lotag == ST_1_ABOVE_WATER;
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
        // A flat electrified or slimy floor can have tall columns as well as a low bank.
        // Measure the drop to a usable bank, ignoring the tops of columns.
        if (world.coop && (sec.floorpicnum == HURTRAIL || sec.floorpicnum == FLOORSLIME) && !(sec.floorstat & 2)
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
            // The ray passes over the head of a player on a lowered platform.
            auto const hits = [&](vec3_t const& pos, int sec) {
                int64_t const above = int64_t(getflorzofslope(sec, pos.x, pos.y)) - effect.z;
                return (above >= 0 && above <= PHEIGHT + (8 << 8)) || risingFloor(sec);
            };
            hitdata_t hit{};
            hitscan(&effect.xyz, effect.sectnum, sintable[(effect.ang + 512) & 2047], sintable[effect.ang & 2047], 0, &hit, CLIPMASK1 & 0xffff);
            if (validSector(hit.sect))
            {
                vec3_t pos{ hit.x - mulscale14(512, sintable[(effect.ang + 512) & 2047]), hit.y - mulscale14(512, sintable[effect.ang & 2047]), effect.z };
                int16_t sec = hit.sect;
                updatesector(pos.x, pos.y, &sec);
                if (validSector(sec) && sector[sec].floorz - sector[sec].ceilingz >= world.height && hits(pos, sec))
                    world.objectives.push_back({ pos, effect.xyz, sec, i, 0, 0, Task::Shrinker });
            }
            for (int reach : { 1280, 1536, 2048 })
            {
                vec3_t pos = { effect.x + mulscale14(reach, sintable[(effect.ang + 512) & 2047]),
                               effect.y + mulscale14(reach, sintable[effect.ang & 2047]), effect.z };
                int16_t sec = effect.sectnum;
                updatesector(pos.x, pos.y, &sec);
                if (!validSector(sec) || sector[sec].floorz - sector[sec].ceilingz < world.height || !hits(pos, sec)) continue;
                world.objectives.push_back({ pos, effect.xyz, sec, i, 0, 0, Task::Shrinker });
                break;
            }
        }
        bool const piston = effect.lotag == SE_25_PISTON && actor[i].t_data[4];
        if (piston && world.coop && world.duke && passablePiston(i))
        {
            pistons.push_back({ effect.sectnum, i });
            world.rooms[effect.sectnum].pistonRise = int64_t(actor[i].t_data[3]) - sector[effect.sectnum].ceilingz;
        }
        else if (piston)
        {
            world.rooms[effect.sectnum].deepPit = false;
            world.rooms[effect.sectnum].flatSlime = false;
            world.rooms[effect.sectnum].severeHazard = true;
            hazardRegions[effect.sectnum] = HazardRegion::Inside;
        }
        auto& effectRoom = world.rooms[effect.sectnum];
        auto const& effectSector = sector[effect.sectnum];
        if (world.coop && DUKE && effect.lotag == SE_24_CONVEYOR && !actor[i].t_data[4])
        {
            belts[effect.sectnum].x += (effect.yvel * sintable[(effect.ang + 512) & 2047]) >> 15;
            belts[effect.sectnum].y += (effect.yvel * sintable[effect.ang & 2047]) >> 15;
        }
        if (world.coop && effect.lotag == SE_30_TWO_WAY_TRAIN)
        {
            effectRoom.train = i;
            effectRoom.moving = actor[i].t_data[4] != 0;
        }
        if (effect.lotag == SE_0_ROTATING_SECTOR)
        {
            effectRoom.rotating = true;
            effectRoom.turning = effectSector.lotag == ST_30_ROTATE_RISE_BRIDGE
                && ((effect.extra == 1 && actor[i].tempang < 256) || (effect.extra == 3 && actor[i].tempang > 0));
        }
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
                // An elevator works by hand again as soon as it is unlocked.
                else if (!world.coop || !liftTag(tag) || (tag & 16384))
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
            fromCz += int32_t(room.pistonRise);
            toCz += int32_t(next.pistonRise);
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
            int const middle = (std::max(fromCz, toCz) + std::min(fromFz, toFz)) / 2;
            if (world.coop && (tag & 0xff) == ST_25_SLIDING_DOOR)
            {
                if (!slidingLeaf(a.nextsector))
                {
                    // This is the gap a leaf uncovers. It cannot be operated.
                    if (width < NarrowPortalWidth) continue;
                    oper = -1;
                }
                else if ((tag & 0x8000) && !openLeafSeam(n, w, width, middle, seam)) continue;
            }
            else if (world.coop && (sec.lotag & 0x80ff) == (0x8000 | ST_25_SLIDING_DOOR) && slidingLeaf(n)
                && !openLeafSeam(n, w, width, middle, seam)) continue;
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
            bool horizontalDoor = horizontalBlocked && (!world.rooms[oper].externalOperator || horizontalLock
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
                horizontalDoor = true;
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
            bool const subway = world.coop && (tag & 0x80ff) == ST_25_SLIDING_DOOR && slidingLeaf(a.nextsector) && (!next.externalOperator || toLock);
            // Tagged walls operate a split door from outside. Keep its reverse
            // seam in the graph too, including a separate access interlock.
            bool const split = world.coop && obstructed && ((useWall && (tag & 0xff) == ST_22_SPLITTING_DOOR)
                || ((sec.lotag & 0xff) == ST_22_SPLITTING_DOOR && a.nextwall >= 0
                    && wall[a.nextwall].lotag > 0 && CheckDoorTile(wall[a.nextwall].picnum)));
            // A remotely operated leaf keeps full vertical clearance even
            // when shut. Route to its switch until it opens.
            if (world.coop && (tag & 0x80ff) == ST_25_SLIDING_DOOR && next.externalOperator && slidingLeaf(a.nextsector)) continue;
            if (subway) oper = a.nextsector;
            if (subway || split) controlTag = toLock ? toLock : fromLock;
            bool const door = glass || horizontalDoor || lift || subway || split || (obstructed && (useWall || oper >= 0 || controlTag > 0));
            if (world.coop && !(room.water && next.water) && !door && opening < (38 << 8) && fromFz - toFz > (20 << 8) && fromFz - toFz <= JumpRise) continue;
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
            bool const joint = world.coop && narrow && !slopeCrossing && !levelPlatform && !warpDoor && !room.water
                && (fromFz != toFz || fromCz != toCz) && jointSeam(n, w, seam);
            bool const escapeOnly = !room.water && narrow && !joint && !slopeCrossing && !levelPlatform && !warpDoor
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
            int const id = narrow && !joint && !door && !escapeOnly ? MAXWALLS + MAXSPRITES + a.nextsector : w;
            room.portals.push_back({ point, point, a.nextsector, fromFz - toFz, id, oper,
                                    tiny ? Passage::Shrunk : door ? Passage::Door : Passage::Walk, moving, narrow && !joint, escapeOnly, controlTag });
            room.portals.back().seam = seam;
            room.portals.back().span = { (b.x - a.x) / 2, (b.y - a.y) / 2 };
            room.portals.back().glass = glass;
            room.portals.back().lowEntry = opening <= world.height + (4 << 8);
            room.portals.back().ceiling = toFz - int(opening);
            // A walkway overhead blocks the climb with a jetpack.
            if (world.coop && !door && fromFz - toFz > (72 << 8))
            {
                vec3_t const below{ seam.x - (point.x - seam.x) * 3, seam.y - (point.y - seam.y) * 3, seam.z };
                if (inside_p(below.x, below.y, n))
                {
                    int32_t cz, ch, fz, fh;
                    getzrange(&below, n, &cz, &ch, &fz, &fh, 128, CLIPMASK0);
                    // A player or monster overhead moves on, the bot itself included.
                    bool const body = (ch & 0xc000) == 0xc000
                        && (sprite[ch & 0x3fff].picnum == APLAYER || A_CheckEnemySprite(&sprite[ch & 0x3fff]));
                    room.portals.back().covered = !body && cz > toFz - world.height;
                }
            }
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
            int const height = sec.floorz - sec.ceilingz - int(room.pistonRise);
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
        if (world.coop) observeDecks(world);
        addBankJumps(world);
        addGapJumps(world);
        if (DUKE && !(world.mask & (world.mask - 1))) addPlunges(world);
        if (world.coop)
        {
            addTrainDashes(world, controlTags, unlockTags);
            addInnerDoors(world);
            addTrenchCrossings(world);
            addSlabCrossings(world);
        }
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
        world.rooms[src.sectnum].warpShaft = warpShafts[src.sectnum] = true;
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

vec3_t velocity(DukePlayer_t const& p)
{
    auto const speed = [](double delta, int limit) { return std::abs(delta) <= limit ? int(delta) : 0; };
    return { speed(double(p.pos.x) - p.opos.x, 480), speed(double(p.pos.y) - p.opos.y, 480),
             speed(double(p.pos.z) - p.opos.z, 1536) };
}

// Movement per tick. The engine moves its actors by half of their speed.
vec3_t velocity(spritetype const& s)
{
    return { mulscale14(s.xvel, sintable[(s.ang + 512) & 2047]) / 2, mulscale14(s.xvel, sintable[s.ang & 2047]) / 2, s.zvel / 2 };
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
void observeBends(Layout& layout, int sectorNum, int z, int step, bool repeatedCrossing, bool unsupported)
{
    auto const& sec = sector[sectorNum];
    if (sec.wallnum > 160) return;
    for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
    {
        auto const& a = wall[w];
        auto const& b = wall[a.point2];
        auto const& c = wall[b.point2];
        bool blocking = !validSector(a.nextsector) || (a.cstat & 1), raised = false;
        if (!blocking)
        {
            int const mx = int((int64_t(a.x) + b.x) / 2), my = int((int64_t(a.y) + b.y) / 2);
            int64_t const drop = int64_t(getflorzofslope(a.nextsector, mx, my)) - getflorzofslope(sectorNum, mx, my);
            auto const& adjacent = sector[a.nextsector];
            blocking = drop < -JumpRise || drop > LongDrop
                || (repeatedCrossing && drop < -step && !(sec.floorstat & 2) && (adjacent.floorstat & 2));
            // The bot walks around bends without jumping or ducking.
            int const opening = std::min(getflorzofslope(a.nextsector, mx, my), getflorzofslope(sectorNum, mx, my))
                - std::max(getceilzofslope(a.nextsector, mx, my), getceilzofslope(sectorNum, mx, my));
            raised = unsupported && (adjacent.lotag & 0x80ff) != ST_23_SWINGING_DOOR
                && ((!(sec.floorstat & 2) && drop < -step) || opening < PHEIGHT + (4 << 8));
            if (drop > LongDrop) layout.cliff = true;
            // Walk around the leaf of an open door.
            blocking |= unsupported && uint16_t(adjacent.lotag & 0x80ff) == (0x8000 | ST_23_SWINGING_DOOR);
        }
        layout.outline.push_back({ {a.x,a.y,0}, {b.x,b.y,0}, w, blocking, raised });
        // Only inward corners require a turn. Inset from both adjoining walls.
        double const x = double(b.x) - a.x, y = double(b.y) - a.y;
        double const u = double(c.x) - b.x, v = double(c.y) - b.y;
        if (x*v >= y*u || layout.bends.size() >= 48) continue;
        double const first = std::hypot(x,y), second = std::hypot(u,v);
        double scale = first * second + x*u + y*v;
        if (scale < first * second * .1)
        {
            // At a sharp point on the edge of a pit the two offset lines
            // intersect well outside the sector. Round the tip instead.
            if (!blocking || !validSector(a.nextsector) || !layout.cliff) continue;
            scale = std::hypot(y*second + v*first, x*second + u*first);
            if (scale < 1.) continue;
        }
        for (int inset : { 264, 196 })
        {
            int const px = int(b.x - inset * (y*second + v*first) / scale);
            int const py = int(b.y + inset * (x*second + u*first) / scale);
            if (!inside_p(px, py, sectorNum))
            {
                int16_t sec = sectorNum;
                updatesector(px, py, &sec);
                if (!validSector(sec) || sector[sec].lotag != 0
                    || sector[sec].floorpicnum != sector[sectorNum].floorpicnum
                    || sector[sec].floorz != sector[sectorNum].floorz) continue;
            }
            layout.bends.push_back({px, py, z});
            break;
        }
    }
}

// Rotating walls can close the gap to the next corner while the sectors
// remain connected. Let routes test the room at the current angle.
void addLayouts(Snapshot& world)
{
    for (int n = 0; n < numsectors; ++n)
    {
        auto& room = world.rooms[n];
        if (room.rotating || room.moving || room.water || room.sweptNow || (!room.swept && std::none_of(room.portals.begin(), room.portals.end(), [&](Portal const& portal) {
                auto const& next = world.rooms[portal.destination];
                // Blades which never stop turning only bar the way for a moment.
                bool const endless = sector[portal.destination].lotag != ST_30_ROTATE_RISE_BRIDGE && sector[portal.destination].extra >> 3;
                return next.rotating && !next.turning && !endless && !next.moving && next.rotatingPanel < 0;
            }))) continue;
        Layout layout;
        observeBends(layout, n, sector[n].floorz - world.height, 20 << 8, false, false);
        for (auto& line : layout.outline)
        {
            int const beyond = wall[line.wallNum].nextsector;
            if (room.swept && validSector(beyond) && solidTrain(beyond, world.height)) line.blocking = true;
        }
        if (layout.bends.empty()) continue;
        // Join bends which can see each other.
        layout.group.assign(layout.bends.size(), -1);
        for (size_t i = 0; i < layout.bends.size(); ++i)
        {
            if (layout.group[i] >= 0) continue;
            std::vector<size_t> open{ i };
            layout.group[i] = int(i);
            while (!open.empty())
            {
                size_t const from = open.back();
                open.pop_back();
                for (size_t to = 0; to < layout.bends.size(); ++to)
                    if (layout.group[to] < 0 && clearWalk(layout, layout.bends[from], layout.bends[to], true))
                    {
                        layout.group[to] = int(i);
                        open.push_back(to);
                    }
            }
        }
        room.layout = int(world.layouts.size());
        world.layouts.push_back(std::move(layout));
    }
}

// Places along the walls of large, safe rooms where a player can run to.
void addOpenSpots(Snapshot& world)
{
    // Rooms which stay connected without any single one of the others form
    // a circuit (Tarjan's biconnected components).
    auto const& rooms = world.rooms;
    world.circuits.assign(rooms.size(), false);
    std::vector<std::vector<int>> links(rooms.size());
    for (size_t i = 0; i < rooms.size(); ++i)
        for (auto const& portal : rooms[i].portals)
            if (portal.passage == Passage::Walk && !portal.moving && std::abs(portal.rise) <= (20 << 8)
                && !rooms[portal.destination].damaging && !rooms[portal.destination].severeHazard)
                links[i].push_back(portal.destination);
    std::vector<int> order(rooms.size()), low(rooms.size()), chain;
    struct Visit { int room, from; size_t next; };
    std::vector<Visit> visits;
    int count = 0;
    for (size_t root = 0; root < rooms.size(); ++root)
    {
        if (order[root]) continue;
        visits.push_back({ int(root), -1, 0 });
        order[root] = low[root] = ++count;
        chain.assign(1, int(root));
        while (!visits.empty())
        {
            auto& visit = visits.back();
            int const room = visit.room, from = visit.from;
            if (visit.next < links[room].size())
            {
                int const to = links[room][visit.next++];
                if (to == from) continue;
                if (order[to]) low[room] = std::min(low[room], order[to]);
                else
                {
                    order[to] = low[to] = ++count;
                    chain.push_back(to);
                    visits.push_back({ to, room, 0 });
                }
                continue;
            }
            visits.pop_back();
            if (from < 0) continue;
            low[from] = std::min(low[from], low[room]);
            if (low[room] < order[from]) continue;
            auto const start = std::find(chain.begin(), chain.end(), room);
            if (chain.end() - start > 1)
            {
                world.circuits[from] = true;
                for (auto i = start; i != chain.end(); ++i) world.circuits[*i] = true;
            }
            chain.erase(start, chain.end());
        }
    }

    // A large hall split into strips is as good as a circuit.
    constexpr double WideOpen = 6000.;
    for (size_t i = 0; i < rooms.size(); ++i)
        for (auto const& to : rooms[i].portals)
        {
            if (std::find(links[i].begin(), links[i].end(), to.destination) == links[i].end()) continue;
            double width = 0.;
            for (auto const& portal : rooms[i].portals)
                if (portal.destination == to.destination) width += 2. * std::hypot(portal.span.x, portal.span.y);
            if (width >= WideOpen) world.circuits[i] = world.circuits[to.destination] = true;
        }

    constexpr int Inset = 700, Limit = 1500;
    for (int n = 0; n < numsectors && world.openSpots.size() < size_t(Limit); ++n)
    {
        auto const& room = world.rooms[n];
        if (room.damaging || room.severeHazard || room.water || room.crawlspace || room.moving) continue;
        for (int w = sector[n].wallptr, end = w + sector[n].wallnum; w < end; ++w)
        {
            auto const& a = wall[w];
            auto const& b = wall[a.point2];
            double const width = distance({ a.x, a.y, 0 }, { b.x, b.y, 0 });
            if (width < Inset) continue;
            int const x = int((int64_t(a.x) + b.x) / 2 - (double(b.y) - a.y) * Inset / width);
            int const y = int((int64_t(a.y) + b.y) / 2 + (double(b.x) - a.x) * Inset / width);
            if (inside_p(x, y, n)) world.openSpots.push_back({ n, { x, y, getflorzofslope(n, x, y) - world.height } });
        }
    }
}

// Find where the walk between a wall and a drop is too narrow to squeeze through.
void addCarousels(Snapshot& world)
{
    for (int i = headspritestat[STAT_EFFECTOR]; i >= 0; i = nextspritestat[i])
    {
        auto const& effect = sprite[i];
        if (effect.lotag != SE_0_ROTATING_SECTOR || !validSector(effect.sectnum) || !E_SpriteIsValid(effect.owner)) continue;
        auto const& sec = sector[effect.sectnum];
        auto const& pivot = sprite[effect.owner];
        int const speed = sec.extra >> 3;
        if (sec.lotag == ST_30_ROTATE_RISE_BRIDGE || actor[effect.owner].t_data[0] != 1 || !speed) continue;
        // Only a sector which rises from the floor all around it is a blade.
        int around = -1;
        Carousel::Blade blade{ {}, pivot.xy, pivot.ang > 1024 ? -speed : speed };
        for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
        {
            int const next = wall[w].nextsector;
            if (!validSector(next) || (around >= 0 && next != around)
                || int64_t(sector[next].floorz) - sec.floorz < JumpRise) { around = -1; break; }
            around = next;
            blade.outline.push_back(wall[w].xy);
        }
        if (around < 0) continue;
        auto found = std::find_if(world.carousels.begin(), world.carousels.end(), [&](Carousel const& other) { return other.room == around; });
        if (found == world.carousels.end()) found = world.carousels.insert(found, { around, {}, {} });
        found->blades.push_back(std::move(blade));
    }
    for (auto& carousel : world.carousels)
    {
        auto const& sec = sector[carousel.room];
        for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
        {
            int const next = wall[w].nextsector;
            auto const& a = wall[w].xy;
            if (validSector(next) && (int64_t(sec.floorz) - sector[next].floorz <= (20 << 8)
                || std::any_of(carousel.blades.begin(), carousel.blades.end(), [&](Carousel::Blade const& blade) {
                    return std::any_of(blade.outline.begin(), blade.outline.end(), [&](vec2_t const& p) { return p.x == a.x && p.y == a.y; }); }))) continue;
            auto const& b = wall[wall[w].point2].xy;
            carousel.walls.push_back({ { a.x, a.y, 0 }, { b.x, b.y, 0 } });
        }
    }
}

void addRims(Snapshot& world)
{
    constexpr double Pinch = 100.;
    std::vector<int> loop;
    enum { Open, Solid, Cliff };
    std::vector<char> kind;
    for (int n = 0; n < numsectors; ++n)
    {
        auto const& sec = sector[n];
        auto& room = world.rooms[n];
        if (room.moving || room.rotating || room.water || !room.concave || sec.lotag == ST_2_UNDERWATER) continue;
        kind.assign(sec.wallnum, Open);
        bool solid = false, cliff = false;
        for (int i = 0; i < sec.wallnum; ++i)
        {
            auto const& a = wall[sec.wallptr + i];
            auto const& b = wall[a.point2];
            if (!validSector(a.nextsector) || (a.cstat & 1)) { kind[i] = Solid; solid = true; continue; }
            int const x = int((int64_t(a.x) + b.x) / 2), y = int((int64_t(a.y) + b.y) / 2);
            int64_t const drop = int64_t(getflorzofslope(a.nextsector, x, y)) - getflorzofslope(n, x, y);
            if (drop < -HighestJump) kind[i] = Solid, solid = true;
            else if (drop > LongDrop) kind[i] = Cliff, cliff = true;
        }
        if (!solid || !cliff) continue;
        Rim rim;
        int cuts = 0;
        auto const at = [](int w) { return vec3_t{ wall[w].x, wall[w].y, 0 }; };
        for (int i = 0; i < sec.wallnum; ++i)
            rim.walls.push_back({ at(sec.wallptr + i), at(wall[sec.wallptr + i].point2) });
        std::vector<bool> done(sec.wallnum);
        for (int first = 0; first < sec.wallnum; ++first)
        {
            if (done[first]) continue;
            loop.clear();
            for (int w = first; w >= 0 && w < sec.wallnum && !done[w]; w = wall[sec.wallptr + w].point2 - sec.wallptr)
            {
                done[w] = true;
                loop.push_back(w);
            }
            int const count = int(loop.size());
            for (int i = 0; i < count; ++i) // The corner at the start of this wall.
                for (int j = 0; j < count && cuts < 64; ++j)
                {
                    int const before = loop[(i + count - 1) % count], after = loop[i], other = loop[j];
                    if (other == before || other == after) continue;
                    bool const corner = (kind[before] == Solid && kind[after] == Solid && kind[other] == Cliff)
                        || (kind[before] == Cliff && kind[after] == Cliff && kind[other] == Solid);
                    auto const& seam = rim.walls[other];
                    if (!corner || segmentDistance(seam.a, seam.b, rim.walls[after].a.x, rim.walls[after].a.y) >= Pinch) continue;
                    uint64_t const bit = uint64_t(1) << cuts++;
                    for (int k = i; k != j; k = (k + 1) % count) rim.walls[loop[k]].side |= bit;
                    rim.walls[other].both |= bit;
                }
        }
        if (!cuts) continue;
        room.rim = int(world.rims.size());
        world.rims.push_back(std::move(rim));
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

// Find places nearby which no visible enemy can see.
void observeHiding(BotState& bot)
{
    for (auto& probe : bot.probes)
    {
        probe.cover = validSector(probe.sector) && !probe.deepDrop && distance(bot.pos, probe.pos) >= 96.;
        for (auto const& enemy : bot.threats)
            if (probe.cover && enemy.visible && !enemy.shrunk && !enemy.shrinking && visible(probe.pos, probe.sector, enemy.pos, enemy.sector)) probe.cover = false;
        bot.canHide |= probe.cover;
    }
}

bool walkTo(DukePlayer_t const& p, vec3_t const& from, int fromSector, vec3_t& spot, int16_t& sectorNum);

// Can bullets reach any part of someone standing over there? They spread, and a
// body is a lot wider than an eye.
bool inLineOfFire(vec3_t const& spot, int sectorNum, Threat const& enemy)
{
    constexpr double HalfWidth = 220.;
    vec3_t const muzzle{ enemy.pos.x, enemy.pos.y, enemy.pos.z - (7 << 8) };
    double const range = std::max(1., distance(spot, enemy.pos));
    double const x = (double(enemy.pos.x) - spot.x) / range, y = (double(enemy.pos.y) - spot.y) / range;
    for (double side : { 0., -HalfWidth, HalfWidth })
    {
        vec3_t const edge{ int(spot.x - y * side), int(spot.y + x * side), spot.z };
        int16_t edgeSector = int16_t(sectorNum);
        updatesector(edge.x, edge.y, &edgeSector);
        if (edgeSector < 0) continue;
        if (visible(edge, edgeSector, muzzle, enemy.sector) || visible({ edge.x, edge.y, edge.z + (16 << 8) }, edgeSector, muzzle, enemy.sector)) return true;
    }
    return false;
}

void observeDuel(Snapshot const& world, BotState& bot, int slot)
{
    constexpr double Sight = 16000.;
    auto& duel = slotStates[slot].duel;
    duel.active = duel.stepOut = duel.advance = duel.deeper = false;
    if (!bot.grounded || bot.underwater || bot.surfaceWater || bot.shrunk || bot.fuse || bot.thrown) return;
    std::vector<Threat const*> gunners;
    Threat const* nearest = nullptr;
    for (auto const& enemy : bot.threats)
    {
        if ((!enemy.miniboss && !enemy.commander) || enemy.health <= 0 || enemy.shrunk || enemy.shrinking || distance(bot.pos, enemy.pos) > Sight) continue;
        gunners.push_back(&enemy);
        if (enemy.visible && (!nearest || distance(bot.pos, enemy.pos) < distance(bot.pos, nearest->pos))) nearest = &enemy;
    }
    if (gunners.empty() || int32_t(duel.restUntil - world.tick) > 0) return;
    double reach = 0.;
    for (auto const& weapon : { std::make_pair(int(RPG_WEAPON__STATIC), 11000.), std::make_pair(int(DEVISTATOR_WEAPON__STATIC), 9000.),
            std::make_pair(int(SHRINKER_WEAPON__STATIC), 9000.),
            std::make_pair(int(CHAINGUN_WEAPON__STATIC), 7500.), std::make_pair(int(PISTOL_WEAPON__STATIC), 7500.), std::make_pair(int(SHOTGUN_WEAPON__STATIC), 5000.) })
        if (armed(bot, world.weaponIds[weapon.first])) reach = std::max(reach, weapon.second);
    auto const& p = *g_player[slot].ps;
    // Raising the right weapon takes most of a second. Not in their sight.
    auto const drawing = [&](Threat const& enemy, vec3_t const& from) {
        int const kind = enemy.miniboss ? soloWeapon(world, bot, enemy, distance(from, enemy.pos), false) : -1;
        if (kind != SHRINKER_WEAPON__STATIC && kind != RPG_WEAPON__STATIC && kind != DEVISTATOR_WEAPON__STATIC) return false;
        return bot.weapon != world.weaponIds[kind] || std::abs(p.weapon_pos) > 3;
    };
    // Where is the closest place which none of them can hit? A place which none
    // of them can see is better than nothing.
    auto const findCover = [&](Threat const& foe, double best) {
        double closest = best;
        bool found = false, sheltered = false;
        for (int run : { 250, 450, 700, 1100, 1700, 2400 })
        {
            if (run >= best) break;
            for (int i = 0; i < Directions; ++i)
            {
                int const angle = i * 2048 / Directions;
                vec3_t spot{ bot.pos.x + mulscale14(run, sintable[(angle + 512) & 2047]), bot.pos.y + mulscale14(run, sintable[angle]), bot.pos.z };
                int16_t sectorNum = int16_t(bot.sector);
                if (!walkTo(p, bot.pos, bot.sector, spot, sectorNum) || !validSector(sectorNum) || world.rooms[sectorNum].damaging) continue;
                if (std::any_of(gunners.begin(), gunners.end(), [&](Threat const* enemy) {
                        return visible(spot, sectorNum, enemy->pos, enemy->sector); })) continue;
                bool const safe = std::none_of(gunners.begin(), gunners.end(), [&](Threat const* enemy) { return inLineOfFire(spot, sectorNum, *enemy); });
                // Of two equally close places take the one further away from them.
                double const cost = run - .1 * (distance(spot, foe.pos) - distance(bot.pos, foe.pos));
                if (safe < sheltered || (safe == sheltered && cost >= closest)) continue;
                closest = cost;
                sheltered = safe;
                duel.cover = spot;
                found = true;
            }
            if (sheltered || (found && run >= 1100)) break;
        }
        return found;
    };
    if (nearest)
    {
        duel.seenAt = world.tick;
        duel.corner = bot.pos;
        duel.look = direction(bot.pos, nearest->pos);
        duel.hidden = false;
        bool const near = distance(bot.pos, nearest->pos) < reach;
        if (near) duel.waitingSince = 0;
        if (near && !bot.reloading && !drawing(*nearest, bot.pos))
        {
            // Step out far enough to clear the edge of the cover, then fire.
            int const weapon = bot.weapon;
            bool const single = weapon == world.weaponIds[RPG_WEAPON__STATIC] || weapon == world.weaponIds[DEVISTATOR_WEAPON__STATIC]
                || weapon == world.weaponIds[SHOTGUN_WEAPON__STATIC] || weapon == world.weaponIds[SHRINKER_WEAPON__STATIC];
            if (single && duel.steppedOutAt && world.tick - duel.steppedOutAt < TickRate && distance(bot.pos, duel.cover) > 32.)
            {
                double const length = distance(bot.pos, duel.cover);
                vec3_t spot{ int(bot.pos.x + (bot.pos.x - duel.cover.x) * 300. / length), int(bot.pos.y + (bot.pos.y - duel.cover.y) * 300. / length), bot.pos.z };
                int16_t sectorNum = int16_t(bot.sector);
                if (walkTo(p, bot.pos, bot.sector, spot, sectorNum) && !world.rooms[sectorNum].damaging)
                {
                    duel.corner = spot;
                    duel.advance = duel.active = true;
                    bot.duel = duel;
                    duel.corner = bot.pos;
                }
            }
            return;
        }
        duel.steppedOutAt = 0;
        duel.active = findCover(*nearest, near ? 900. : 2600.);
        if (duel.active) bot.duel = duel;
        return;
    }
    if (world.tick - duel.seenAt > 8 * TickRate || !duel.seenAt || distance(bot.pos, duel.corner) > 3000.) return;
    // Out of sight. Come back out with a loaded weapon once they are in reach.
    bool const near = std::any_of(gunners.begin(), gunners.end(), [&](Threat const* enemy) { return distance(duel.corner, enemy->pos) < reach; });
    if (!duel.waitingSince) duel.waitingSince = world.tick;
    // The shrunken ones grow back soon. Don't wait for the others for long.
    bool const prey = std::any_of(bot.threats.begin(), bot.threats.end(), [](Threat const& t) { return t.miniboss && t.health > 0 && t.shrunk; });
    if (world.tick - duel.waitingSince > (prey ? 1 : 6) * TickRate)
    {
        // They don't come. Go on.
        duel.waitingSince = 0;
        duel.restUntil = world.tick + (prey ? 3 : 8) * TickRate;
        return;
    }
    duel.active = duel.hidden = true;
    Threat const* first = nullptr;
    for (auto const* enemy : gunners)
        if (!first || distance(duel.corner, enemy->pos) < distance(duel.corner, first->pos)) first = enemy;
    duel.stepOut = near && !bot.reloading && !drawing(*first, duel.corner);
    duel.foe = first->id;
    if (duel.stepOut) duel.steppedOutAt = world.tick;
    // Being out of sight doesn't mean being out of the way of the bullets.
    else if (std::any_of(gunners.begin(), gunners.end(), [&](Threat const* enemy) { return inLineOfFire(bot.pos, bot.sector, *enemy); }))
        duel.deeper = findCover(*first, 1200.);
    bot.duel = duel;
}

void observeAmbush(Snapshot const& world, BotState& bot, int slot)
{
    constexpr double Nearest = 1500., Farthest = 4500., Blast = 830.;
    constexpr int Reserve = 2; // Cracked walls and tripmines need some as well.
    auto& state = slotStates[slot];
    bool const waiting = (bot.duel.active && bot.duel.hidden && !bot.duel.stepOut) || (bot.holdout.active && bot.holdout.reached);
    if (!waiting || !bot.grounded || bot.shrunk || bot.thrown || bot.fuse || bot.mine.sprite >= 0 || bot.kickback
        || bot.ammo[HANDBOMB_WEAPON] <= Reserve || int32_t(state.ambushRest - world.tick) > 0
        || std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& t) {
            // It takes a lot more than a pipebomb to stop a battlelord.
            return !t.shrunk && t.health > 0 && (t.visible || (t.miniboss && distance(bot.pos, t.pos) < 6000.)); })) return;
    vec3_t const corner = bot.duel.active ? bot.duel.corner : bot.holdout.opening;
    double value = 0.;
    for (auto const& enemy : bot.threats)
        if (enemy.health >= 75 && !enemy.shrunk && !enemy.shrinking && !enemy.drone && !enemy.egg && !enemy.boss
            && std::abs(int64_t(enemy.pos.z) - bot.pos.z) < LongDrop && distance(enemy.pos, corner) < 2600.)
            value += enemy.enforcer ? 1. : .5;
    if (value < 1.) return;
    // It bounces back from whatever is close, and lands a little further on.
    int const look = direction(bot.pos, corner);
    hitdata_t hit{};
    hitscan(&bot.pos, int16_t(bot.sector), sintable[(look + 512) & 2047], sintable[look & 2047], 0, &hit, CLIPMASK1);
    double const open = hit.sect < 0 ? 0. : distance(bot.pos, { hit.x, hit.y, hit.z });
    double const reach = std::min(distance(bot.pos, corner) + Blast, Farthest);
    if (open < Nearest) return;
    bot.ambush = { { bot.pos.x + mulscale14(2048, sintable[(look + 512) & 2047]), bot.pos.y + mulscale14(2048, sintable[look & 2047]), bot.pos.z },
        true, std::min(reach, open) > 2500. };
}

// Let them come close to the bomb before setting it off.
bool ambushReady(DukePlayer_t const& p, uint32_t waited)
{
    constexpr double Deadly = 830., Painful = 1600.;
    if (waited > 4 * TickRate) return true;
    bool seen = false;
    for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            auto const& bomb = sprite[i];
            if (bomb.picnum != HEAVYHBOMB || bomb.owner != p.i || !bomb.xrepeat || !validSector(bomb.sectnum)) continue;
            int hurt = 0;
            for (int j = headspritestat[STAT_ACTOR]; j >= 0; j = nextspritestat[j])
            {
                auto const& s = sprite[j];
                if (!aliveEnemy(j) || !s.xrepeat || !A_CheckEnemySprite(&s) || s.extra <= 0 || !validSector(s.sectnum)) continue;
                auto const at = spriteCenter(j);
                seen |= distance(p.pos, at) < 9000. && visible(p.pos, p.cursectnum, at, s.sectnum);
                double const gap = distance(at, bomb.xyz);
                if (gap > Painful || !visible({ bomb.x, bomb.y, bomb.z - (12 << 8) }, bomb.sectnum, at, s.sectnum)) continue;
                if (gap < Deadly) return true;
                ++hurt;
            }
            if (hurt > 1) return true;
        }
    // Under fire, waiting any longer is worse than wasting a bomb.
    return seen && waited > TickRate / 2;
}

// There is no cover in the air but the way the bot came. Raising a weapon takes
// most of a second, so do that and reload out of sight of a small boss.
void observeHover(Snapshot const& world, BotState& bot, int slot)
{
    constexpr double Sight = 12000., Spacing = 192.;
    auto& state = slotStates[slot];
    auto& trail = state.airTrail;
    if (!bot.jetpack || bot.shrunk || bot.underwater)
    {
        trail.clear();
        state.hoverSince = 0;
        return;
    }
    if (!trail.empty() && distance(trail.back(), bot.pos) > 1500.) trail.clear();
    Threat const* foe = nullptr;
    for (auto const& enemy : bot.threats)
        if (enemy.miniboss && enemy.health > 0 && !enemy.shrunk && !enemy.shrinking && distance(bot.pos, enemy.pos) < Sight
            && (!foe || std::make_pair(!enemy.visible, distance(bot.pos, enemy.pos)) < std::make_pair(!foe->visible, distance(bot.pos, foe->pos)))) foe = &enemy;
    int const kind = foe ? soloWeapon(world, bot, *foe, distance(bot.pos, foe->pos), false) : -1;
    int const weapon = kind >= 0 ? world.weaponIds[kind] : -1;
    auto const& p = *g_player[slot].ps;
    bool const ready = bot.weapon == weapon && !bot.kickback && !p.weapon_pos;
    if (foe && foe->visible && !state.hoverSince) state.hoverSince = world.tick;
    // Fuel and patience are limited.
    bool const willing = foe && weapon >= 0 && bot.inventory[GET_JETPACK] > 300
        && (!state.hoverSince || world.tick - state.hoverSince < 20 * TickRate);
    if (willing && foe->visible)
    {
        while (trail.size() > 1 && distance(trail.back(), bot.pos) < Spacing) trail.pop_back();
        if (!trail.empty()) bot.hover = { trail.back(), foe->pos, world.tick, weapon, true, true };
        return;
    }
    if (willing && !ready && state.hoverSince)
    {
        bot.hover = { bot.pos, foe->pos, world.tick, weapon, true, false };
        return;
    }
    if (trail.empty() || distance(trail.back(), bot.pos) >= Spacing) trail.push_back(bot.pos);
    if (trail.size() > 64) trail.erase(trail.begin());
}

// Being outnumbered or badly hurt in the open is deadly. Go back the way the
// bot came to a spot which overlooks the last opening, and wait there.
void observeHoldout(Snapshot const& world, BotState& bot, int slot)
{
    constexpr double Spacing = 192., LongestRun = 4500., LongestShot = 2600.;
    constexpr int StepUp = 24 << 8;
    auto& state = slotStates[slot];
    auto& trail = state.trail;
    auto& hold = state.holdout;
    if (!bot.grounded || bot.underwater || bot.surfaceWater || bot.shrunk)
    {
        hold.active = false;
        return;
    }
    if (!trail.empty() && distance(trail.back().first, bot.pos) > 1500.)
    {
        trail.clear();
        hold = {};
    }
    int menace = 0;
    for (auto const& enemy : bot.threats)
        if (enemy.visible && !enemy.shrunk && !enemy.shrinking && !enemy.drone && !enemy.egg && enemy.health > 0 && distance(bot.pos, enemy.pos) < 7000.)
            menace += enemy.miniboss || enemy.commander ? 2 : 1;
    int const kills = g_player[slot].ps->actors_killed;
    if (kills != state.holdKills)
    {
        state.holdKills = kills;
        state.holdAttempts = 0;
    }
    if (hold.active)
    {
        if (menace) state.holdSeen = world.tick;
        while (!trail.empty() && distance(trail.back().first, hold.pos) > 1. && distance(trail.back().first, bot.pos) < 160.) trail.pop_back();
        hold.next = trail.empty() ? hold.pos : trail.back().first;
        // Following every step of the way back takes too long under fire. Cut
        // the corners, but stick to the way which the bot has come among mines.
        if (!hold.reached && std::none_of(world.mines.begin(), world.mines.end(), [&](Tripwire const& mine) {
                return wireDistance(mine, bot.pos.x, bot.pos.y) < 2000.; }))
            for (auto const& crumb : trail)
            {
                vec3_t spot = crumb.first;
                int16_t sectorNum = -1;
                if (!walkTo(*g_player[slot].ps, bot.pos, bot.sector, spot, sectorNum) || std::abs(int64_t(spot.z) - crumb.first.z) > (16 << 8)) continue;
                hold.next = crumb.first;
                break;
            }
        hold.reached |= distance(bot.pos, hold.pos) < 160.;
        bool const blocked = !hold.reached && state.stuck > 10;
        bool const waited = hold.reached && world.tick - state.holdSeen > 4 * TickRate;
        bool const late = world.tick - state.holdStarted > (hold.reached ? 40 : 6) * TickRate;
        if (waited || late || blocked || !hasBullets(world, bot))
        {
            hold.active = false;
            // Someone who doesn't follow has to be fought where they stand.
            bool const futile = late || blocked || ++state.holdAttempts >= 3;
            state.holdRest = world.tick + (futile ? 25 : 1) * TickRate;
            if (futile) state.holdAttempts = 0;
        }
        bot.holdout = hold;
        return;
    }
    if (trail.empty() || distance(trail.back().first, bot.pos) >= Spacing) trail.push_back({ bot.pos, int16_t(bot.sector) });
    if (trail.size() > 64) trail.erase(trail.begin());
    bool const weak = bot.health + bot.inventory[GET_SHIELD] / 2 < 45;
    if (menace < (weak ? 1 : 2) || int32_t(state.holdRest - world.tick) > 0 || !hasBullets(world, bot)) return;

    vec3_t previous = bot.pos, opening = bot.pos;
    int16_t previousSector = bot.sector, openingSector = bot.sector;
    int spot = -1;
    double walked = 0.;
    for (int i = int(trail.size()) - 1; i >= 0; --i)
    {
        auto const& crumb = trail[i];
        if (!validSector(crumb.second) || crumb.first.z < previous.z - StepUp
            || againstBelt(crumb.second, double(crumb.first.x) - previous.x, double(crumb.first.y) - previous.y)
            || !visible(previous, previousSector, crumb.first, crumb.second)) break;
        walked += distance(previous, crumb.first);
        previous = crumb.first;
        previousSector = crumb.second;
        bool const exposed = std::any_of(bot.threats.begin(), bot.threats.end(), [&](Threat const& enemy) {
            return enemy.health > 0 && !enemy.shrunk && !enemy.egg && distance(enemy.pos, crumb.first) < 9000.
                && visible(crumb.first, crumb.second, enemy.pos, enemy.sector);
        });
        if (exposed)
        {
            if (walked > LongestRun) break;
            opening = crumb.first;
            openingSector = crumb.second;
            spot = -1;
            continue;
        }
        bool const overlooks = visible(crumb.first, crumb.second, opening, openingSector);
        if (spot >= 0 && !overlooks) break;
        spot = i;
        if (!overlooks || distance(crumb.first, opening) > LongestShot) break;
    }
    if (spot < 0) return;
    hold = { trail[spot].first, opening, trail.back().first, true, false };
    state.holdStarted = state.holdSeen = world.tick;
    bot.holdout = hold;
}

// Where does a straight walk to a spot end? Never step over a ledge.
bool walkTo(DukePlayer_t const& p, vec3_t const& from, int fromSector, vec3_t& spot, int16_t& sectorNum)
{
    vec3_t pos = from;
    sectorNum = int16_t(fromSector);
    auto& body = sprite[p.i];
    auto const cstat = body.cstat;
    body.cstat = 0;
    int const steps = std::max(1, int(distance(from, spot) / 300.));
    bool fits = true;
    for (int i = 0; i < steps && fits; ++i)
    {
        int const floor = getflorzofslope(sectorNum, pos.x, pos.y);
        vec3_t const before = pos;
        int const dx = (spot.x - from.x) / steps, dy = (spot.y - from.y) / steps;
        fits = !againstBelt(sectorNum, dx, dy);
        if (!fits) break;
        clipmove(&pos, &sectorNum, dx * 16384, dy * 16384, 164, 4 << 8, p.autostep, CLIPMASK0);
        fits = validSector(sectorNum) && std::abs(pos.x - before.x - dx) < 32 && std::abs(pos.y - before.y - dy) < 32;
        if (!fits) break;
        int const drop = getflorzofslope(sectorNum, pos.x, pos.y) - floor;
        fits = std::abs(drop) <= p.autostep && sector[sectorNum].lotag != ST_1_ABOVE_WATER && sector[sectorNum].lotag != ST_2_UNDERWATER;
        pos.z += drop;
    }
    body.cstat = cstat;
    if (fits) spot = pos;
    return fits;
}

// Hitting one canister lights the fuses of all which are linked to it. They go
// off one after the other. So do tripmines. Where can the bot still run to?
void observeFuses(BotState& bot, DukePlayer_t const& p, MineJob const& job)
{
    struct Fuse { vec3_t pos; int sector; double left, radius; };
    std::vector<Fuse> fuses;
    for (int i = headspritestat[STAT_STANDABLE]; i >= 0; i = nextspritestat[i])
    {
        auto const& s = sprite[i];
        if ((s.picnum != SEENINE && s.picnum != OOZFILTER && s.picnum != SEENINEDEAD && s.picnum != SEENINEDEAD + 1)
            || (s.shade != -32 && s.shade != -33) || !validSector(s.sectnum)
            || distance(s.xyz, bot.pos) > g_seenineRadius + 5000.) continue;
        int const delay = int16_t(s.lotag);
        // Invisible ones blow up as well, provided that they have a delay.
        if (delay <= 0 && delay != -99 && (actor[i].t_data[3] != 1 || !s.xrepeat)) continue; // This one just disappears.
        fuses.push_back({ spriteCenter(i), s.sectnum, std::max(delay, 0) / 3. + (s.xrepeat ? 6. : 0.), double(g_seenineRadius) });
    }
    if (!job.dash && !job.lift)
    {
        constexpr int Blast = 8, Relay = 9; // A mine goes off when its countdown gets here.
        std::vector<int> idle;
        size_t const first = fuses.size();
        for (int i = headspritestat[STAT_STANDABLE]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            if (s.picnum != TRIPBOMB || !s.xrepeat || !validSector(s.sectnum) || distance(s.xyz, bot.pos) > g_tripbombRadius + 9000.) continue;
            int const left = actor[i].t_data[2] - Blast;
            if (actor[i].t_data[2] <= 0) idle.push_back(i);
            else if (left > 0) fuses.push_back({ spriteCenter(i), s.sectnum, double(left), double(g_tripbombRadius) });
        }
        for (size_t at = first; at < fuses.size(); ++at)
            for (size_t n = 0; n < idle.size();)
            {
                auto const& s = sprite[idle[n]];
                auto const lit = fuses[at];
                if (distance(s.xyz, lit.pos) < g_tripbombRadius && visible(lit.pos, lit.sector, spriteCenter(idle[n]), s.sectnum))
                {
                    fuses.push_back({ spriteCenter(idle[n]), s.sectnum, lit.left + Relay, lit.radius });
                    idle.erase(idle.begin() + n);
                }
                else ++n;
            }
    }
    if (fuses.empty()) return;
    auto const harm = [&](vec3_t const& to, int sectorNum) {
        double const length = distance(bot.pos, to);
        double total = 0.;
        for (auto const& fuse : fuses)
        {
            double const run = std::min(1., length > 1. ? std::max(0., fuse.left - 2.) * 120. / length : 1.);
            vec3_t const at{ int(bot.pos.x + (to.x - bot.pos.x) * run), int(bot.pos.y + (to.y - bot.pos.y) * run), to.z };
            double const range = distance(at, fuse.pos);
            if (range > fuse.radius + 150.) continue;
            if (run < 1. || visible(to, sectorNum, fuse.pos, fuse.sector)) total += 100. - 75. * range / (fuse.radius + 150.);
        }
        return total;
    };
    double const staying = harm(bot.pos, bot.sector);
    double least = staying;
    bot.fuseEscape = bot.pos;
    for (int range : { 500, 1000, 1700, 2500, 3500, 4500 })
        for (int angle = 0; angle < 2048; angle += 128)
        {
            vec3_t to = bot.pos;
            to.x += mulscale14(range, sintable[(angle + 512) & 2047]);
            to.y += mulscale14(range, sintable[angle]);
            int16_t sectorNum = -1;
            if (!walkTo(p, bot.pos, bot.sector, to, sectorNum)) continue;
            double const total = harm(to, sectorNum) + range * .001;
            if (total >= least) continue;
            least = total;
            bot.fuseEscape = to;
        }
    if (job.target >= 0 && !job.dash && !job.lift)
    {
        // The cover chosen before has been checked against all of them.
        vec3_t to = job.shelter;
        int16_t sectorNum = -1;
        if (walkTo(p, bot.pos, bot.sector, to, sectorNum) && harm(to, sectorNum) <= least) bot.fuseEscape = to;
    }
    bot.fuse = staying > 0.;
    for (int way = 0; way < Directions && !bot.fuse; ++way)
    {
        int const dx = mulscale14(1000, sintable[(way * 128 + 512) & 2047]), dy = mulscale14(1000, sintable[way * 128]);
        // Judge by the last place before a wall, there may be a way around it.
        for (int part = 4; part > 0; --part)
        {
            vec3_t to{ bot.pos.x + dx * part / 4, bot.pos.y + dy * part / 4, bot.pos.z };
            int16_t sectorNum = -1;
            if (!walkTo(p, bot.pos, bot.sector, to, sectorNum)) continue;
            if (harm(to, sectorNum) > 0.) bot.blastWays |= 1 << way;
            break;
        }
    }
}

// One tripmine sets off the others around it. Look for a place to shoot one of
// them from, a short run away from where none of the explosions can reach.
void planMineShot(Snapshot const& world, BotState const& bot, DukePlayer_t const& p, int target, bool through, MineJob& job)
{
    std::vector<int> group{ target };
    for (size_t at = 0; at < group.size() && group.size() < 24; ++at)
        for (int i = headspritestat[STAT_STANDABLE]; i >= 0; i = nextspritestat[i])
            if (sprite[i].picnum == TRIPBOMB && sprite[i].xrepeat && validSector(sprite[i].sectnum)
                && distance(sprite[i].xyz, sprite[group[at]].xyz) < g_tripbombRadius
                && std::find(group.begin(), group.end(), i) == group.end()) group.push_back(i);
    // An explosion does a quarter of its damage at the edge of its radius.
    auto const harm = [&](vec3_t const& pos, int sectorNum) {
        double total = 0.;
        for (int i : group)
        {
            double const range = distance(sprite[i].xyz, pos);
            if (range < g_tripbombRadius + 100. && visible(pos, sectorNum, spriteCenter(i), sprite[i].sectnum))
                total += 100. - 75. * range / g_tripbombRadius;
        }
        return total;
    };
    auto const inSight = [&](vec3_t const& pos, int sectorNum) {
        auto const aim = spriteCenter(target);
        if (!visible(pos, sectorNum, aim, sprite[target].sectnum)) return false;
        if (!(sprite[target].cstat & CSTAT_SPRITE_BLOCK_HITSCAN)) return true;
        hitdata_t hit{};
        hitscan(&pos, sectorNum, aim.x - pos.x, aim.y - pos.y, aim.z - pos.z, &hit, CLIPMASK1);
        return hit.sprite == target;
    };
    auto const crossesWire = [&](vec3_t const& to) {
        for (int i = 1; i <= 8; ++i)
            for (auto const& mine : world.mines)
                if (wireInTheWay(world, bot.pos, mine)
                    && wireDistance(mine, bot.pos.x + (to.x - bot.pos.x) * i / 8., bot.pos.y + (to.y - bot.pos.y) * i / 8.) < 260.) return true;
        return false;
    };
    struct Spot { vec3_t pos; int16_t sector; bool safe, sees; };
    std::vector<Spot> spots;
    auto const add = [&](vec3_t const& pos, int16_t sectorNum) {
        spots.push_back({ pos, sectorNum, harm(pos, sectorNum) == 0., inSight(pos, sectorNum) });
    };
    add(bot.pos, int16_t(bot.sector));
    for (int range : { 350, 700, 1100, 1600 })
        for (int angle = 0; angle < 2048; angle += 128)
        {
            vec3_t to = bot.pos;
            to.x += mulscale14(range, sintable[(angle + 512) & 2047]);
            to.y += mulscale14(range, sintable[angle]);
            int16_t sectorNum = -1;
            if (walkTo(p, bot.pos, bot.sector, to, sectorNum) && !crossesWire(to)) add(to, sectorNum);
        }
    // Everything within the reach of the mines goes off within a few ticks.
    constexpr double Dash = 850.;
    double best = Unreachable;
    for (auto const& stand : spots)
    {
        if (!stand.sees) continue;
        for (auto const& shelter : spots)
        {
            double const run = distance(stand.pos, shelter.pos), cost = distance(bot.pos, stand.pos) + 2. * run;
            if (!shelter.safe || run > Dash || cost >= best) continue;
            vec3_t to = shelter.pos;
            int16_t sectorNum = -1;
            if (run > 1. && !walkTo(p, stand.pos, stand.sector, to, sectorNum)) continue;
            best = cost;
            job.target = target;
            job.pos = spriteCenter(target);
            job.stand = stand.pos;
            job.shelter = shelter.pos;
            job.dash = job.lift = false;
        }
    }
    if (best < Unreachable) return;

    // Without cover, a lift can carry the bot away from the blast.
    auto const& room = world.rooms[bot.sector];
    if (room.lift && !room.moving)
    {
        double nearest = Unreachable;
        for (auto const& stand : spots)
        {
            double const range = distance(stand.pos, sprite[target].xyz), cost = distance(stand.pos, room.center);
            if (!stand.sees || stand.sector != bot.sector || range < 1100. || range > 5500. || cost >= nearest) continue;
            nearest = cost;
            job.target = target;
            job.pos = spriteCenter(target);
            job.stand = job.shelter = stand.pos;
            job.dash = false;
            job.lift = true;
        }
        if (nearest < Unreachable) return;
    }
    if (room.lift && room.moving) return; // It may still stop somewhere better.
    if (!through) return;

    // There is no cover on this side, and the beams are too high to jump over.
    // The mines take a moment to go off. Run past them and around a corner.
    constexpr double RunUp = 500., Fuse = 5 * 150.;
    double least = Unreachable;
    for (auto const& start : spots)
    {
        if (distance(bot.pos, start.pos) > 1200.) continue;
        for (int angle = 0; angle < 2048; angle += 48)
        {
            double const dx = sintable[(angle + 512) & 2047] / 16384., dy = sintable[angle] / 16384.;
            double enter = Unreachable, leave = 0.;
            for (auto const& mine : world.mines)
            {
                if (std::find(group.begin(), group.end(), mine.sprite) == group.end()) continue;
                double const ux = double(mine.end.x) - mine.origin.x, uy = double(mine.end.y) - mine.origin.y;
                double const x = double(mine.origin.x) - start.pos.x, y = double(mine.origin.y) - start.pos.y, cross = dx * uy - dy * ux;
                if (std::abs(cross) < 1.) continue;
                double const at = (x * uy - y * ux) / cross, along = (x * dy - y * dx) / cross;
                if (at <= 0. || along < 0. || along > 1.) continue;
                enter = std::min(enter, at);
                leave = std::max(leave, at);
            }
            if (enter < RunUp || enter > 2500.) continue;
            for (double const beyond : { Fuse, Fuse + 500. })
            {
                double const length = enter + beyond;
                if (length < leave + 200.) continue;
                vec3_t to{ int(start.pos.x + dx * length), int(start.pos.y + dy * length), start.pos.z };
                int16_t sectorNum = -1;
                if (!walkTo(p, start.pos, start.sector, to, sectorNum)) break;
                double const cost = harm(to, sectorNum) + (beyond - Fuse) * .06 + distance(bot.pos, start.pos) * .01;
                if (cost >= least) continue;
                least = cost;
                job.target = target;
                job.pos = spriteCenter(target);
                job.stand = start.pos;
                job.shelter = to;
                job.dash = true;
                job.lift = false;
            }
        }
    }
}

bool explosiveProp(int i)
{
    if (!DUKE || !E_SpriteIsValid(i) || !sprite[i].xrepeat || (sprite[i].cstat & 257) != 257) return false;
    int const pic = sprite[i].picnum;
    return pic == SEENINE || pic == EXPLODINGBARREL || pic == EXPLODINGBARREL2;
}

void observeBarricade(Snapshot const& world, BotState& bot, int slot)
{
    constexpr int Patience = 3 * TickRate, Limit = 25 * TickRate;
    auto& state = slotStates[slot];
    auto& job = state.barricade;
    auto const& p = *g_player[slot].ps;
    if (job.sprite >= 0)
    {
        if (!explosiveProp(job.sprite) || world.tick - job.since > Limit)
        {
            auto const entry = std::find_if(state.propTime.begin(), state.propTime.end(), [&](auto const& e) { return e.first == job.sprite; });
            if (entry != state.propTime.end()) entry->second = explosiveProp(job.sprite) ? -60 * TickRate : 0;
            job = {};
            return;
        }
    }
    else
    {
        int const portal = state.plan.portal;
        if (portal < 0 || portal >= numwalls || !hasBullets(world, bot)) return;
        vec3_t const middle{ (wall[portal].x + wall[wall[portal].point2].x) / 2, (wall[portal].y + wall[wall[portal].point2].y) / 2, 0 };
        int const heading = direction(bot.pos, middle);
        for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR, STAT_STANDABLE, STAT_DEFAULT })
            for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
            {
                if (!explosiveProp(i) || distance(sprite[i].xyz, bot.pos) > 480. || distance(sprite[i].xyz, bot.pos) > distance(middle, bot.pos)
                    || std::abs(angleDifference(heading, direction(bot.pos, sprite[i].xyz))) > 341) continue;
                auto entry = std::find_if(state.propTime.begin(), state.propTime.end(), [i](auto const& e) { return e.first == i; });
                if (entry == state.propTime.end()) entry = state.propTime.insert(state.propTime.end(), { i, 0 });
                if ((entry->second += PlanningInterval) >= Patience) job.sprite = i, job.since = world.tick;
            }
        if (job.sprite < 0) return;
    }
    // Go back along the way here until all of them are out of reach.
    double const reach = g_seenineRadius + 250.;
    std::vector<vec3_t> props;
    for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR, STAT_STANDABLE, STAT_DEFAULT })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
            if (explosiveProp(i) && distance(sprite[i].xyz, sprite[job.sprite].xyz) < 2. * reach) props.push_back(sprite[i].xyz);
    job.pos = spriteCenter(job.sprite);
    auto const suits = [&](vec3_t const& from, int16_t sectorNum) {
        if (std::any_of(props.begin(), props.end(), [&](vec3_t const& prop) { return distance(prop, from) < reach; })) return false;
        hitdata_t hit{};
        vec3_t eye = from;
        auto& body = sprite[p.i];
        auto const cstat = body.cstat;
        body.cstat = 0;
        hitscan(&eye, sectorNum, job.pos.x - eye.x, job.pos.y - eye.y, job.pos.z - eye.z, &hit, CLIPMASK1);
        body.cstat = cstat;
        return hit.sprite >= 0 && explosiveProp(hit.sprite);
    };
    int16_t const here = int16_t(bot.sector);
    if (suits(bot.pos, here)) job.stand = job.next = bot.pos;
    else
    {
        bool found = false;
        auto const& trail = state.trail;
        for (int i = int(trail.size()) - 1; i >= 0 && !found; --i)
        {
            if (!validSector(trail[i].second)) continue;
            vec3_t spot = trail[i].first;
            int16_t sectorNum = -1;
            if (walkTo(p, bot.pos, bot.sector, spot, sectorNum)) job.next = trail[i].first;
            found = suits(trail[i].first, trail[i].second);
            if (found) job.stand = trail[i].first;
        }
        if (!found)
        {
            job.since -= Limit; // Give up.
            return;
        }
    }
    bot.barricade = job;
}

void observeMines(Snapshot const& world, BotState& bot, int slot)
{
    constexpr double Range = 7000.;
    constexpr int Patience = 20 * TickRate;
    auto const& p = *g_player[slot].ps;
    auto& spent = slotStates[slot].mineTime;
    auto& job = slotStates[slot].mineJob;
    auto const live = [](int i) { return E_SpriteIsValid(i) && sprite[i].picnum == TRIPBOMB && sprite[i].xrepeat; };
    auto const wait = [&](int i) -> int& {
        auto entry = std::find_if(spent.begin(), spent.end(), [i](auto const& e) { return e.first == i; });
        if (entry == spent.end()) entry = spent.insert(spent.end(), { i, 0 });
        return entry->second;
    };
    if (job.target >= 0)
    {
        bool const lost = distance(bot.pos, job.pos) > Range + 1000. || distance(bot.pos, job.stand) > 3000.;
        bool started = !live(job.target);
        for (int i = headspritestat[STAT_STANDABLE]; i >= 0; i = nextspritestat[i])
            started |= live(i) && actor[i].t_data[2] > 0 && distance(sprite[i].xyz, job.pos) < g_tripbombRadius;
        if (!job.hit && started) job.hit = world.tick;
        // Stay in the shelter until the last one has gone off.
        if (lost || (job.hit ? world.tick - job.hit > 2 * TickRate : wait(job.target) > Patience)) job = {};
        else
        {
            if (!job.hit && !world.rooms[bot.sector].moving) wait(job.target) += PlanningInterval;
            bot.mine = { job.pos, job.target, job.hit != 0, true,
                live(job.target) && (sprite[job.target].cstat & CSTAT_SPRITE_BLOCK_HITSCAN), true, false, false, job.stand, job.shelter };
            job.running |= job.dash && distance(bot.pos, job.stand) < 110.;
            bot.mine.dash = job.running;
            bot.mine.lift = job.lift;
            return;
        }
    }
    double nearest = Range;
    for (int i = headspritestat[STAT_STANDABLE]; i >= 0; i = nextspritestat[i])
    {
        if (!live(i) || !validSector(sprite[i].sectnum)) continue;
        auto const pos = spriteCenter(i);
        double const range = distance(bot.pos, pos);
        bool const exploding = actor[i].t_data[2] > 0;
        double const cost = exploding ? range - Range : range;
        if (cost >= nearest || (exploding && range > g_tripbombRadius) || !visible(bot.pos, bot.sector, pos, sprite[i].sectnum)) continue;
        if (!exploding)
        {
            if (wait(i) > Patience || !(sprite[i].cstat & CSTAT_SPRITE_BLOCK_HITSCAN ? hasBullets(world, bot) : hasExplosives(world, bot))) continue;
            // Only a beam in the way is worth the trouble.
            bool harmful = false;
            for (int n = connecthead; n >= 0; n = connectpoint2[n])
                harmful |= n != slot && playing(n) && g_player[n].ps && distance(g_player[n].ps->pos, pos) < g_tripbombRadius
                    && visible(g_player[n].ps->pos, g_player[n].ps->cursectnum, pos, sprite[i].sectnum);
            if (harmful) continue;
        }
        nearest = cost;
        bot.mine = { pos, i, exploding, false, (sprite[i].cstat & CSTAT_SPRITE_BLOCK_HITSCAN) != 0 };
    }
    if (bot.mine.sprite < 0) return;
    if (!bot.mine.exploding)
    {
        if (world.tick - job.searched >= 6 || !job.searched)
        {
            // Is there a beam on the way which cannot be avoided?
            int const portal = slotStates[slot].plan.portal;
            bool through = false;
            if (portal >= 0 && portal < numwalls)
            {
                double const x = (double(wall[portal].x) + wall[wall[portal].point2].x) * .5, y = (double(wall[portal].y) + wall[wall[portal].point2].y) * .5;
                for (auto const& mine : world.mines)
                {
                    // Too low to crawl under it, and no room to jump over it?
                    int const above = bot.pos.z + PHEIGHT - mine.origin.z;
                    through |= wireDistance(mine, x, y) < 900. && wireInTheWay(world, bot.pos, mine) && above < CrawlUnder
                        && validSector(mine.sector) && sector[mine.sector].floorz - sector[mine.sector].ceilingz < above + PHEIGHT + (12 << 8);
                }
            }
            planMineShot(world, bot, p, bot.mine.sprite, through, job);
            job.searched = world.tick;
        }
        // Keep walking. There may be a better place further on.
        if (job.target < 0) bot.mine = {};
        else
        {
            bot.mine.planned = bot.mine.safe = true;
            bot.mine.stand = job.stand;
            bot.mine.shelter = job.shelter;
            bot.mine.lift = job.lift;
        }
        return;
    }
    for (auto& probe : bot.probes)
        probe.cover = validSector(probe.sector) && !probe.deepDrop && distance(bot.pos, probe.pos) >= 96.
            && !visible(probe.pos, probe.sector, bot.mine.pos, sprite[bot.mine.sprite].sectnum);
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

// Leaning over an edge, a player still stands on the floor next door.
int ledgeUnderfoot(DukePlayer_t const& p)
{
    auto const& pit = sector[p.cursectnum];
    int const feet = p.pos.z + PHEIGHT;
    if (!p.on_ground || p.spritebridge || p.jetpack_on || p.jumping_counter
        || int64_t(getflorzofslope(p.cursectnum, p.pos.x, p.pos.y)) - feet <= (24 << 8)) return p.cursectnum;
    int best = p.cursectnum;
    double nearest = 172.;
    for (int w = pit.wallptr, end = w + pit.wallnum; w < end; ++w)
    {
        if (!validSector(wall[w].nextsector)) continue;
        auto const& a = wall[w];
        auto const& b = wall[a.point2];
        double const range = segmentDistance({ a.x, a.y, 0 }, { b.x, b.y, 0 }, p.pos.x, p.pos.y);
        if (range < nearest && std::abs(int64_t(getflorzofslope(a.nextsector, p.pos.x, p.pos.y)) - feet) <= (8 << 8))
            nearest = range, best = a.nextsector;
    }
    return best;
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
    bot.sector = !validSector(p.cursectnum) ? -1 : DUKE && rules::coop() ? ledgeUnderfoot(p) : p.cursectnum;
    if (bot.health <= 0 || bot.sector < 0 || bot.down || bot.out) return;
    bot.angle = normalizeAngle(fix16_to_int(p.q16ang));
    bot.pos = p.pos;
    bot.stuck = slotStates[slot].stuck;
    bot.maxHealth = p.max_player_health;
    bot.maxArmor = p.max_shield_amount;
    bot.drift = { p.pos.x - p.opos.x, p.pos.y - p.opos.y, p.on_ground ? p.pos.z - p.opos.z : 0 };
    bot.ownedWeapons = p.gotweapon;
    bot.weapon = p.curr_weapon;
    bot.kickback = p.kickback_pic;
    // A player who has died can't set off the bombs of the previous life.
    // Once the arm swings back, the bomb is as good as out.
    bot.windingUp = world.duke && world.coop && p.curr_weapon == HANDBOMB_WEAPON && p.kickback_pic > 0 && !ownBomb(p);
    bot.thrown = bot.windingUp || (ownBomb(p) && (p.gotweapon & BIT(HANDBOMB_WEAPON)) && currentTick - slotStates[slot].thrownAt < 20 * TickRate);
    bot.farAmbush = slotStates[slot].plan.longThrow;
    bot.inFlight = bot.thrown && !bot.windingUp && currentTick - slotStates[slot].thrownAt < 3 * TickRate / 2;
    if (world.duke && world.coop && bot.thrown) findShelter(world, bot, p);
    bot.accessMask = p.got_access;
    // The pickup scripts check width, while movement and firing check height.
    bot.shrunk = world.duke ? (sprite[p.i].xrepeat < 32 || sprite[p.i].yrepeat < 32) : sprite[p.i].xrepeat < 8;
    if (world.duke && bot.shrunk && sector[bot.sector].floorz - sector[bot.sector].ceilingz >= PHEIGHT) bot.shrunkFor = shrunkFor(p);
    bot.jetpack = p.jetpack_on != 0;
    bot.underwater = sector[bot.sector].lotag == ST_2_UNDERWATER;
    bot.air = p.airleft + p.inv_amount[GET_SCUBA];
    bot.surfaceWater = sector[bot.sector].lotag == ST_1_ABOVE_WATER;
    bot.surfaceSpeed = p.vel.z;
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
        auto const ride = std::find_if(current.rides.begin(), current.rides.end(), [&](auto const& entry) { return entry.first == current.lastTrain; });
        if (ride != current.rides.end()) ride->second = world.tick;
        else current.rides.emplace_back(current.lastTrain, world.tick);
    }
    if (state.ridesAccess != bot.accessMask)
    {
        slotStates[slot].rides.clear();
        slotStates[slot].ridesAccess = bot.accessMask;
    }
    bot.rides = state.rides;
    if (world.tick - state.trainTick < 45 * TickRate && state.trainAccess == bot.accessMask)
        bot.lastTrain = state.lastTrain;
    auto const& turn = state.plan.turn;
    if (turn.sector == bot.sector && int32_t(turn.until - world.tick) > 0) bot.turningTo = state.plan.portal;
    if (bot.sector != turn.sector && validSector(turn.sector)
        && int32_t(turn.until - world.tick) > 0
        && p.on_ground && world.coop && sector[bot.sector].floorz == sector[turn.sector].floorz
        && (turn.rounded || distance(bot.pos, turn.first) < 2 * ProbeDistance)
        && distance(bot.pos, turn.second) > 84.)
        bot.turn = turn;
    bot.usedControls = state.usedControls;
    bot.headingFor = state.plan.headingFor;
    bot.fleeing = state.plan.fleeing;
    bot.bossRefuge = state.plan.refuge;
    bot.fetching = state.plan.pickupSprite;
    bot.discovered = state.discovered;
    bot.lostWay = world.tick - state.knewWayAt;
    bot.age = world.tick - state.revivedAt;
    bot.restocking = state.restocked ? world.tick - state.restockedFrom : 0;
    bot.known = state.known;
    bot.furthest = state.furthest;
    bot.crossing = state.plan.crossing;
    bot.crossingUntil = state.plan.crossingUntil;
    bot.idle = world.tick - state.lastObjectiveAt > 4 * TickRate;
    bot.outOfIdeas = world.tick - state.lastObjectiveAt > 60 * TickRate;
    // Rather risk a life than wait forever on a ledge which is too high.
    if (bot.outOfIdeas) slotStates[slot].desperateUntil = world.tick + 20 * TickRate;
    bot.desperate = world.duke && world.coop && int32_t(state.desperateUntil - world.tick) > 0;
    bot.cautious = state.cautious;
    bot.firstLife = state.firstLife;
    bot.engagedTarget = state.plan.targetId;
    bot.enteredFrom = state.enteredFrom;
    bot.enteredAt = state.enteredAt;
    bool const underFire = bot.underFire = int32_t(state.hitscanFireUntil - world.tick) > 0;
    for (auto const& failed : state.failedObjectives)
        if (int32_t(failed.until - world.tick) > 0) bot.avoidObjectives.push_back(failed.id);
    for (auto const& failed : state.failedPickups)
        if (int32_t(failed.until - world.tick) > 0) bot.avoidPickups.push_back(failed.id);
    auto const& duct = state.plan.duct;
    if (validSector(duct.sector) && world.rooms[duct.sector].crawlspace && state.enteredFrom != duct.sector
        && world.tick - state.plan.tick <= PlanLifetime && (world.rooms[bot.sector].crawlspace || int32_t(duct.until - world.tick) > 0))
        bot.duct = duct;
    if (world.tick - state.plan.tick <= PlanLifetime) bot.dashTo = state.plan.dashTo;
    // It takes a moment for a train to set off after the press.
    int running = 0;
    bot.trainDue = world.coop && state.pressed.tag > 0 && world.tick - state.pressed.at < TickRate
        && sendsTrains(state.pressed.tag, running);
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
        observeBends(bot, bot.sector, bot.pos.z, bot.step, state.immediateReturns >= 4, world.coop && !(world.mask & ~BIT(slot)));
    if (world.duke) observeApproach(world, bot, state.plan);
    if (world.duke && (state.plan.detour.obstacle.sprite >= 0 || state.plan.detour.obstacle.sector >= 0))
    {
        bot.detour = state.plan.detour;
        auto const& obstacle = state.plan.detour.obstacle;
        bot.detour.obstacle = obstacle.sprite >= 0 ? blockingProp(0xc000 | obstacle.sprite)
                                                  : raisedObstacle(world, bot, obstacle.sector);
    }
    for (size_t i = 0; i < state.failedPortals.size(); ++i)
    {
        auto const& blocked = state.failedPortals[i];
        if (int32_t(world.tick - blocked.until) < 0) bot.avoidPortals[i] = blocked.id;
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
                bot.alliesDown.push_back({ other.cursectnum, other.pos });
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
                // The small ones may let bullets pass, but can still be stomped.
                bool const prey = bot.unsupported && s.extra > 0 && shrunkEnemy(s);
                if (!aliveEnemy(i) || !s.xrepeat || !s.yrepeat || (world.coop && !prey && (s.cstat & 33024) != 256) || !A_CheckEnemySprite(&s) || !validSector(s.sectnum)) continue;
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
                bot.threats.push_back({ aim, velocity(s), i, s.sectnum, std::max<int>(1, s.extra), seen, false, attackUntil(i, false), false, boss, s.picnum == EGG,
                                        s.pal && (bossTile(s.picnum) || s.picnum == BOSS1STAYPUT), DUKE && s.picnum == DRONE,
                                        shrinkableEnemy(s), DUKE && (s.picnum == COMMANDER || s.picnum == COMMANDERSTAYPUT), shrunkEnemy(s),
                                        shrinkingEnemy(i), DUKE && i == state.rayTarget && rayUnderway(p, i),
                                        DUKE && (s.picnum == LIZMAN || s.picnum == LIZMANSTAYPUT || s.picnum == LIZMANSPITTING || s.picnum == LIZMANJUMP),
                                        DUKE && (s.picnum == PIGCOP || s.picnum == PIGCOPSTAYPUT || s.picnum == PIGCOPDIVE),
                                        DUKE && s.picnum >= GREENSLIME && s.picnum < GREENSLIME + 8 });
                if (!bot.bossNearby && boss && seen && bot.unsupported && underFire)
                    observeCover(bot, aim, s.sectnum);
                bot.bossNearby |= boss;
            }
        }
    }
    bot.launchBlocked = int32_t(slotStates[slot].noLaunchUntil - world.tick) > 0;
    if (bot.bossNearby) slotStates[slot].bossUntil = world.tick + 10 * TickRate;
    bot.bossFight = world.bossEncounter && (!bot.unsupported || int32_t(slotStates[slot].bossUntil - world.tick) > 0);
    bool const nearExit = world.coop && bot.unsupported && std::any_of(world.objectives.begin(), world.objectives.end(),
        [&](Objective const& obj) {
            return obj.gate == GateUse::AwaitExit && distance(obj.pos, bot.pos) < 1200.
                && std::abs(int64_t(obj.pos.z) - bot.pos.z) < LongDrop;
        });
    int const target = slotStates[slot].plan.targetId;
    if (world.duke && bot.unsupported && E_SpriteIsValid(target) && validSector(sprite[target].sectnum))
    {
        auto const aim = spriteCenter(target);
        if (visible(bot.pos, bot.sector, aim, sprite[target].sectnum))
            for (auto& probe : bot.probes) probe.losesTarget = validSector(probe.sector) && !visible(probe.pos, probe.sector, aim, sprite[target].sectnum);
    }
    if (world.duke && bot.unsupported && !bot.bossFight)
    {
        // Leave an enemy alone for a while if nothing comes of the fight.
        auto& futile = slotStates[slot].futile;
        for (auto& enemy : bot.threats)
        {
            if (enemy.id != target || !enemy.visible || enemy.miniboss || enemy.commander || enemy.boss) continue;
            uint32_t const passed = world.tick - futile.seenAt;
            if (enemy.id != futile.id || enemy.health != futile.health || bot.kickback) futile.ticks = 0;
            else futile.ticks += std::min<uint32_t>(passed, TickRate / 4);
            futile.id = enemy.id;
            futile.health = enemy.health;
            futile.seenAt = world.tick;
            if (futile.ticks > 8 * TickRate)
            {
                futile.ignored = enemy.id;
                futile.until = world.tick + 20 * TickRate;
                futile.ticks = 0;
            }
        }
        if (int32_t(futile.until - world.tick) > 0)
            for (auto& enemy : bot.threats)
                if (enemy.id == futile.ignored) enemy.protectedTarget = true;
    }
    auto& peek = slotStates[slot].peek;
    if (world.duke && bot.unsupported && !bot.bossFight)
    {
        // The shotgun and the rocket launcher need a while between two shots.
        int const launch = bot.weapon == SHOTGUN_WEAPON ? 5 : bot.weapon == RPG_WEAPON ? 5 : INT32_MAX;
        bot.reloading = bot.kickback >= launch && (bot.weapon != SHOTGUN_WEAPON || bot.kickback < 24);
        // A shrink ray is slow. Wait out of sight for it to arrive.
        if (bot.weapon == SHRINKER_WEAPON && state.rayAt && world.tick - state.rayAt < 3
            && std::any_of(bot.threats.begin(), bot.threats.end(), [](Threat const& t) { return t.miniboss && t.visible && !t.shrunk; })) bot.reloading = true;
        bool const exposed = std::any_of(bot.threats.begin(), bot.threats.end(), [](Threat const& t) { return t.visible && !t.shrunk; });
        if (exposed)
        {
            peek.pos = bot.pos;
            peek.sector = bot.sector;
            peek.tick = world.tick;
            if (E_SpriteIsValid(slotStates[slot].plan.targetId)) peek.look = direction(bot.pos, sprite[slotStates[slot].plan.targetId].xyz);
            bool const enforcers = std::any_of(bot.threats.begin(), bot.threats.end(), [](Threat const& t) { return t.enforcer && t.visible && !t.shrunk; });
            if (bot.reloading || enforcers) observeHiding(bot);
            // Don't change weapons each time when passing a corner.
            if (enforcers && !bot.canHide) slotStates[slot].inOpenUntil = world.tick + 2 * TickRate;
            bot.noCover = int32_t(slotStates[slot].inOpenUntil - world.tick) > 0;
        }
        // Come back out once the weapon is ready.
        else if (slotStates[slot].plan.hiding && world.tick - peek.tick < 2 * TickRate && distance(bot.pos, peek.pos) > 128.) bot.peek = peek;
    }
    if (world.duke && world.coop && bot.unsupported && bot.grounded) observeFuses(bot, p, state.mineJob);
    if (world.duke && bot.unsupported && bot.bossNearby && bot.grounded && !bot.underwater)
    {
        bot.hasLanes = true;
        for (int i = 0; i < Directions; ++i)
        {
            int const angle = i * 2048 / Directions;
            vec3_t spot = bot.pos;
            int16_t sectorNum = int16_t(bot.sector);
            bot.lanes[i] = bot.pos;
            for (int run : { 3200, 1600, 800, 400 })
            {
                spot = { bot.pos.x + mulscale14(run, sintable[(angle + 512) & 2047]), bot.pos.y + mulscale14(run, sintable[angle]), bot.pos.z };
                sectorNum = int16_t(bot.sector);
                if (!walkTo(p, bot.pos, bot.sector, spot, sectorNum)) continue;
                bot.lanes[i] = spot;
                break;
            }
            bot.laneEnds[i] = sectorNum;
        }
    }
    if (world.duke && bot.unsupported && world.bossEncounter)
    {
        // Out of medkits, there is nothing to gain from running for good. Each
        // rocket which hits the boss counts, even if the bot dies in the end.
        auto& state = slotStates[slot];
        auto const boss = std::find_if(bot.threats.begin(), bot.threats.end(), [](Threat const& enemy) { return enemy.boss; });
        if (boss != bot.threats.end() && std::abs(state.fledFrom - boss->health) > 100)
        {
            state.fledFrom = boss->health;
            state.fled = 0;
        }
        if (state.plan.fleeing) state.fled += PlanningInterval;
        if (state.fled > int(60 * TickRate))
        {
            state.fled = 0;
            state.standUntil = world.tick + 20 * TickRate;
        }
        bot.standGround = int32_t(state.standUntil - world.tick) > 0;
    }
    if (world.duke && world.coop && bot.unsupported && !bot.bossFight) observeDuel(world, bot, slot);
    if (world.duke && bot.unsupported && !world.bossEncounter) observeHoldout(world, bot, slot);
    if (slotStates[slot].ambushAt && bot.thrown && !bot.windingUp && inOwnBlast(p, p.pos, p.cursectnum)
        && std::any_of(bot.threats.begin(), bot.threats.end(), [](Threat const& t) { return t.visible && !t.shrunk && t.health > 0; }))
    {
        // Someone came around the corner too early. Forget about the bomb and
        // fight instead of standing there with a detonator.
        bot.thrown = bot.inFlight = false;
        slotStates[slot].thrownAt = currentTick - 20 * TickRate;
    }
    if (world.duke && world.coop && bot.unsupported && !bot.bossFight) observeAmbush(world, bot, slot);
    if (world.duke && world.coop && bot.unsupported && !bot.bossFight) observeHover(world, bot, slot);
    if (world.duke && bot.unsupported && bot.grounded && !world.bossEncounter) observeMines(world, bot, slot);
    if (world.duke && world.coop && bot.unsupported && bot.grounded && !world.bossEncounter && !bot.fuse) observeBarricade(world, bot, slot);
    bool const nearMiniboss = bot.unsupported && std::any_of(bot.threats.begin(), bot.threats.end(),
        [](Threat const& enemy) { return (enemy.miniboss || enemy.commander) && enemy.visible; });
    if (world.duke && !bot.shielded && (!world.coop || nearExit || nearMiniboss || (bot.scavengeForBoss && !bot.bossNearby)))
        observeProjectiles(bot, slot);
}

// Will a sprite be in sight after riding the lift for some more ticks? The
// lift itself gets in the way.
bool seenRiding(DukePlayer_t const& p, int i, int ticks)
{
    int const rise = (p.pos.z - p.opos.z) * ticks;
    auto& floor = sector[p.cursectnum].floorz;
    int const before = floor;
    floor += rise;
    bool const seen = visible({ p.pos.x, p.pos.y, p.pos.z + rise }, p.cursectnum, spriteCenter(i), sprite[i].sectnum);
    floor = before;
    return seen;
}

// Is a lift about to take the player out of sight of every tripmine around?
bool ridingOutOfSight(DukePlayer_t const& p, int target)
{
    // The target goes off first, and sets off the others.
    constexpr int Fuse = 8, LastChance = 3;
    int const ride = p.pos.z - p.opos.z;
    if (!ride || !E_SpriteIsValid(target)) return false;
    if (seenRiding(p, target, Fuse)) return false;
    if (!seenRiding(p, target, LastChance)) return true;
    for (int i = headspritestat[STAT_STANDABLE]; i >= 0; i = nextspritestat[i])
        if (i != target && sprite[i].picnum == TRIPBOMB && sprite[i].xrepeat && validSector(sprite[i].sectnum)
            && distance(p.pos, sprite[i].xyz) < g_tripbombRadius && seenRiding(p, i, 2 * Fuse)) return false;
    return true;
}

// Which tripmine near the target stays in sight for longest while riding?
int lastMineInSight(DukePlayer_t const& p, int target)
{
    int const ride = p.pos.z - p.opos.z;
    if (!ride || !E_SpriteIsValid(target)) return target;
    int best = target, longest = -1;
    for (int i = headspritestat[STAT_STANDABLE]; i >= 0; i = nextspritestat[i])
    {
        if (sprite[i].picnum != TRIPBOMB || !sprite[i].xrepeat || !validSector(sprite[i].sectnum)
            || !(sprite[i].cstat & CSTAT_SPRITE_BLOCK_HITSCAN) || distance(sprite[i].xyz, sprite[target].xyz) > g_tripbombRadius) continue;
        int steps = 0;
        for (int n = 1; n <= 80; ++n)
            if (seenRiding(p, i, n - 1)) steps = n;
            else if (steps) break;
        if (steps > longest) longest = steps, best = i;
    }
    return longest > 0 ? best : target;
}

// The floor there, or a bridge made of sprites.
int footing(DukePlayer_t const& p, vec3_t pos, int sectorNum, int width = 32)
{
    auto& body = sprite[p.i];
    auto const cstat = body.cstat;
    body.cstat = 0;
    int32_t ceiling, ceilingHit, floor, floorHit;
    getzrange(&pos, sectorNum, &ceiling, &ceilingHit, &floor, &floorHit, width, CLIPMASK0);
    body.cstat = cstat;
    return floor;
}

int16_t preciseMovement(int32_t position, int32_t target, int32_t velocity, bool hurry);

// Get past the beams of tripmines: under them if they are high enough, over
// them if a jump from here clears all of them, or stop.
void passWires(DukePlayer_t const& p, SlotState& state, input_t& command)
{
    auto const thrust = [&command](double x, double y) {
        double const longest = std::max({ std::abs(x), std::abs(y), .001 });
        command.fvel = int(x / longest * BotRunInput);
        command.svel = int(y / longest * BotRunInput);
    };
    if (state.wireJump >= 0)
    {
        // Turning in the air would lead down onto the beam.
        uint32_t const aloft = currentTick - state.wireJumpAt;
        // Running downhill, the feet may have left the floor too early to
        // push off from it.
        bool const failed = aloft >= 2 && aloft < 6 && !p.jumping_counter;
        if (aloft < 2 || (!p.on_ground && !failed && aloft < 40))
        {
            if (aloft < 2) command.bits |= BIT(SK_JUMP);
            command.bits &= ~BIT(SK_CROUCH);
            thrust(sintable[(state.wireJump + 512) & 2047], sintable[state.wireJump]);
            return;
        }
        state.wireJump = -1;
    }
    if (p.jetpack_on || sector[p.cursectnum].lotag == ST_2_UNDERWATER)
    {
        state.runUp = -1;
        return;
    }
    double const body = (tilesiz[APLAYER].y * sprite[p.i].yrepeat << 2) / 256.;
    // Stay down until the whole body is out from under a beam.
    for (int i = headspritestat[STAT_STANDABLE]; i >= 0; i = nextspritestat[i])
    {
        vec3_t from, to;
        if (sprite[i].picnum != TRIPBOMB || !sprite[i].xrepeat || actor[i].t_data[2] > 0 || !validSector(sprite[i].sectnum)
            || distance(p.pos, sprite[i].xyz) > 8000. || !traceBeam(i, from, to) || wireDistance({ from, to, -1 }, p.pos.x, p.pos.y) > 290.) continue;
        int const under = footing(p, p.pos, p.cursectnum) - from.z;
        if (under < CrawlUnder || under / 256. >= body + 1. || p.pos.z < from.z + (4 << 8)) continue;
        command.bits &= ~BIT(SK_JUMP);
        command.bits |= BIT(SK_CROUCH);
        return;
    }
    if (state.runUp >= 0)
    {
        // Step back first, then run at the beam. The jump follows below.
        if (!state.running && (distance(p.pos, state.runUpFrom) < 70. || currentTick - state.runUpAt > TickRate))
        {
            state.running = true;
            state.runUpAt = currentTick;
        }
        if (!state.running)
        {
            command.bits &= ~BIT(SK_JUMP);
            command.fvel = preciseMovement(p.pos.x, state.runUpFrom.x, p.vel.x, false) + p.fric.x;
            command.svel = preciseMovement(p.pos.y, state.runUpFrom.y, p.vel.y, false) + p.fric.y;
            return;
        }
        if (currentTick - state.runUpAt > TickRate) state.runUp = -1;
        else thrust(sintable[(state.runUp + 512) & 2047], sintable[state.runUp]);
    }
    double dx = double(p.pos.x) - p.opos.x, dy = double(p.pos.y) - p.opos.y, speed = std::hypot(dx, dy);
    double const running = speed;
    if (speed < 60.)
    {
        dx = command.fvel, dy = command.svel, speed = std::hypot(dx, dy);
        if (speed < BotRunInput / 4) return;
    }
    dx /= speed;
    dy /= speed;
    struct Crossing { double from, to, height; };
    std::vector<Crossing> crossings;
    for (int status : { STAT_ACTOR, STAT_ZOMBIEACTOR, STAT_STANDABLE })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            vec3_t from, to;
            if (s.picnum != TRIPBOMB || !s.xrepeat || actor[i].t_data[2] > 0 || !validSector(s.sectnum)
                || distance(p.pos, s.xyz) > 9000. || !traceBeam(i, from, to)) continue;
            double const ux = double(to.x) - from.x, uy = double(to.y) - from.y, length = std::hypot(ux, uy);
            if (length < 1.) continue;
            double const across = (dx * uy - dy * ux) / length; // How squarely does the bot cross it?
            if (std::abs(across) < .1) continue;
            double const x = double(from.x) - p.pos.x, y = double(from.y) - p.pos.y;
            double const at = (x * uy - y * ux) / (across * length), along = (x * dy - y * dx) / (across * length) * length;
            // The body is a square which does not turn.
            double const reach = (std::abs(ux) + std::abs(uy)) / length * 164. / std::abs(across);
            if (at + reach < 0. || at - reach < -8. || at - reach > 3200. || along < -200. || along > length + 200.) continue;
            vec3_t const spot{ int(p.pos.x + dx * at), int(p.pos.y + dy * at), p.pos.z };
            int16_t sect = p.cursectnum;
            updatesector(spot.x, spot.y, &sect);
            // A beam may run right along the border of two sectors, where a
            // line of sight ends undecided. Look at both sides of it.
            auto const seen = [&](double offset) {
                vec3_t const beside{ int(p.pos.x + dx * (at + offset)), int(p.pos.y + dy * (at + offset)), p.pos.z };
                int16_t side = p.cursectnum;
                updatesector(beside.x, beside.y, &side);
                return visible(p.pos, p.cursectnum, beside, side);
            };
            if (!validSector(sect) || (!seen(-16.) && !seen(16.) && !visible(p.pos, p.cursectnum, from, s.sectnum))) continue;
            double const height = (double(footing(p, spot, sect)) - from.z) / 256.;
            if (height < 0.) continue;
            crossings.push_back({ at - reach, at + reach, height });
        }
    if (crossings.empty()) return;
    double nearest = Unreachable, lowest = Unreachable;
    bool overhead = false;
    for (auto const& crossing : crossings)
    {
        overhead |= crossing.height >= body && crossing.from < 700.;
        if (crossing.height < body) nearest = std::min(nearest, crossing.from);
    }
    // Stay down below a beam which a walking player does not touch.
    if (nearest == Unreachable)
    {
        if (overhead && state.plan.jumpTo < 0) command.bits &= ~BIT(SK_JUMP);
        return;
    }
    auto const& goal = state.plan.approach;
    if (state.plan.portal < 0 && state.plan.targetId < 0 && (goal.x || goal.y) && p.on_ground && nearest > 3. * running)
    {
        // The bot wants to stop before it gets there. Don't jump past the goal.
        double const x = double(goal.x) - p.pos.x, y = double(goal.y) - p.pos.y;
        double const ahead = x * dx + y * dy;
        if (ahead < nearest - 40. && ahead > -1500. && std::abs(x * dy - y * dx) < 600.)
        {
            command.bits &= ~BIT(SK_JUMP);
            command.fvel = preciseMovement(p.pos.x, goal.x, p.vel.x, false) + p.fric.x;
            command.svel = preciseMovement(p.pos.y, goal.y, p.vel.y, false) + p.fric.y;
            return;
        }
    }
    for (auto const& crossing : crossings)
        if (crossing.from < nearest + 700.) lowest = std::min(lowest, crossing.height);

    double const headroom = (double(p.truefz) - p.truecz) / 256. - 45.;
    // Would a jump clear them all? A higher beam may be in the way of it.
    auto const clears = [&](double wait, double back = 0.) {
        double pos = wait * std::max(running, 60.) - back, pace = back > 0. ? 20. : std::max(running, 20.), feet = 0., rise = 0.;
        // Both axes have the full thrust, so it is faster diagonally.
        double const keep = p.runspeed / 65536., push = BotRunInput * (64. * TICSPERFRAME) / 16384. / std::max(std::abs(dx), std::abs(dy));
        vec3_t at{ int(p.pos.x + dx * pos), int(p.pos.y + dy * pos), p.pos.z };
        int16_t in = p.cursectnum;
        updatesector(at.x, at.y, &in);
        auto& self = sprite[p.i];
        auto const cstat = self.cstat;
        int counter = 1;
        for (int tick = 0; tick < 40; ++tick)
        {
            if (counter > 0 && counter < 1024 + 256)
            {
                rise += sintable[(2048 - 128 + counter) & 2047] / 12;
                counter += 180;
            }
            else if (counter > 0) counter = 0, rise = 0.;
            rise -= 176.;
            feet += rise / 256.;
            if (feet < 0.) feet = 0., rise = std::max(rise, 0.); // Still pushing off.
            if (feet > headroom) feet = headroom, rise = 0., counter = 0;
            double const last = pos;
            pace = (pace + push) * keep;
            if (validSector(in))
            {
                // A wall may be in the way.
                at.z = p.pos.z - int(feet * 256.);
                self.cstat = 0;
                clipmove(&at, &in, int32_t(dx * pace * 16384.), int32_t(dy * pace * 16384.), 164, 4 << 8, 4 << 8, CLIPMASK0);
                self.cstat = cstat;
                double const reached = (double(at.x) - p.pos.x) * dx + (double(at.y) - p.pos.y) * dy;
                pace = std::max(reached - pos, 0.);
            }
            pos += pace;
            for (auto const& crossing : crossings)
                if (pos > crossing.from - 40. && last < crossing.to + 40. && crossing.height > feet - 4. && crossing.height < feet + body + 2.) return false;
            if (tick > 4 && feet <= 0.) break;
        }
        return std::any_of(crossings.begin(), crossings.end(), [&](Crossing const& crossing) { return crossing.height < body && pos > crossing.to; });
    };
    // The feet leave the floor by themselves where it drops too fast.
    bool const downhill = [&] {
        vec3_t const next{ int(p.pos.x + dx * running), int(p.pos.y + dy * running), p.pos.z };
        int16_t sect = p.cursectnum;
        updatesector(next.x, next.y, &sect);
        return validSector(sect) && footing(p, next, sect) - footing(p, p.pos, p.cursectnum) > (2 << 8);
    }();
    if (p.on_ground && !p.jumping_counter && !downhill && clears(0.))
    {
        // Leave some room for a slow start.
        if (nearest < 450. || !clears(2.))
        {
            command.bits |= BIT(SK_JUMP);
            command.bits &= ~BIT(SK_CROUCH);
            state.wireJump = int16_t(direction({ 0, 0, 0 }, { int(dx * 16384), int(dy * 16384), 0 }));
            state.wireJumpAt = currentTick;
            state.runUp = -1;
            thrust(dx, dy);
        }
        return;
    }
    bool const under = lowest * 256. >= CrawlUnder;
    if (nearest > running * (under || downhill ? 5. : 3.) + 120.) return;
    command.bits &= ~BIT(SK_JUMP);
    if (under)
    {
        command.bits |= BIT(SK_CROUCH);
        // Getting down takes a while, don't slide into the beam before.
        double const top = (double(footing(p, p.pos, p.cursectnum)) - p.pos.z) / 256. - 40. + body;
        if (top < lowest - .5 || nearest > running * 4.5 + 40.) return;
    }
    command.fvel = clamp(-p.vel.x / (64 * TICSPERFRAME), -BotRunInput, BotRunInput);
    command.svel = clamp(-p.vel.y / (64 * TICSPERFRAME), -BotRunInput, BotRunInput);
    if (under || state.runUp >= 0 || running > 40. || !p.on_ground) return;
    // From too close, no jump is high enough in time.
    for (int back = 100; back <= 1300; back += 50)
    {
        if (!clears(0., back)) continue;
        // Get up to speed, too.
        for (int extra : { 100, 0 })
        {
            vec3_t spot{ int(p.pos.x - dx * (back + extra)), int(p.pos.y - dy * (back + extra)), p.pos.z };
            int16_t sect = -1;
            if (!walkTo(p, p.pos, p.cursectnum, spot, sect)) continue;
            state.runUp = direction({ 0, 0, 0 }, { int(dx * 16384), int(dy * 16384), 0 });
            state.runUpFrom = spot;
            state.runUpAt = currentTick;
            state.running = false;
            return;
        }
    }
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
                || (hitWall >= 0 && DUKE && rules::coop() && validSector(doorSector) && wall[hitWall].nextsector == doorSector
                    && (sector[doorSector].lotag & 0x80ff) == ST_23_SWINGING_DOOR
                    && wall[hitWall].lotag > 0 && CheckDoorTile(wall[hitWall].picnum))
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

// A swimmer who breaks the surface at full speed keeps it, and can leap out
// of a pool too deep to climb from. A stroke which ends against the ceiling
// loses all speed. Rest for a moment on the way up to avoid that.
bool pauseStroke(DukePlayer_t const& p)
{
    constexpr int TopSpeed = 256 * 6;
    if (p.pos.z - p.truecz > 12 * TopSpeed) return false;
    for (int pause = 0; pause <= 8; ++pause)
    {
        int z = p.pos.z, speed = p.vel.z;
        for (int tick = 0; tick < 40; ++tick)
        {
            speed = tick < pause ? std::min(0, speed + 256) : std::max(std::min(-348, speed - 348), -TopSpeed);
            z += speed;
            if (z >= p.truecz + (6 << 8)) continue;
            if (z >= p.truecz + ZOFFSET6 && speed == -TopSpeed) return pause > 0;
            break;
        }
    }
    return false;
}

// A flying enemy can carry the bot up a shaft and hold it there.
int enemyUnderfoot(DukePlayer_t const& p)
{
    if (!DUKE || !rules::coop() || !p.on_ground || p.jetpack_on) return -1;
    vec3_t pos = p.pos;
    int32_t ceiling, ceilingHit, floor, floorHit;
    getzrange(&pos, p.cursectnum, &ceiling, &ceilingHit, &floor, &floorHit, 163, CLIPMASK0);
    if ((floorHit & 0xc000) != 0xc000) return -1;
    int const i = floorHit & 0x3fff;
    // Troopers which play dead have no health left but still bear the bot.
    return A_CheckEnemySprite(&sprite[i]) ? i : -1;
}

// In player duels and direct boss fights, delay firing while dropping
// over a lip. The muzzle may be below it by the time a rocket launches.
bool delayExplosiveShot(DukePlayer_t const& player, Plan const& plan, int splash)
{
    return DUKE && splash && (plan.directAim || sprite[plan.targetId].picnum == APLAYER)
        && int64_t(player.pos.z) - player.opos.z >= (2 << 8);
}

// A door which is about to shut leaves a gap to look through for a while, but
// not for a rocket.
bool doorClosingAhead(DukePlayer_t const& player, int look, double reach)
{
    if (!DUKE || !rules::coop()) return false;
    vec3_t pos = player.pos;
    int16_t sectorNum = player.cursectnum;
    for (int at = 64; at <= reach; at += 64)
    {
        pos.x = player.pos.x + mulscale14(at, sintable[(look + 512) & 2047]);
        pos.y = player.pos.y + mulscale14(at, sintable[look & 2047]);
        updatesector(pos.x, pos.y, &sectorNum);
        if (!validSector(sectorNum)) return false;
        auto const& door = sector[sectorNum];
        int const ceiling = GetAnimationGoal(&door.ceilingz), floor = GetAnimationGoal(&door.floorz);
        int const top = ceiling >= 0 ? g_animateGoal[ceiling] : door.ceilingz, bottom = floor >= 0 ? g_animateGoal[floor] : door.floorz;
        if ((ceiling >= 0 || floor >= 0) && bottom - top < (32 << 8)) return true;
    }
    return false;
}

bool rocketClearance(DukePlayer_t const& player, vec3_t const& aim, int look, int radius)
{
    if (!radius) return true;
    if (doorClosingAhead(player, look, radius + 850.)) return false;
    double const range = distance(player.pos, aim);
    double const safeRange = radius + 850.;
    if (range <= safeRange) return false;

    vec3_t muzzle = player.pos;
    muzzle.x += sintable[(look + 348 + 512) & 2047] / 448;
    muzzle.y += sintable[(look + 348) & 2047] / 448;
    muzzle.z += player.pyoff + (3 << 8);
    auto const clear = [&](vec3_t const& from, int sectorNum) {
        hitdata_t hit{};
        hitscan(&from, sectorNum, sintable[(look + 512) & 2047], sintable[look],
                int32_t((double(aim.z) - muzzle.z) * 16384. / range), &hit, CLIPMASK1);
        return hit.sect < 0 || distance(player.pos, { hit.x, hit.y, hit.z }) > safeRange;
    };
    if (!clear(muzzle, player.cursectnum)) return false;
    if (!DUKE || !rules::coop()) return true;
    // The rocket has some width, and it leaves a few ticks after pulling the
    // trigger. By then a running player may stand next to a door frame.
    constexpr int LaunchDelay = 4, Margin = 96;
    for (int ticks : { 0, LaunchDelay })
        for (int side : { -1, 1 })
        {
            vec3_t from = muzzle;
            from.x += (player.pos.x - player.opos.x) * ticks + side * mulscale14(Margin, sintable[(look + 1024) & 2047]);
            from.y += (player.pos.y - player.opos.y) * ticks + side * mulscale14(Margin, sintable[(look + 512) & 2047]);
            int16_t sectorNum = player.cursectnum;
            updatesector(from.x, from.y, &sectorNum);
            if (sectorNum >= 0 && !clear(from, sectorNum)) return false;
        }
    return true;
}

// Follow the rocket the way it would fly from the current aim, which can be
// a little off the ideal line. A door frame, a step or a railing sets it off.
bool launchClear(DukePlayer_t const& player, int radius, double reach = Unreachable)
{
    if (!radius) return true;
    constexpr int LaunchDelay = 4, Margin = 96, Headroom = 6 << 8, RocketSpeed = 644;
    // A wall which has to go only needs an open line of fire.
    double const safeRange = std::min(radius + 850., reach);
    int const look = fix16_to_int(player.q16ang) & 2047;
    if (doorClosingAhead(player, look, safeRange)) return false;
    int const climb = -(fix16_to_int(player.q16horiz) + fix16_to_int(player.q16horizoff) - 100) * 81;
    for (int ticks : { 0, LaunchDelay })
        for (auto const& offset : { std::pair<int, int>{ -Margin, 0 }, { 0, 0 }, { Margin, 0 }, { 0, -Headroom }, { 0, Headroom } })
        {
            int const side = offset.first, height = offset.second;
            vec3_t from = player.pos;
            from.x += sintable[(look + 348 + 512) & 2047] / 448 + (player.pos.x - player.opos.x) * ticks + mulscale14(side, sintable[(look + 1024) & 2047]);
            from.y += sintable[(look + 348) & 2047] / 448 + (player.pos.y - player.opos.y) * ticks + mulscale14(side, sintable[(look + 512) & 2047]);
            from.z += height + player.pyoff + (3 << 8) + (player.on_ground ? 0 : (player.pos.z - player.opos.z) * ticks);
            int16_t sectorNum = player.cursectnum;
            updatesector(from.x, from.y, &sectorNum);
            if (sectorNum < 0) continue;
            hitdata_t hit{};
            hitscan(&from, sectorNum, sintable[(look + 512) & 2047], sintable[look], climb * (16384 / RocketSpeed), &hit, CLIPMASK1);
            if (hit.sect >= 0 && distance(player.pos, { hit.x, hit.y, hit.z }) <= safeRange) return false;
        }
    return true;
}

// Could someone walk into the rocket right after its launch?
bool enemyAhead(DukePlayer_t const& player, int look, double range)
{
    for (int i = headspritestat[STAT_ACTOR]; i >= 0; i = nextspritestat[i])
    {
        auto const& s = sprite[i];
        if (s.extra <= 0 || !(s.cstat & CSTAT_SPRITE_BLOCK) || !A_CheckEnemySprite(&s)
            || std::abs(int64_t(s.z) - player.pos.z) > (90 << 8)) continue;
        double const x = double(s.x) - player.pos.x, y = double(s.y) - player.pos.y;
        double const along = (x * sintable[(look + 512) & 2047] + y * sintable[look & 2047]) / 16384.;
        double const aside = std::abs(x * sintable[look & 2047] - y * sintable[(look + 512) & 2047]) / 16384.;
        // The rocket bursts as soon as it touches the body, and the larger
        // the enemy, the farther it lunges in a single step.
        double const bulk = s.clipdist << 2;
        if (along > 0. && along < range + 2. * bulk && aside < std::max(500., bulk + 200.)) return true;
    }
    return false;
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

int16_t preciseMovement(int32_t position, int32_t target, int32_t velocity, bool hurry)
{
    // Duke's world-space velocity has 14 fractional bits. Brake proportionally
    // to the remaining distance so the bot can settle on the destination.
    double const maxSpeed = hurry ? 46. : 36.;
    double const limit = hurry ? 2048. : 1600.;
    double const wantedSpeed = clamp((double(target) - position) / 3., -maxSpeed, maxSpeed);
    return int16_t(clamp(wantedSpeed * 92. - (velocity / 16384.) * 64., -limit, limit));
}

// Run all the way and brake just in time. From full speed the bot stops within
// a little more than its own width.
void runTo(DukePlayer_t const& p, vec3_t const& target, double passingSpeed, input_t& command)
{
    constexpr double Fastest = 170., Braking = .5;
    double const x = double(target.x) - p.pos.x, y = double(target.y) - p.pos.y, range = std::hypot(x, y);
    double const wanted = range < 1. ? 0. : std::min({ Fastest, std::max(passingSpeed, range * Braking), range }) / range;
    double const keep = std::max(.5, p.runspeed / 65536.);
    double fvel = 64. * (x * wanted / keep - p.vel.x / 16384.), svel = 64. * (y * wanted / keep - p.vel.y / 16384.);
    double const excess = std::max({ 1., std::abs(fvel) / BotRunInput, std::abs(svel) / BotRunInput });
    command.fvel = int(fvel / excess) + p.fric.x;
    command.svel = int(svel / excess) + p.fric.y;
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

// Run below a stamping ceiling only while it stays up long enough, and never
// linger there. Its movement repeats exactly, so simulate the run.
void timePistons(DukePlayer_t const& p, input_t& command)
{
    constexpr int Ticks = 24, BrakingTicks = 6;
    struct Run { bool safe; int entered, left; };
    auto const pistonAt = [](int sect) {
        for (auto const& piston : pistons)
            if (piston.first == sect && E_SpriteIsValid(piston.second)) return piston.second;
        return -1;
    };
    auto const gap = [](int effector, int ticks) {
        auto const& sec = sector[sprite[effector].sectnum];
        int const raised = actor[effector].t_data[3], speed = sprite[effector].yvel << 4;
        int ceiling = sec.ceilingz;
        bool falling = sprite[effector].shade != 0;
        for (int i = 0; i < ticks; ++i)
        {
            if (sec.floorz <= ceiling) falling = false;
            else if (ceiling <= raised) falling = true;
            ceiling = falling ? std::min(ceiling + speed, sec.floorz) : std::max(ceiling - speed, raised);
        }
        return sec.floorz - ceiling;
    };
    auto const simulate = [&](int fvel, int svel) {
        Run run{ true, Ticks, Ticks };
        double x = p.pos.x, y = p.pos.y;
        int64_t vx = p.vel.x, vy = p.vel.y;
        int16_t sect = p.cursectnum;
        bool under = pistonAt(sect) >= 0;
        if (under) run.entered = 0;
        for (int t = 1; t <= Ticks; ++t)
        {
            vx = ((vx + int64_t(fvel) * (64 * TICSPERFRAME)) * p.runspeed) >> 16;
            vy = ((vy + int64_t(svel) * (64 * TICSPERFRAME)) * p.runspeed) >> 16;
            double const nx = x + double(vx) / 16384., ny = y + double(vy) / 16384.;
            int16_t next = sect;
            updatesector(int(nx), int(ny), &next);
            if (validSector(next)) sect = next, x = nx, y = ny;
            else vx = vy = 0;
            int below = pistonAt(sect);
            if (below < 0)
            {
                if (under) { run.left = t; return run; }
                // The body touches the opening first.
                double const speed = std::hypot(double(vx), double(vy));
                int16_t front = sect;
                if (speed > 0.) updatesector(int(x + vx / speed * 164.), int(y + vy / speed * 164.), &front);
                if (validSector(front)) below = pistonAt(front);
            }
            else under = true;
            if (below < 0) continue;
            run.entered = std::min(run.entered, t);
            if (gap(below, t) < PistonGap)
            {
                run.safe = false;
                return run;
            }
        }
        run.safe = !under;
        return run;
    };
    Run const planned = simulate(command.fvel, command.svel);
    if (pistonAt(p.cursectnum) < 0)
    {
        if (planned.safe || planned.entered > BrakingTicks) return;
        command.fvel = clamp(-p.vel.x / (64 * TICSPERFRAME), -BotRunInput, BotRunInput);
        command.svel = clamp(-p.vel.y / (64 * TICSPERFRAME), -BotRunInput, BotRunInput);
        return;
    }
    if (planned.safe) return;
    int soonest = Ticks + 1;
    for (int n = 0; n < 32; ++n)
    {
        int const angle = n * 64, fvel = mulscale14(BotRunInput, sintable[(angle + 512) & 2047]), svel = mulscale14(BotRunInput, sintable[angle]);
        Run const way = simulate(fvel, svel);
        if (!way.safe || way.left >= soonest) continue;
        soonest = way.left;
        command.fvel = fvel + p.fric.x;
        command.svel = svel + p.fric.y;
    }
}

// Wedged into a gap too narrow for the player, would a hop over the low
// counter or step beside it get any further?
bool hopFree(DukePlayer_t const& p, input_t const& command)
{
    double const speed = std::hypot(double(command.fvel), command.svel);
    if (!p.on_ground || p.jetpack_on || speed < BotRunInput / 2 || !validSector(p.cursectnum)) return false;
    auto const reach = [&](int height, vec3_t& pos, int16_t& end) {
        pos = p.pos;
        pos.z -= height;
        end = p.cursectnum;
        clipmove(&pos, &end, int32_t(command.fvel * 500. / speed) << 14, int32_t(command.svel * 500. / speed) << 14,
                 164, 4 << 8, p.autostep, CLIPMASK0);
        return validSector(end) ? distance(pos, p.pos) : 0.;
    };
    vec3_t walked, hopped;
    int16_t near, beyond;
    double const plain = reach(0, walked, near);
    if (reach(24 << 8, hopped, beyond) < plain + 200.) return false;
    return size_t(beyond) < hazardRegions.size() && hazardRegions[beyond] != HazardRegion::Inside
        && int64_t(getflorzofslope(beyond, hopped.x, hopped.y)) - p.truefz < LongDrop;
}

// The leaf of a swinging door crushes anyone it catches against a wall. Step
// out of its way in time.
void dodgeSwingingDoor(DukePlayer_t const& p, input_t& command)
{
    constexpr double Body = 190.;
    if (p.jetpack_on || !validSector(p.cursectnum)) return;
    struct Leaf { int sectorNum, turn, ticks; vec2_t pivot; double clearance; std::vector<std::pair<double, double>> path; };
    std::vector<Leaf> leaves;
    int Ticks = 0;
    for (int i = headspritestat[STAT_EFFECTOR]; i >= 0; i = nextspritestat[i])
    {
        auto const& s = sprite[i];
        if (s.lotag != SE_11_SWINGING_DOOR || !actor[i].t_data[4] || !validSector(s.sectnum)) continue;
        auto const& sec = sector[s.sectnum];
        double reach = 0.;
        for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
            reach = std::max(reach, std::hypot(double(wall[w].x) - s.x, double(wall[w].y) - s.y));
        if (std::hypot(double(p.pos.x) - s.x, double(p.pos.y) - s.y) < reach + 500.)
        {
            int const turn = (s.yvel >> 3) * actor[i].t_data[3];
            if (!turn) continue;
            // It stops after a quarter turn.
            int const left = turn > 0 ? 512 - actor[i].t_data[4] : 511 + actor[i].t_data[4];
            leaves.push_back({ s.sectnum, turn, clamp(left / std::abs(turn) + 1, 1, 60), s.xy, Body, {} });
            Ticks = std::max(Ticks, leaves.back().ticks);
        }
    }
    // The same goes for a ring which turns to open another way through.
    int const standing = footing(p, p.pos, p.cursectnum);
    for (int i = headspritestat[STAT_EFFECTOR]; i >= 0; i = nextspritestat[i])
    {
        auto const& s = sprite[i];
        if (s.lotag != SE_0_ROTATING_SECTOR || !validSector(s.sectnum) || sector[s.sectnum].lotag != ST_30_ROTATE_RISE_BRIDGE
            || !E_SpriteIsValid(s.owner) || (s.extra != 1 && s.extra != 3)) continue;
        auto const& sec = sector[s.sectnum];
        int const left = s.extra == 1 ? 256 - actor[i].tempang : actor[i].tempang;
        int const turn = (sec.extra >> 5) * ((s.extra == 1) == (s.clipdist != 0) ? 1 : -1);
        int const floor = s.extra == 1 ? s.z : actor[i].t_data[3]; // Where it comes to rest.
        if (left <= 0 || !turn || standing - std::min<int>(floor, sec.floorz) <= p.autostep) continue;
        auto const& pivot = sprite[s.owner];
        double reach = 0.;
        for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
            reach = std::max(reach, std::hypot(double(wall[w].x) - pivot.x, double(wall[w].y) - pivot.y));
        if (std::hypot(double(p.pos.x) - pivot.x, double(p.pos.y) - pivot.y) > reach + 500.) continue;
        leaves.push_back({ s.sectnum, turn, clamp(left / 4 + 1, 1, 64), pivot.xy, Body, {} });
        Ticks = std::max(Ticks, leaves.back().ticks);
    }
    bool const blocks = [&] {
        // And for a solid block on its way between two stops.
        size_t const before = leaves.size();
        for (int i = headspritestat[STAT_EFFECTOR]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            if (s.lotag != SE_30_TWO_WAY_TRAIN || !validSector(s.sectnum) || !E_SpriteIsValid(s.owner) || !solidTrain(s.sectnum, PHEIGHT + (4 << 8))
                || (actor[i].t_data[4] != 1 && actor[i].t_data[4] != 2) || distance(p.pos, s.xyz) > 9000.) continue;
            TrainRun run{ double(s.x), double(s.y), std::abs(double(s.xvel)), actor[i].t_data[4] == 2, sprite[s.owner].xyz, s.xyz };
            Leaf leaf{ s.sectnum, 0, 45, s.xy, Body, { { 0., 0. } } };
            for (int t = 0; t < leaf.ticks; ++t)
            {
                if (!run.trips) run.advance();
                leaf.path.push_back({ run.x - s.x, run.y - s.y });
            }
            Ticks = std::max(Ticks, leaf.ticks);
            leaves.push_back(std::move(leaf));
        }
        return leaves.size() > before;
    }();
    if (leaves.empty()) return;
    auto const gap = [](Leaf const& leaf, vec3_t const& pos, int t) {
        // Turn the player back instead of the leaf forward.
        int const back = normalizeAngle(-leaf.turn * std::min(t, leaf.ticks));
        double const c = sintable[(back + 512) & 2047] / 16384., d = sintable[back & 2047] / 16384.;
        double u = double(pos.x) - leaf.pivot.x, v = double(pos.y) - leaf.pivot.y;
        if (!leaf.path.empty())
        {
            auto const& moved = leaf.path[std::min(t, leaf.ticks)];
            u -= moved.first, v -= moved.second;
        }
        double const x = leaf.pivot.x + u * c - v * d, y = leaf.pivot.y + v * c + u * d;
        if (inside(int(x), int(y), leaf.sectorNum) == 1) return 0.;
        auto const& sec = sector[leaf.sectorNum];
        double least = 1e9;
        for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
        {
            auto const& a = wall[w].xy;
            auto const& b = wall[wall[w].point2].xy;
            least = std::min(least, segmentDistance({ a.x, a.y, 0 }, { b.x, b.y, 0 }, x, y));
        }
        return least;
    };
    // Brushing against a leaf is fine as long as it comes no closer.
    for (auto& leaf : leaves) leaf.clearance = std::min(Body, gap(leaf, p.pos, 0) - 8.);
    // How long until a leaf touches the player?
    auto const contact = [&](int fvel, int svel) {
        vec3_t pos = p.pos;
        int16_t sectorNum = p.cursectnum;
        int64_t vx = p.vel.x, vy = p.vel.y;
        for (int t = 1; t <= Ticks; ++t)
        {
            vx = ((vx + int64_t(fvel) * (64 * TICSPERFRAME)) * p.runspeed) >> 16;
            vy = ((vy + int64_t(svel) * (64 * TICSPERFRAME)) * p.runspeed) >> 16;
            clipmove(&pos, &sectorNum, int32_t(vx), int32_t(vy), 164, 4 << 8, p.autostep, CLIPMASK0);
            if (!validSector(sectorNum)) return t;
            if (std::any_of(leaves.begin(), leaves.end(), [&](Leaf const& leaf) { return gap(leaf, pos, t) < leaf.clearance; })) return t;
        }
        return Ticks + 1;
    };
    int const planned = contact(command.fvel, command.svel);
    // There is time to follow the plan as long as a block is not close.
    if (planned > (blocks ? 18 : Ticks)) return;
    int const wanted = getangle(command.fvel, command.svel);
    double best = planned;
    for (int n = 0; n <= 16; ++n)
    {
        int const angle = n * 128;
        int const fvel = n < 16 ? mulscale14(BotRunInput, sintable[(angle + 512) & 2047]) : 0, svel = n < 16 ? mulscale14(BotRunInput, sintable[angle]) : 0;
        double const score = contact(fvel, svel) + (n < 16 ? .5 - std::abs(angleDifference(wanted, angle)) / 2048. : 0.);
        if (score <= best) continue;
        best = score;
        command.fvel = fvel + p.fric.x;
        command.svel = svel + p.fric.y;
    }
}

// Returns whether a deadly fall lies ahead.
bool brakeAtHazard(DukePlayer_t const& p, input_t& command, int pool, int jetpackLanding)
{
    int const sect = p.cursectnum;
    if (static_cast<size_t>(sect) >= hazardRegions.size()) return false;
    // A long fall kills as surely as lava does. Mind the edge during a hop, too.
    // On a bridge of planks or in the air above it, the floor of the sector is that of the pit.
    int const support = DUKE && rules::coop() && !p.jetpack_on ? std::min(p.truefz, footing(p, p.pos, p.cursectnum, 163)) : p.truefz;
    bool const height = DUKE && rules::coop() && !p.jetpack_on
        && (p.on_ground || int64_t(support) - p.pos.z - PHEIGHT < 3 * LongDrop); // Railings make a good springboard.
    if (hazardRegions[sect] != HazardRegion::Adjacent && !height) return false;

    auto const forecast = [&p](int32_t velocity, int16_t movement) {
        constexpr int64_t LookAheadLimit = 768 << 14;
        int64_t const next = ((int64_t(velocity) + int64_t(movement) * (64 * TICSPERFRAME)) * p.runspeed) >> 16;
        return int32_t(clamp(next * 3, -LookAheadLimit, LookAheadLimit));
    };
    vec3_t pos = p.pos;
    int16_t end = p.cursectnum;
    int const step = sector[sect].lotag == ST_1_ABOVE_WATER || p.spritebridge ? p.autostep_sbw : p.autostep;
    clipmove(&pos, &end, forecast(p.vel.x, command.fvel), forecast(p.vel.y, command.svel), 164, 4 << 8, step, CLIPMASK0);
    if (static_cast<size_t>(end) >= hazardRegions.size()) return false;
    // The bot can already be leaning out over the drop.
    int const ledge = height ? ledgeUnderfoot(p) : sect;
    auto const stand = ledge == sect || !validSector(ledge) ? support : getflorzofslope(ledge, p.pos.x, p.pos.y);
    auto const drop = int64_t(getflorzofslope(end, pos.x, pos.y)) - stand;
    bool fatal = height && drop > LongDrop && sector[end].lotag != ST_1_ABOVE_WATER
        && !warpShafts[end] && fallDamage(int(drop)) * (sector[end].floorstat & 2 ? 3 : 2) / 2 >= sprite[p.i].extra; // A slope hurts twice.
    if (fatal)
    {
        // Planks can carry a walkway across the pit, but the ledge which the
        // bot is about to leave only counts on the way back to it.
        int32_t cz, ch, fz, fh;
        getzrange(&pos, end, &cz, &ch, &fz, &fh, 64, CLIPMASK0);
        if (ledge == sect && fh == 16384 + sect) getzrange(&pos, end, &cz, &ch, &fz, &fh, 4, CLIPMASK0);
        fatal = int64_t(fz) - stand > LongDrop;
    }
    // Once inside the hazard, braking would only prolong the stay.
    bool const entering = hazardRegions[sect] == HazardRegion::Adjacent && hazardRegions[end] == HazardRegion::Inside;
    if (!entering && !fatal) return false;
    bool const landing = end == jetpackLanding && drop <= JetpackDrop;
    if ((end == pool && drop <= LongDrop) || (landing && (!fatal || p.inv_amount[GET_JETPACK] <= 200))) return false;

    command.fvel = clamp(-p.vel.x / (64 * TICSPERFRAME), -BotRunInput, BotRunInput);
    command.svel = clamp(-p.vel.y / (64 * TICSPERFRAME), -BotRunInput, BotRunInput);
    return fatal && (!entering || landing);
}

// The way on from a shaft can start far below its rim. Let go of the rim
// instead of pushing against the wall above the opening.
void letGoOfRim(DukePlayer_t const& p, int portal, input_t& command)
{
    int const pit = p.cursectnum;
    if (!p.on_ground || p.jetpack_on || p.spritebridge || !validSector(pit) || portal < sector[pit].wallptr
        || portal >= sector[pit].wallptr + sector[pit].wallnum || !validSector(wall[portal].nextsector)) return;
    int const rim = footing(p, p.pos, pit, 163);
    int64_t const drop = int64_t(getflorzofslope(pit, p.pos.x, p.pos.y)) - rim;
    if (drop <= LongDrop || getceilzofslope(wall[portal].nextsector, wall[portal].x, wall[portal].y) < rim) return;
    if (sector[pit].lotag != ST_1_ABOVE_WATER && !warpShafts[pit] && fallDamage(int(drop)) >= sprite[p.i].extra / 2) return;
    for (int range = 64; range <= 1024; range += 64)
        for (int angle = 0; angle < 2048; angle += 128)
        {
            vec3_t const spot { p.pos.x + mulscale14(range, sintable[(angle + 512) & 2047]), p.pos.y + mulscale14(range, sintable[angle]), p.pos.z };
            if (!inside_p(spot.x, spot.y, pit) || int64_t(footing(p, spot, pit, 163)) - rim <= LongDrop) continue;
            command.fvel = mulscale14(BotRunInput, sintable[(angle + 512) & 2047]) + p.fric.x;
            command.svel = mulscale14(BotRunInput, sintable[angle]) + p.fric.y;
            return;
        }
}

// The way leads over a deadly drop. With a jetpack, float out and sink down.
void flyDown(DukePlayer_t const& p, SlotState& state, bool edge, input_t& command)
{
    constexpr uint32_t Patience = 12 * TickRate;
    if (!p.jetpack_on)
    {
        if (edge && state.plan.portal >= 0 && !state.plan.climb && p.on_ground && p.inv_amount[GET_JETPACK] > 200
            && sprite[p.i].yrepeat >= 32 && !p.interface_toggle_flag)
        {
            command.bits |= BIT(SK_JETPACK);
            state.flyingAt = currentTick;
            state.flying = state.overDrop = false;
        }
        return;
    }
    // The jetpack takes a moment to start.
    if (!state.flying && currentTick - state.flyingAt < TickRate) state.flying = true;
    if (!state.flying || state.plan.climb) return;
    int const above = footing(p, p.pos, p.cursectnum) - p.pos.z - PHEIGHT;
    state.overDrop |= above > LongDrop;
    if (currentTick - state.flyingAt > Patience ? above < LongDrop : state.overDrop && above < (32 << 8))
    {
        state.flying = false;
        return;
    }
    command.bits &= ~(BIT(SK_JETPACK) | BIT(SK_JUMP));
    if (state.overDrop) command.bits |= BIT(SK_CROUCH);
}

// The eyes of a crouching player are too low to step onto a plank which lies
// level with the floor. Between a low ceiling and the floor, stand up for it.
bool standForPlank(DukePlayer_t const& p, input_t const& command)
{
    double const speed = std::hypot(double(command.fvel), command.svel);
    if (!DUKE || !rules::coop() || !p.on_ground || p.jetpack_on || speed < 1.) return false;
    vec3_t pos = p.pos;
    int32_t ceiling, ceilingHit, floor, floorHit;
    getzrange(&pos, p.cursectnum, &ceiling, &ceilingHit, &floor, &floorHit, 163, CLIPMASK0);
    auto const blocked = [&](int z) {
        vec3_t to{ p.pos.x, p.pos.y, z };
        int16_t end = p.cursectnum;
        int const hit = clipmove(&to, &end, int32_t(command.fvel * 320. / speed) << 14, int32_t(command.svel * 320. / speed) << 14,
                                 164, 4 << 8, p.autostep, CLIPMASK0);
        return (hit & 0xc000) == 0xc000 && (sprite[hit & 0x3fff].cstat & CSTAT_SPRITE_ALIGNMENT) == CSTAT_SPRITE_ALIGNMENT_FLOOR;
    };
    int const crouched = floor - (18 << 8), upright = std::max(floor - PHEIGHT, ceiling + (4 << 8));
    return upright < crouched && blocked(crouched) && !blocked(upright);
}

void retryPortalLater(SlotState& state, int portal, uint32_t tick)
{
    auto& failures = state.failedPortals;
    auto entry = std::find_if(failures.begin(), failures.end(), [portal](Failure const& f) { return f.id == portal; });
    if (entry == failures.end())
    {
        entry = std::min_element(failures.begin(), failures.end(),
            [](Failure const& a, Failure const& b) { return int32_t(a.until - b.until) < 0; });
        *entry = { portal, tick, 0 };
    }
    // A long detour (e.g. up a staircase) can outlast the normal cooldown.
    // Give it time to finish before routing back to the same blocked door.
    constexpr int RetryLimit = 6;
    state.consecutiveFailures = portal == state.lastFailure ? std::min(state.consecutiveFailures + 1, RetryLimit) : 0;
    state.lastFailure = portal;
    bool const loop = DUKE && rules::coop() && state.consecutiveFailures == RetryLimit;
    // Two blocked ways can alternate forever. Back off from each of them.
    int const patience = DUKE && rules::coop() ? std::min(entry->count, 4) : 0;
    entry->until = tick + (std::max(loop ? 3 : 1, 1 << patience)) * NavigationRetryDelay;
    ++entry->count;
}

void setAside(std::vector<Failure>& failures, int id, uint32_t tick, uint32_t delay)
{
    auto entry = std::find_if(failures.begin(), failures.end(), [id](Failure const& f) { return f.id == id; });
    if (entry == failures.end()) entry = failures.insert(failures.end(), Failure{ id });
    entry->until = tick + (delay << std::min(entry->count, 3));
    ++entry->count;
}

// Bobbing in water or sliding along a wall can look like progress. Limit the
// total time spent on a way out of the current room without ever taking it.
void limitAttempts(SlotState& state, int sect, uint32_t tick)
{
    auto const& plan = state.plan;
    if (plan.portal < 0 || plan.portal >= numwalls || plan.waitingForTransport || plan.targetId >= 0) return;
    int const next = wall[plan.portal].nextsector;
    if (!validSector(next)) return;
    auto entry = std::find_if(state.attempts.begin(), state.attempts.end(), [next](auto const& a) { return a.first == next; });
    if (entry == state.attempts.end()) entry = state.attempts.insert(state.attempts.end(), { next, 0 });
    constexpr uint32_t Limit = 12 * TickRate;
    if (++entry->second < Limit) return;
    entry->second = 0;
    int slots = MaxFailedPortals - 2;
    for (int w = sector[sect].wallptr, end = w + sector[sect].wallnum; w < end && slots; ++w)
        if (wall[w].nextsector == next && w != plan.portal)
        {
            retryPortalLater(state, w, tick);
            --slots;
        }
    retryPortalLater(state, plan.portal, tick);
}

// Every way round to an item in a slot too narrow for the player looks like
// progress. Give up on it for a while after circling it for too long.
void limitPickupAttempts(SlotState& state, vec3_t const& pos, uint32_t tick)
{
    // The same goes for a target which can't be hit from anywhere nearby.
    bool const target = state.plan.pickupSprite < 0 && state.plan.demolitionTarget >= 0 && state.plan.objective >= 0;
    bool const supply = state.plan.pickupSprite < 0 && (state.plan.supply || target);
    int const pickup = supply ? state.plan.objective : state.plan.pickupSprite;
    if (!E_SpriteIsValid(pickup) || state.plan.targetId >= 0 || state.plan.waitingForTransport) return;
    auto& attempts = state.pickupAttempts;
    auto entry = std::find_if(attempts.begin(), attempts.end(), [pickup](auto const& a) { return a.first == pickup; });
    if (entry == attempts.end()) entry = attempts.insert(attempts.end(), { pickup, 0 });
    // The whole way there may lead round in circles, too.
    entry->second += distance(pos, sprite[pickup].xyz) > 4096. ? 1 : 4;
    if (entry->second < 60 * TickRate) return;
    entry->second = 0;
    if (supply) setAside(state.failedObjectives, pickup, tick, 60 * TickRate);
    else setAside(state.failedPickups, pickup, tick, 180 * TickRate);
}

// Recheck the explosive and line of fire on the game thread. A switch
// of weapons can take several ticks, during which either may change.
std::array<int, 3> rideWeapons() { return { SHOTGUN_WEAPON, CHAINGUN_WEAPON, PISTOL_WEAPON }; }

void aimAtPipebomb(DukePlayer_t const& p, Plan& plan)
{
    int const i = plan.demolitionTarget;
    if (!E_SpriteIsValid(i)) return;
    if (sprite[i].picnum >= CRACK1 && sprite[i].picnum <= CRACK4)
    {
        // The worker has picked the rocket launcher and a place to stand.
        if (plan.weapon < 0 || distance(p.pos, plan.approach) > 164.) return;
        auto const& crack = sprite[i];
        hitdata_t hit{};
        hitscan(&p.pos, p.cursectnum, crack.x - p.pos.x, crack.y - p.pos.y, crack.z - p.pos.z, &hit, CLIPMASK1);
        if (hit.sprite == i || distance(crack.xyz, { hit.x, hit.y, hit.z }) < 128.) plan.blocker = i;
        return;
    }
    bool const reactor = reactorRunning(i);
    bool const mine = sprite[i].picnum == TRIPBOMB;
    if (mine && actor[i].t_data[2] > 0) return; // It has been hit. Run!
    if (!reactor && !mine && sprite[i].picnum != HEAVYHBOMB && sprite[i].picnum != SEENINE && !explosiveProp(i)) return;
    int const radius = explosiveProp(i) || sprite[i].picnum == SEENINE ? g_seenineRadius : g_pipebombRadius;

    auto const point = spriteCenter(i);
    for (int n = connecthead; n >= 0; n = connectpoint2[n])
    {
        if (mine || !playing(n) || !g_player[n].ps) continue;
        auto const& pos = g_player[n].ps->pos;
        if (reactor && (distance(pos, point) > 4096. || sprite[g_player[n].ps->i].extra > 60)) continue;
        if (std::hypot(distance(pos, point), (double(point.z) - pos.z) / 16.) <= radius) return;
    }
    hitdata_t hit{};
    hitscan(&p.pos, p.cursectnum, point.x - p.pos.x, point.y - p.pos.y, point.z - p.pos.z, &hit, CLIPMASK1);
    if (mine && hit.sprite != i)
    {
        double const range = distance(p.pos, point);
        if (distance({ hit.x, hit.y, hit.z }, point) > 512.) return;
        for (auto const& weapon : { std::pair<int, int>{ RPG_WEAPON, RPG_WEAPON__STATIC }, { DEVISTATOR_WEAPON, DEVISTATOR_WEAPON__STATIC } })
        {
            if (!(p.gotweapon & BIT(weapon.first)) || !p.ammo_amount[weapon.first]
                || range <= projectileSplashRadius(weapon.second, g_rpgRadius) + 850.) continue;
            plan.blocker = i;
            plan.weapon = weapon.first;
            plan.precise = true;
            plan.approach = p.pos;
            return;
        }
        return;
    }
    if (hit.sprite != i) return;
    // There may be time for a single shot from a moving lift. Spread it.
    std::array<int, 3> weapons{ PISTOL_WEAPON, SHOTGUN_WEAPON, CHAINGUN_WEAPON };
    if (plan.rideShot) weapons = rideWeapons();
    for (int weapon : weapons)
    {
        if (!(p.gotweapon & BIT(weapon)) || !p.ammo_amount[weapon]) continue;
        plan.blocker = i;
        plan.weapon = weapon;
        plan.precise = true;
        plan.approach = p.pos;
        return;
    }
}

void rememberControl(SlotState& state, int tag)
{
    if (tag <= 0) return;
    auto const used = std::find_if(state.usedControls.begin(), state.usedControls.end(),
        [tag](auto const& entry) { return entry.first == tag; });
    if (state.plan.lastResort) state.lastObjectiveAt = currentTick;
    if (used != state.usedControls.end()) used->second = currentTick;
    else
    {
        state.usedControls.emplace_back(tag, currentTick);
        int running = 0;
        if (!sendsTrains(tag, running)) state.rides.clear();
    }
}

// A press can go unnoticed, e.g. while turning or pushed aside. Look at the
// switch, and forget having used it if it did not change.
void confirmControl(SlotState& state)
{
    auto& pressed = state.pressed;
    if (pressed.sprite < 0 || currentTick - pressed.at < TickRate / 5) return;
    int running = 0;
    bool const trains = sendsTrains(pressed.tag, running);
    if (trains && running && currentTick - pressed.at < TickRate) return;
    if (E_SpriteIsValid(pressed.sprite) && (sprite[pressed.sprite].picnum == pressed.picture || (trains && !running))
        && !G_CheckActivatorMotion(pressed.tag) && ++pressed.tries < 5)
        state.usedControls.erase(std::remove_if(state.usedControls.begin(), state.usedControls.end(),
            [&](auto const& entry) { return entry.first == pressed.tag && entry.second == pressed.at; }), state.usedControls.end());
    else pressed.tries = 0;
    pressed.sprite = -1;
}

// A control may have opened a way which was blocked before.
void controlUsed(SlotState& state)
{
    state.lastUsedControl = state.plan.controlSprite;
    if (!DUKE || !rules::coop()) return;
    for (auto& failed : state.failedPortals)
        if (int32_t(failed.until - currentTick) > 0) failed.until = currentTick;
}

void advance(SlotState& state, int visit, uint32_t tick)
{
    if (visit <= state.furthest) return;
    state.furthest = visit;
    state.advancedAt = tick;
}

void trackPortalEntry(SlotState& state, int sectorNum, uint32_t tick)
{
    if (sectorNum == state.lastSector) return;

    if (validSector(sectorNum))
    {
        if (state.discovered.size() != size_t(numsectors))
        {
            state.discovered.assign(numsectors, 0);
            state.discoveries = state.known = state.furthest = 0;
        }
        auto& visit = state.discovered[sectorNum];
        if (!visit) visit = ++state.discoveries;
        if (visit <= state.known) advance(state, visit, tick);
    }
    state.attempts.clear();
    for (auto& failed : state.failedPortals)
        if (failed.id >= 0 && failed.id == state.plan.portal && failed.id < numwalls
            && wall[failed.id].nextsector == sectorNum) failed.count = 0;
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
            if (health <= 0)
            {
                state.known = state.discoveries;
                state.furthest = 0;
                state.advancedAt = state.revivedAt = tick;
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
            if (DUKE && rules::coop() && health > 0 && validSector(player.cursectnum)) limitAttempts(state, player.cursectnum, tick);
        }
        if (DUKE && rules::coop() && player.cursectnum >= 0 && sprite[player.i].extra > 0) limitPickupAttempts(state, pos, tick);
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
                setAside(state.failedPickups, pickup, tick, 3 * NavigationRetryDelay);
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
        else if (tick - state.lastProgress >= (state.plan.awaitRay ? 60 : state.plan.waitingForTransport ? 12 : 2) * TickRate)
        {
            if (state.plan.portal >= 0)
                retryPortalLater(state, state.plan.portal, tick);
            else if (state.plan.objective >= 0)
                setAside(state.failedObjectives, state.plan.objective, tick, 12 * TickRate);
            else if (state.plan.pickupSprite >= 0)
            {
                setAside(state.failedPickups, state.plan.pickupSprite, tick, NavigationRetryDelay);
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
    snapshot.body = tilesiz[APLAYER].y * 36 << 2;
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
    if (snapshot.coop) addLayouts(snapshot);
    if (snapshot.coop) addRims(snapshot);
    if (snapshot.duke && snapshot.coop) addCarousels(snapshot);
    if (snapshot.coop) addObjectives(snapshot);
    if (snapshot.duke && snapshot.bossEncounter) addOpenSpots(snapshot);
    for (int p = 0; p < MAXPLAYERS; ++p)
        if ((botMask & BIT(p)) && g_player[p].ps) observe(snapshot, p);
    worker.submit(std::move(snapshot));
}

// How far is the closest enemy who could step up to a shrunken player?
double nearestHunter(DukePlayer_t const& p)
{
    double nearest = Unreachable;
    for (int i = headspritestat[STAT_ACTOR]; i >= 0; i = nextspritestat[i])
        if (sprite[i].extra > 0 && A_CheckEnemySprite(&sprite[i]) && validSector(sprite[i].sectnum)
            && std::abs(int64_t(sprite[i].z) - p.truefz) <= PHEIGHT)
            nearest = std::min(nearest, distance(sprite[i].xyz, p.pos));
    return nearest;
}

// A shrunken player who grows back within reach of anything solid is crushed
// at once. Find a clear spot in time.
void growClear(DukePlayer_t const& p, Plan& plan)
{
    struct Solid { vec3_t pos; double reach; };
    std::vector<Solid> solids;
    bool const hunted = nearestHunter(p) < 1100.;
    auto const consider = [&](int sect) {
        for (int i = headspritesect[sect]; i >= 0; i = nextspritesect[i])
        {
            auto const& s = sprite[i];
            if (i != p.i && (s.cstat & CSTAT_SPRITE_BLOCK) && std::abs(int64_t(s.z) - p.truefz) <= PHEIGHT)
                solids.push_back({ s.xyz, 164. + (s.clipdist << 2) });
        }
    };
    consider(p.cursectnum);
    auto const& sec = sector[p.cursectnum];
    for (int w = sec.wallptr, end = w + sec.wallnum; w < end; ++w)
        if (validSector(wall[w].nextsector)) consider(wall[w].nextsector);
    for (int i = headspritestat[STAT_ACTOR]; i >= 0; i = nextspritestat[i])
        if (sprite[i].extra > 0 && A_CheckEnemySprite(&sprite[i]) && std::abs(int64_t(sprite[i].z) - p.truefz) <= PHEIGHT)
            solids.push_back({ sprite[i].xyz, 164. + (sprite[i].clipdist << 2) });
    // Anything in motion can come closer. Enemies surely will.
    double const Margin = hunted ? 1000. : 320.;
    auto const clearance = [&](vec3_t const& pos) {
        double least = Margin;
        for (auto const& solid : solids)
            least = std::min(least, std::max(std::abs(double(pos.x) - solid.pos.x), std::abs(double(pos.y) - solid.pos.y)) - solid.reach);
        return least;
    };
    double best = clearance(p.pos);
    if (best >= Margin) return;
    plan.open = false;
    plan.precise = true;
    plan.approach = p.pos;
    for (int n = 0; n < (hunted ? 48 : 32); ++n)
    {
        int const angle = n * 128, reach = 512 << (n / 16);
        vec3_t pos = p.pos;
        pos.z = p.truefz - (20 << 8);
        int16_t dest = p.cursectnum;
        clipmove(&pos, &dest, mulscale14(reach, sintable[(angle + 512) & 2047]) * 16384,
                 mulscale14(reach, sintable[angle & 2047]) * 16384, 164, 4 << 8, 4 << 8, CLIPMASK0);
        if (!validSector(dest) || sector[dest].floorz - sector[dest].ceilingz < PHEIGHT + (4 << 8)) continue;
        double const room = clearance(pos);
        if (room <= best) continue;
        best = room;
        plan.approach = pos;
        plan.move = direction(p.pos, pos);
    }
}

// Rockets take a while to arrive. Run to where the blast does the least harm,
// which may also be behind a corner.
bool dodgeBlasts(DukePlayer_t const& p, int slot, Plan const& plan, input_t& command)
{
    constexpr double Flight = 12000., TopSpeed = 165., Contact = 260., Shortest = 60.;
    constexpr int MaxTicks = 34;
    struct Rocket { double x, y, z, dx, dy, dz; vec3_t blast; int16_t sectorNum; int ticks; };
    std::vector<Rocket> rockets;
    auto& body = sprite[p.i];
    for (int i = headspritestat[STAT_PROJECTILE]; i >= 0; i = nextspritestat[i])
    {
        auto const& shot = sprite[i];
        if (shot.picnum != RPG || shot.xvel <= 0 || shot.owner == p.i || !validSector(shot.sectnum) || distance(shot.xyz, p.pos) > Flight) continue;
        if (unsigned(shot.owner) < MAXSPRITES && sprite[shot.owner].picnum == APLAYER && !rules::damageAllowed(slot, P_Get(shot.owner))) continue;
        double const flat = shot.xvel / 2.;
        Rocket rocket{ double(shot.x), double(shot.y), double(shot.z), flat * sintable[(shot.ang + 512) & 2047] / 16384.,
            flat * sintable[shot.ang & 2047] / 16384., shot.zvel / 2., shot.xyz, shot.sectnum, 0 };
        auto const cstat = body.cstat;
        body.cstat = 0;
        hitdata_t hit{};
        vec3_t from = shot.xyz;
        hitscan(&from, shot.sectnum, int(rocket.dx * 32.), int(rocket.dy * 32.), int(rocket.dz * 32.), &hit, CLIPMASK1);
        body.cstat = cstat;
        if (!validSector(hit.sect)) continue;
        // It blows up a little before the surface.
        double const range = distance(shot.xyz, hit.xyz), back = std::max(0., range - 64.) / std::max(1., range);
        rocket.blast = { int(shot.x + (hit.x - shot.x) * back), int(shot.y + (hit.y - shot.y) * back), int(shot.z + (hit.z - shot.z) * back) };
        rocket.sectorNum = hit.sect;
        rocket.ticks = int(range / flat) + 1;
        rockets.push_back(rocket);
    }
    if (rockets.empty()) return false;

    auto& dodge = slotStates[slot].dodge;
    int const speed = plan.speed;
    double const friction = clamp(p.runspeed / 65536., .5, .95), push = TopSpeed * (1. - friction);
    auto const harm = [&](double ax, double ay, vec3_t* reached) {
        // How far does a run in this direction get, tick by tick?
        std::array<vec2_t, MaxTicks + 1> path;
        double x = 0., y = 0., vx = p.vel.x / 16384., vy = p.vel.y / 16384.;
        int last = 0;
        for (auto const& rocket : rockets) last = std::max(last, std::min(rocket.ticks, MaxTicks));
        path[0] = { 0, 0 };
        for (int t = 1; t <= last; ++t)
        {
            vx = (vx + ax * push) * friction / (friction + (1. - friction) * friction);
            vy = (vy + ay * push) * friction / (friction + (1. - friction) * friction);
            double const v = std::hypot(vx, vy);
            if (v > TopSpeed) vx *= TopSpeed / v, vy *= TopSpeed / v;
            x += vx;
            y += vy;
            path[t] = { int(x), int(y) };
        }
        vec3_t end = p.pos;
        int16_t endSector = p.cursectnum;
        double share = 1.;
        for (double part : { 1., .6, .3, .12, 0. })
        {
            vec3_t spot{ p.pos.x + int(x * part), p.pos.y + int(y * part), p.pos.z };
            int16_t sectorNum = p.cursectnum;
            share = part;
            if (part == 0. || distance(spot, p.pos) < 1.) break;
            if (!walkTo(p, p.pos, p.cursectnum, spot, sectorNum) || !validSector(sectorNum)) continue;
            int const pic = sector[sectorNum].floorpicnum;
            if (sectorNum != p.cursectnum && (pic == HURTRAIL || pic == FLOORSLIME || pic == FLOORPLASMA)) continue;
            end = spot;
            endSector = sectorNum;
            break;
        }
        if (reached) *reached = end;
        double total = 0.;
        for (auto const& rocket : rockets)
        {
            double const limit = std::hypot(end.x - p.pos.x, end.y - p.pos.y);
            bool contact = false;
            for (int t = 1; t <= std::min(rocket.ticks, MaxTicks) && !contact; ++t)
            {
                double bx = path[t].x, by = path[t].y;
                double const run = std::hypot(bx, by);
                if (share < 1. && run > limit) bx *= limit / std::max(1., run), by *= limit / std::max(1., run);
                contact = std::hypot(rocket.x + rocket.dx * t - p.pos.x - bx, rocket.y + rocket.dy * t - p.pos.y - by) < Contact
                    && std::abs(rocket.z + rocket.dz * t - p.pos.z - (8 << 8)) < (40 << 8);
            }
            if (contact)
            {
                total += 150.;
                continue;
            }
            if (rocket.ticks > MaxTicks) continue;
            double const range = std::hypot(distance(rocket.blast, end), (double(rocket.blast.z) - end.z) / 16.);
            if (range < g_rpgRadius + 150. && (visible(end, endSector, rocket.blast, rocket.sectorNum)
                    || visible({ end.x, end.y, end.z + (24 << 8) }, endSector, rocket.blast, rocket.sectorNum)))
                total += 10. + 90. * (1. - range / (g_rpgRadius + 150.));
        }
        return total;
    };
    double const fvel = double(command.fvel - p.fric.x), svel = double(command.svel - p.fric.y), wanted = std::hypot(fvel, svel);
    // Slow, careful steps count as standing still.
    double const effort = std::max(1., double(mulscale9(speed, 16384)));
    double const standing = harm(0., 0., nullptr);
    double planned = harm(fvel / effort, svel / effort, nullptr);
    // Next to cover the bot goes back and forth.
    if (plan.hiding) planned = std::max(planned, standing);
    // See it through. The plan knows nothing of the danger, and leads back.
    bool const committed = int32_t(dodge.until - currentTick) > 0;
    if (planned <= 0. && !committed) return false;
    constexpr int Stand = -2;
    double best = committed ? Unreachable : planned - 12.;
    int angle = -1;
    if (standing - 2. < best) best = standing - 2., angle = Stand;
    for (int i = 0; i < Directions; ++i)
    {
        int const candidate = i * 2048 / Directions;
        double const ax = sintable[(candidate + 512) & 2047] / 16384., ay = sintable[candidate] / 16384.;
        vec3_t end;
        double cost = harm(ax, ay, &end);
        if (distance(end, p.pos) < Shortest) cost += 5.;
        if (wanted > 1.) cost += 3. * (1. - (ax * fvel + ay * svel) / wanted);
        if (committed && dodge.angle >= 0) cost += std::abs(angleDifference(candidate, dodge.angle)) / 64. - 8.;
        if (cost < best) best = cost, angle = candidate;
    }
    if (angle == -1) return false;
    dodge.angle = angle;
    dodge.until = currentTick + 3;
    if (angle == Stand)
    {
        command.fvel = p.fric.x;
        command.svel = p.fric.y;
        return true;
    }
    command.fvel = mulscale9(speed, sintable[(angle + 512) & 2047]) + p.fric.x;
    command.svel = mulscale9(speed, sintable[angle]) + p.fric.y;
    return true;
}

// The shrinker needs a moment between pulling the trigger and the shot. Spend
// that out of sight, and step out just in time to aim.
void windUpInCover(DukePlayer_t const& p, Duel const& duel, input_t& command)
{
    constexpr int Launch = 11, Aiming = 3; // Ticks
    if (!duel.active || !duel.hidden || !duel.stepOut || !E_SpriteIsValid(duel.foe) || !aliveEnemy(duel.foe)
        || p.curr_weapon != SHRINKER_WEAPON || p.weapon_pos || p.ammo_amount[SHRINKER_WEAPON] <= 0) return;
    auto const& foe = sprite[duel.foe];
    auto const at = spriteCenter(duel.foe);
    if (visible(p.pos, p.cursectnum, at, foe.sectnum)) return;
    double x = p.pos.x, y = p.pos.y, vx = velocity(p).x, vy = velocity(p).y;
    double const ax = 40. * (command.fvel - p.fric.x) / BotRunInput, ay = 40. * (command.svel - p.fric.y) / BotRunInput;
    int exposed = -1;
    int16_t sectorNum = p.cursectnum;
    for (int tick = 1; tick <= Launch && exposed < 0; ++tick)
    {
        x += vx = (vx + ax) * .8123;
        y += vy = (vy + ay) * .8123;
        vec3_t const spot{ int(x), int(y), p.pos.z };
        updatesector(spot.x, spot.y, &sectorNum);
        if (sectorNum < 0) return;
        if (visible(spot, sectorNum, at, foe.sectnum)) exposed = tick;
    }
    if (exposed < 0) return;
    if (!p.kickback_pic) command.bits |= BIT(SK_FIRE);
    // Too early. The shot has to wait until there is something to see.
    if (p.kickback_pic + exposed < Launch - Aiming)
    {
        command.fvel = p.fric.x;
        command.svel = p.fric.y;
    }
}

// The view of a shrunken player is below the floor. If anything solid is within
// reach at the moment when the body is back to full size, the game takes it for
// a ceiling and crushes the player. Get away from everyone in time.
void makeRoomToGrow(DukePlayer_t const& p, input_t& command)
{
    constexpr int Notice = 45;
    auto const& body = sprite[p.i];
    if (body.xrepeat >= 34 || !p.on_ground || (body.xrepeat <= 11 && shrunkFor(p) > Notice)) return;
    auto const& room = sector[p.cursectnum];
    if (room.floorz - room.ceilingz < PHEIGHT || room.lotag == ST_1_ABOVE_WATER || room.lotag == ST_2_UNDERWATER) return;
    struct Solid { vec3_t pos; double reach; bool alive; };
    std::vector<Solid> solids;
    bool close = false;
    for (int status : { STAT_DEFAULT, STAT_ACTOR, STAT_ZOMBIEACTOR, STAT_STANDABLE, STAT_PLAYER })
        for (int i = headspritestat[status]; i >= 0; i = nextspritestat[i])
        {
            auto const& s = sprite[i];
            if (i == p.i || (s.cstat & 49) != 1 || !s.xrepeat || !validSector(s.sectnum) || distance(s.xyz, p.pos) > 2600.
                || std::abs(double(s.z) - p.pos.z) > (90 << 8)) continue;
            bool const alive = A_CheckEnemySprite(&s) && s.extra > 0;
            Solid const solid{ s.xyz, 4. * s.clipdist + 164. + 60., alive };
            close |= distance(s.xyz, p.pos) < solid.reach + (alive ? 1100. : 0.);
            solids.push_back(solid);
        }
    if (!close) return;
    auto const spare = [&](vec3_t const& pos) {
        double least = 1500.;
        for (auto const& solid : solids)
            least = std::min(least, (distance(solid.pos, pos) - solid.reach) * (solid.alive ? 1. : 4.));
        return least;
    };
    double best = spare(p.pos) + 80.;
    int angle = -1;
    for (int range : { 400, 900, 1500 })
        for (int i = 0; i < Directions; ++i)
        {
            int const candidate = i * 2048 / Directions;
            vec3_t spot = p.pos;
            spot.x += mulscale14(range, sintable[(candidate + 512) & 2047]);
            spot.y += mulscale14(range, sintable[candidate]);
            int16_t sectorNum = p.cursectnum;
            if (!walkTo(p, p.pos, p.cursectnum, spot, sectorNum) || !validSector(sectorNum)
                || sector[sectorNum].floorz - sector[sectorNum].ceilingz < PHEIGHT) continue;
            int const pic = sector[sectorNum].floorpicnum;
            if (sectorNum != p.cursectnum && (pic == HURTRAIL || pic == FLOORSLIME || pic == FLOORPLASMA)) continue;
            // The way there must not lead past anyone.
            double way = spare(spot);
            for (int step = 1; step < 5; ++step)
                way = std::min(way, spare({ p.pos.x + (spot.x - p.pos.x) * step / 5, p.pos.y + (spot.y - p.pos.y) * step / 5, p.pos.z }) + 300. * (5 - step) / 5.);
            if (way < std::min(200., spare(p.pos) - 60.)) continue;
            double const score = way - range * .05;
            if (score > best) best = score, angle = candidate;
        }
    if (angle < 0) return;
    command.fvel = mulscale14(BotRunInput, sintable[(angle + 512) & 2047]) + p.fric.x;
    command.svel = mulscale14(BotRunInput, sintable[angle]) + p.fric.y;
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
    // Stay out of ideas until a last resort has been carried out.
    if (plan.objective >= 0 && !plan.lastResort) state.lastObjectiveAt = currentTick;
    if (plan.restocking && !state.restocked)
    {
        state.restocked = true;
        state.restockedFrom = currentTick;
    }
    if (plan.catchingUp)
    {
        state.knewWayAt = currentTick;
        if (unsigned(plan.reached) < state.discovered.size()) advance(state, state.discovered[plan.reached], currentTick);
        else if (unsigned(plan.headingFor) < state.discovered.size() && currentTick - state.advancedAt > 60 * TickRate)
        {
            // There is no way into this room after all.
            state.discovered[plan.headingFor] = 1;
            state.advancedAt = currentTick;
        }
    }
    if (!freshPlan || plan.move < 0) return command;
    if (DUKE && rules::coop() && sprite[p->i].yrepeat < 32
        && shrunkFor(*p) < (nearestHunter(*p) < 1600. ? 5 : 3) * int(TickRate) / 2)
        growClear(*p, plan);

    auto const* stomp = canStomp ? stompOpponent(slot, plan.stompTarget) : nullptr;
    bool const closeStomp = stomp && !plan.jump && stomp->cursectnum == p->cursectnum
        && distance(p->pos, stomp->pos) < StompApproachRange
        && visibleForStomp(p->pos, p->cursectnum, spriteCenter(stomp->i), stomp->cursectnum);
    bool const crouchForStomp = closeStomp && stomp->pos.z > p->pos.z
        && distance(p->pos, stomp->pos) < StompCrouchRange;

    int look = plan.look;
    int horizon = 100;
    int const health = sprite[p->i].extra;
    bool canAttack = E_SpriteIsValid(plan.targetId) && aliveEnemy(plan.targetId)
        && (health >= p->max_player_health || plan.defensiveFire)
        && sprite[p->i].xrepeat >= (RR ? 8 : 32) && !rules::spawnProtected(slot);
    if (canAttack && sprite[plan.targetId].picnum == APLAYER)
    {
        int const target = P_Get(plan.targetId);
        canAttack = playing(target) && rules::damageAllowed(target, slot) && !rules::coop()
            && (!rules::teams() || g_player[target].ps->team != p->team);
    }
    if (plan.rideShot && plan.demolitionTarget >= 0) plan.demolitionTarget = lastMineInSight(*p, plan.demolitionTarget);
    if (!canAttack && plan.demolitionTarget >= 0)
        aimAtPipebomb(*p, plan);
    if (plan.mineEscape >= 0 && E_SpriteIsValid(plan.demolitionTarget) && sprite[plan.demolitionTarget].picnum == TRIPBOMB
        && actor[plan.demolitionTarget].t_data[2] > 0)
    {
        plan.move = plan.mineEscape;
        plan.approach = plan.minePos;
    }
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
        && sprite[p->i].xrepeat >= 32 && plan.weapon >= 0 && (plan.weapon == KNEE_WEAPON || p->ammo_amount[plan.weapon] > 0)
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
        // Riding, the shot leaves from higher up or further down.
        if (plan.rideShot) aim.z -= (p->pos.z - p->opos.z) * std::max(0, (plan.weapon == SHOTGUN_WEAPON ? 3 : 1) - p->kickback_pic);
        horizon = aimHorizon(*p, aim, PISTOL_WEAPON__STATIC);
        aim = spriteCenter(plan.blocker);
    }
    else if (plan.rideShot && E_SpriteIsValid(plan.demolitionTarget))
    {
        // Be ready for the moment it comes into sight.
        aim = spriteCenter(plan.demolitionTarget);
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
        if (DUKE && plan.weaponKind == SHRINKER_WEAPON__STATIC)
        {
            // It isn't the ray which shrinks, but its small blast. That is measured
            // from the feet of the target, and height counts. Aim for the legs.
            int const feet = sprite[plan.targetId].z + plan.leadOffset.z;
            for (int up : { 8, 16, 24 })
            {
                vec3_t const legs{ aim.x, aim.y, feet - (up << 8) };
                if (legs.z < aim.z || !visible(p->pos, p->cursectnum, legs, projectedSector)) continue;
                aim = legs;
                break;
            }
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
    // One more throw sets off any bomb left behind earlier as well.
    if (!ownBomb(*p) || (p->curr_weapon == HANDBOMB_WEAPON && p->kickback_pic)) state.thrownAt = currentTick;
    if (plan.ambush)
    {
        if (!state.ambushAt) state.ambushAt = currentTick;
        if (p->kickback_pic || currentTick - state.ambushAt > 2 * TickRate) state.ambushRest = currentTick + 8 * TickRate;
    }
    else if (!plan.throwBomb) state.ambushAt = 0;
    int const underfoot = plan.throwBomb || plan.placeMine ? -1 : enemyUnderfoot(*p);
    if (underfoot >= 0)
    {
        // Crouch over it and kick as far down as the view allows.
        auto const& enemy = sprite[underfoot];
        if (enemy.x != p->pos.x || enemy.y != p->pos.y) look = getangle(enemy.x - p->pos.x, enemy.y - p->pos.y);
        horizon = HORIZ_MIN;
        canAttack = false;
    }
    int const turn = angleDifference(fix16_to_int(p->q16ang), look);
    int const pitch = horizon - fix16_to_int(p->q16horiz) - fix16_to_int(p->q16horizoff);
    command.q16avel = fix16_from_int(clamp(turn, -112, 112));
    command.q16horz = fix16_from_int(clamp(pitch, -24, 24));
    // Don't turn away between pulling the trigger and the launch.
    bool const launching = DUKE && rules::coop() && (p->curr_weapon == RPG_WEAPON || p->curr_weapon == DEVISTATOR_WEAPON)
        && p->kickback_pic > 0 && p->kickback_pic < 5;
    if (launching && (!canAttack || launchClear(*p, g_rpgRadius))) command.q16avel = command.q16horz = 0;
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
        bool const hurry = DUKE && rules::coop() && (sprite[p->i].xrepeat < 32 || plan.sprint);
        command.fvel = preciseMovement(p->pos.x, approach.x, p->vel.x, hurry) + p->fric.x;
        command.svel = preciseMovement(p->pos.y, approach.y, p->vel.y, hurry) + p->fric.y;
        // Never walk where it is possible to run.
        if (DUKE && rules::coop() && !closeStomp && sprite[p->i].xrepeat >= 32 && p->on_ground && !p->jetpack_on
            && sector[p->cursectnum].lotag != ST_1_ABOVE_WATER && sector[p->cursectnum].lotag != ST_2_UNDERWATER)
            runTo(*p, plan.approach, plan.followBend ? 60. : 0., command);
        // The way between the blades is only clear for someone running.
        double const x = double(approach.x) - p->pos.x, y = double(approach.y) - p->pos.y, longest = std::max(std::abs(x), std::abs(y));
        if (plan.sprint && !closeStomp && std::hypot(x, y) > 230.)
        {
            command.fvel = int(x / longest * BotRunInput) + p->fric.x;
            command.svel = int(y / longest * BotRunInput) + p->fric.y;
        }
    }
    if (DUKE && rules::coop() && !plan.jump && plan.jumpTo < 0 && plan.crossing < 0) letGoOfRim(*p, plan.portal, command);
    bool edge = false;
    if (!plan.takeFall && (plan.jumpTo < 0 || !DUKE || !rules::coop()))
        edge = brakeAtHazard(*p, command, plan.portal == plan.shore ? -1 : plan.pool, plan.jetpackLanding);
    if (DUKE && rules::coop() && p->on_ground && !plan.jump && plan.jumpTo < 0 && plan.crossing < 0 && plan.pool < 0 && !plan.takeFall
        && !plan.placeMine && plan.mineEscape < 0 && sector[p->cursectnum].lotag != ST_1_ABOVE_WATER && sector[p->cursectnum].lotag != ST_2_UNDERWATER
        && sprite[p->i].yrepeat >= 32 && !rules::spawnProtected(slot))
        dodgeBlasts(*p, slot, plan, command);
    if (DUKE && rules::coop() && sprite[p->i].xrepeat < 34) makeRoomToGrow(*p, command);
    if (!pistons.empty()) timePistons(*p, command);
    if (DUKE && rules::coop()) dodgeSwingingDoor(*p, command);
    command.extbits = 1;
    command.bits = BIT(SK_RUN) | BIT(SK_AIMMODE);
    if (plan.rideShot && plan.open)
    {
        // Have the weapon ready before setting off.
        for (int weapon : rideWeapons())
        {
            if (!(p->gotweapon & BIT(weapon)) || p->ammo_amount[weapon] < 1) continue;
            plan.open = p->curr_weapon == weapon && !p->weapon_pos && !p->kickback_pic;
            if (p->curr_weapon != weapon && !p->interface_toggle_flag && !p->kickback_pic) command.bits |= uint32_t(weapon + 1) << SK_WEAPON_BITS;
            break;
        }
    }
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
    confirmControl(state);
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
        controlUsed(state);
        if (plan.latching)
        {
            rememberControl(state, plan.controlTag);
            if (DUKE && rules::coop() && plan.controlSprite >= 0 && switchAccessMask(sprite[plan.controlSprite]) <= 0)
            {
                state.pressed.sprite = plan.controlSprite;
                state.pressed.picture = sprite[plan.controlSprite].picnum;
                state.pressed.tag = plan.controlTag;
                state.pressed.at = currentTick;
            }
        }
    }
    if (DUKE && rules::coop() && !plan.crouch && state.stuck >= 12 && (currentTick & 15) < 8 && hopFree(*p, command)) command.bits |= BIT(SK_JUMP);
    if (plan.jump && (p->jetpack_on || plan.jumpTo >= 0 || (currentTick & 7) > 2
        || (DUKE && rules::coop() && sector[p->cursectnum].lotag == ST_2_UNDERWATER && !pauseStroke(*p)))) command.bits |= BIT(SK_JUMP);
    if ((plan.crouch && !standForPlank(*p, command)) || crouchForStomp) command.bits |= BIT(SK_CROUCH);
    // A slime attached to the player is no longer an ordinary visible target.
    if (DUKE && rules::coop() && ((!canAttack && p->somethingonplayer >= 0)
        || (canAttack && std::abs(turn) <= 96 && distance(p->pos, target) < 768.)))
        command.bits |= BIT(SK_QUICK_KICK);
    if (underfoot >= 0)
    {
        command.bits &= ~BIT(SK_JUMP);
        command.bits |= BIT(SK_CROUCH);
        if (std::abs(turn) < 64 && pitch > -32) command.bits |= BIT(SK_QUICK_KICK);
    }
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
        bool const live = ownBomb(*p);
        // Another bomb picked up in the meantime has to go first. The
        // detonator only comes out after a throw.
        bool const spare = p->ammo_amount[HANDBOMB_WEAPON] > 0;
        if (live && p->curr_weapon == HANDREMOTE_WEAPON)
        {
            bool const covered = !plan.sprint || distance(p->pos, plan.approach) < 100.;
            bool const ready = !state.ambushAt || ambushReady(*p, currentTick - state.thrownAt);
            if ((covered && ready && !inOwnBlast(*p, p->pos, p->cursectnum)) || currentTick - state.thrownAt > 6 * TickRate) command.bits |= BIT(SK_FIRE);
        }
        else if (p->curr_weapon != HANDBOMB_WEAPON)
        {
            if (!p->interface_toggle_flag && !p->kickback_pic) command.bits |= uint32_t(HANDBOMB_WEAPON + 1) << SK_WEAPON_BITS;
        }
        // The arm stays back for as long as the button is held at that point.
        // Letting go for a moment still allows for a long throw.
        else if (live ? spare && p->kickback_pic < 5
                 : p->kickback_pic < (plan.longThrow ? 12 : 5) && p->kickback_pic != 6 && (p->kickback_pic || std::abs(turn) <= 24) && distance(p->pos, plan.approach) < 256.)
            command.bits |= BIT(SK_FIRE);
    }
    else if ((canAttack || clearBlocker || plan.placeMine || (plan.raise && !p->kickback_pic)) && plan.weapon >= 0 && plan.weapon != p->curr_weapon)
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
        // Cracks are not solid. The rocket goes off at the wall behind them.
        bool const crack = sprite[plan.blocker].picnum >= CRACK1 && sprite[plan.blocker].picnum <= CRACK4
            && distance(sprite[plan.blocker].xyz, { hit.x, hit.y, hit.z }) < 128.;
        int const splash = p->curr_weapon == RPG_WEAPON ? g_rpgRadius : 0;
        bool const mine = splash && sprite[plan.blocker].picnum == TRIPBOMB && distance(sprite[plan.blocker].xyz, { hit.x, hit.y, hit.z }) < 600.
            && rocketClearance(*p, aim, look, splash);
        // Whatever else is in front of it has to go as well.
        bool const cover = DUKE && rules::coop() && breakableBlocker(plan.blocker) && breakableBlocker(hit.sprite);
        if ((hit.sprite == plan.blocker || crack || mine || cover) && (!DUKE || !rules::coop() || launchClear(*p, splash, crack ? distance(p->pos, sprite[plan.blocker].xyz) - 200. : Unreachable)) && (!plan.rideShot || ridingOutOfSight(*p, plan.demolitionTarget)))
        {
            command.bits |= BIT(SK_FIRE);
            if (shootSwitch)
            {
                state.usedDoorAt = currentTick;
                controlUsed(state);
                if (plan.latching) rememberControl(state, plan.controlTag);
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
        // One crystal is enough.
        bool spare = true;
        if (DUKE && rules::coop() && p->curr_weapon == SHRINKER_WEAPON)
        {
            if (p->kickback_pic) state.rayTarget = plan.targetId;
            if (rayUnderway(*p, plan.targetId)) state.rayAt = currentTick;
            // The effect only shows a moment after the hit. Someone else next
            // to the target needs another one.
            spare = !shrinkingEnemy(plan.targetId) && (plan.targetId != state.rayTarget || currentTick - state.rayAt > 8);
        }
        if ((aligned || canFinishAim) && spare && !delayExplosiveShot(*p, plan, splash)
            && visible(p->pos, p->cursectnum, target, targetSector)
            && (!DUKE || !rules::coop() || launchClear(*p, splash))
            && (floorAim || (rocketClearance(*p, aim, look, splash)
                && visible(p->pos, p->cursectnum, aim, projectedSector)))
            && !(splash && DUKE && rules::coop() && enemyAhead(*p, look, splash + 800.))) command.bits |= BIT(SK_FIRE);
        if (splash && aligned && !p->kickback_pic && !p->weapon_pos && !(command.bits & BIT(SK_FIRE)))
        {
            if (++state.heldFire >= 6) state.noLaunchUntil = currentTick + 2 * TickRate;
        }
        else state.heldFire = 0;
        // Launch from the spot which has just been checked, but keep moving
        // while the weapon reloads.
        if (splash && (command.bits & BIT(SK_FIRE)) && (!DUKE || !rules::coop() || !p->kickback_pic)) command.fvel = command.svel = 0;
    }
    if (launching)
    {
        command.fvel = command.svel = 0;
        command.bits &= ~BIT(SK_JUMP);
    }
    if (DUKE && rules::coop() && plan.hiding && !canAttack) windUpInCover(*p, state.duel, command);
    if (DUKE && rules::coop() && !plan.dash) passWires(*p, state, command);
    if (DUKE && rules::coop()) flyDown(*p, state, edge, command);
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
    enemySizes = {};
    hazardRegions.clear();
    pistons.clear();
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
